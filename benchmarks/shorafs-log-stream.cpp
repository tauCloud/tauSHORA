// Model a full FIFO at the filesystem sequencer. Refill each of the 16
// client slots at completion. Charge worker turns to the same disks.
#include <tau/shora/device/timed_device.hpp>
#include <tau/shora/fs/logged_session.hpp>
#include "v9-scratch.hpp"

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;

constexpr unsigned depth = 16;
constexpr unsigned zones = 130;
constexpr timing_parameters parameters{250_MiB, 10'000'000, 14'000'000, 100'000, 0, 8'333'333, 16_MiB};

void report(std::string_view name, std::vector<std::uint64_t>& samples)
{
    if (!samples.empty())
    {
        std::ranges::sort(samples);
        std::cout << ' ' << name << "_ms";
        for (auto p : {50, 99, 100})
        {
            std::cout << ' ' << static_cast<double>(samples[(samples.size() * p - 1) / 100]) / 1e6;
        }
    }
}

struct result
{
    member_io_counters io;
    std::uint64_t ns = 0;
};

result measure(unsigned count, std::string_view mode)
{
    v9_rig rig({raid_layout::raid10, 4}, zones + 4);
    {
        auto array = rig.create(zones);
        array->create_volume("vol", zones);
        shora_fs fs(*array, "vol", shora_fs::mode::format, 8192, 3);
        fs.create("stream");
        fs.create("sync");
        fs.sync();
        array->checkpoint();
    }
    rig.restart();
    const auto model = std::make_shared<timing_model>(4, parameters);
    for (unsigned i = 0; i < 4; ++i)
    {
        const auto member = make_timed_member(model, i, rig.metadata.devices[i], rig.devices[i]);
        rig.metadata.devices[i] = member.metadata;
        rig.devices[i] = member.data;
    }
    std::mutex mutex;
    std::unique_lock guard(mutex);
    std::unique_ptr<stripe_array> array;
    std::unique_ptr<shora_fs> stage;
    std::unique_ptr<logged_session> log;
    if (mode == "stage")
    {
        array = rig.open();
        stage = std::make_unique<shora_fs>(*array, "vol", shora_fs::mode::mount);
        stage->enable_staging(std::make_shared<v9_scratch>("scratch", 64_MiB));
        stage->enable_append_batching(true, 8_MiB, true);
    }
    else
    {
        const zoned_file_set members{rig.metadata.devices, rig.devices};
        auto leg = std::make_shared<v9_device>(std::make_shared<v9_media>("log", 4_GiB), rig.metadata.scheduler);
        const write_log::devices logs{leg};
        write_log_fence::bind(members, "vol", logs, write_log_fence::mode::single);
        const auto clock = [model] { return static_cast<std::int64_t>(model->now()); };
        log =
            std::make_unique<logged_session>(members, "vol", logs, logged_session::mode::writable, std::nullopt, clock);
        log->enable_pipeline(mutex, io::backend::inline_only);
        // One 2 GiB/s leg, 50 us per flush or FUA. Its work is serial
        // with the member barriers that precede log body submission.
        auto transfer = [model](std::uint64_t bytes)
        { model->wait_until(model->sync() + bytes * 1'000'000'000 / 2_GiB); };
        leg->observe_read = [transfer](auto, auto bytes) { transfer(bytes.size()); };
        leg->observe_write = [transfer](auto, auto bytes) { transfer(bytes); };
        leg->before_barrier = [&] { model->wait_until(model->sync() + 50'000); };
    }

    const byte_buffer chunk(1_MiB);
    const byte_buffer page(4_KiB, 42);
    std::vector<std::uint64_t> writes;
    std::vector<std::uint64_t> syncs;
    std::uint64_t installs = 0;
    std::uint64_t install_ns = 0;
    std::uint64_t commit_ns = 0;
    const auto start = model->sync();
    const auto before = model->totals();
    std::array<std::uint64_t, depth> submitted{};
    submitted.fill(start);
    unsigned completed = 0;
    unsigned queued = 0;
    auto write = [&]
    {
        if (log)
        {
            log->write(2, completed * 1_MiB, chunk, mode == "buffered");
        }
        else
        {
            stage->write(2, completed * 1_MiB, chunk);
        }
        const auto done = model->sync();
        writes.push_back(done - std::exchange(submitted[completed % depth], done));
        ++completed;
    };
    while (completed < count)
    {
        write();
        if (mode == "mixed" && completed % depth == 0)
        {
            // Another file, one synchronous write per 16 completions,
            // with the stream FIFO still full. It covers the same prefix.
            const auto begin = model->sync();
            log->write(3, 0, page);
            log->sync();
            syncs.push_back(model->sync() - begin);
        }
        if (log && log->needs_service())
        {
            // Isolate the initial sync of background_step from installation.
            const auto begin = model->sync();
            log->sync();
            const auto committed = model->sync();
            commit_ns += committed - begin;
            bool ran = false;
            const auto overlap = [&]
            {
                // When the worker yields, admit a full queue behind
                // the frozen pack. Retry a zone boundary after release.
                if (mode == "mixed" || std::exchange(ran, true))
                {
                    return;
                }
                const std::scoped_lock lock(mutex);
                try
                {
                    for (unsigned i = 0; i < depth && completed < count; ++i)
                    {
                        write();
                        ++queued;
                    }
                }
                catch (const logged_session::retry&)
                {
                    // The refused request still heads the FIFO.
                    return;
                }
            };
            installs += log->background_step(guard, log->background_budget(), false, overlap).edits;
            install_ns += model->sync() - committed;
        }
    }
    if (log)
    {
        log->sync();
    }
    else
    {
        stage->sync();
    }
    result out{model->totals() - before, model->sync() - start};
    const auto& io = out.io;
    check(io.data_write_bytes >= count * 2_MiB && io.data_writes, "missing mirrored data");
    check(!log || mode == "mixed" || (installs && queued), "no overlap with installer");
    const auto retries = log ? log->stats().direct_retries : 0;
    std::cout << mode << " MiB " << count << " MiB/s " << count * 1e9 / static_cast<double>(out.ns) << " commands "
              << io.commands << " data " << io.data_writes << " mean_KiB "
              << io.data_write_bytes / io.data_writes / 1024 << " zone " << io.zone_commands << " meta "
              << io.metadata_writes << " reads " << io.reads << " flush " << io.flushes << " fua " << io.fua_writes
              << " commands/MiB " << static_cast<double>(io.commands) / count << " flush/MiB "
              << static_cast<double>(io.flushes) / count << " installs " << installs << " queued " << queued
              << " retries " << retries << " commit_ms " << commit_ns / 1000000 << " install_ms "
              << install_ns / 1000000;
    report("write", writes);
    report("dsync", syncs);
    if (log)
    {
        // No new reference between these barriers. Even on a second
        // file an inline-only group must leave all four disks idle.
        const auto prior = model->totals();
        log->write(3, 0, page);
        log->sync();
        check(model->totals().commands == prior.commands, "independent sync touched members");
        std::cout << " inline_us " << static_cast<double>(model->sync() - start - out.ns) / 1000;
    }
    std::cout << '\n' << std::flush;
    return out;
}
} // namespace

int main(int argc, char** argv)
try
{
    check(argc == 2, "usage: shora_fs_log_stream MiB");
    const auto n = std::stoul(argv[1]);
    check(n >= 4096 && n <= 32768, "expected 4096..32768 MiB");
    const auto count = static_cast<unsigned>(n);
    const auto stage = measure(count, "stage");
    const auto direct = measure(count, "direct");
    const auto buffered = measure(count, "buffered");
    measure(count, "mixed");
    for (const auto& run : {direct, buffered})
    {
        check(run.io.data_writes * 10 <= stage.io.data_writes * 11, "short logged member writes");
        check(run.io.commands <= n * 2, "excessive member command count");
        check((run.io.flushes + run.io.fua_writes) * 32 <= count, "too many member barriers");
        check(run.ns * 9 <= stage.ns * 10, "logged stream below 90% of stage");
    }
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
