// Model a full FIFO at the filesystem sequencer. Refill each of the 16
// client slots at completion. Charge worker turns to the same disks.
#include <tau/shora/fs/logged_session.hpp>
#include "../apps/shorafs/logged_mount.hpp"
#include "../apps/shorafs/request_stats.hpp"
#include "log-timing.hpp"
#include "v9-scratch.hpp"

#include <future>
#include <latch>
#include <random>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;

constexpr unsigned depth = 16;
constexpr unsigned zones = 130;
constexpr auto backlog_bytes = 1_GiB;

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

// Assign offsets before admission, just like independent pwrite callers.
// Keep all worker turns and the final sync in the wall clock interval.
result threaded(
    v9_rig& rig,
    timing_model& model,
    shora_fs* stage,
    const std::shared_ptr<v9_device>& leg,
    std::string_view mode,
    unsigned count,
    unsigned backlog
)
{
    std::unique_ptr<cli::logged_mount> fs;
    std::unique_ptr<cli::log_maintenance> worker;
    std::mutex mutex;
    const bool rewrite = mode == "rewrite";
    if (!stage)
    {
        const zoned_file_set members{rig.metadata.devices, rig.devices};
        write_log::devices logs{leg};
        auto dummy =
            std::make_shared<v9_zoned>(std::make_shared<v9_media>("unused", hc620_geometry, 1), rig.metadata.scheduler);
        logs[0] = make_timed_member(std::make_shared<timing_model>(1, log_leg), 0, leg, dummy).metadata;
        fs = std::make_unique<cli::logged_mount>(members, "vol", logs, true, 16_MiB, true);
        worker = std::make_unique<cli::log_maintenance>(*fs);
    }
    // Let the stream start behind small random writes which the worker
    // still has to place.
    if (fs && backlog && !rewrite)
    {
        const byte_buffer page(4_KiB, 42);
        std::mt19937_64 random(47011); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
        for (unsigned i = 0; i < backlog; ++i)
        {
            auto lock = worker->acquire(false, true);
            worker->request(lock, [&] { fs->write(4, random() % (backlog_bytes / 4_KiB) * 4_KiB, page, false); });
        }
        auto lock = worker->acquire(true);
        fs->sync();
    }
    const byte_buffer chunk(1_MiB);
    std::vector<std::uint64_t> writes(count);
    std::vector<std::uint64_t> waits(count);
    // Count later arrivals which completed before each request.
    std::vector<unsigned> overtakes(count);
    std::vector<unsigned> windows(count);
    std::vector<unsigned> attempts(count);
    std::vector<std::string> refusal(count);
    std::atomic<unsigned> completed = 0;

    struct stage_queue
    {
        std::mutex& guard;

        auto acquire() const
        {
            return std::unique_lock(guard);
        }
    } owner{mutex};

    cli::fair_requests gate;
    std::latch ready(depth + 1);
    std::atomic<unsigned> next = 0;
    std::vector<std::future<void>> clients;
    clients.reserve(depth);
    for (unsigned i = 0; i < depth; ++i)
    {
        clients.push_back(
            std::async(
                std::launch::async,
                [&]
                {
                    ready.arrive_and_wait();
                    for (auto index = next++; index < count; index = next++)
                    {
                        const auto arrival = cli::monotonic_ns();
                        const auto earlier = completed.load();
                        if (stage)
                        {
                            auto lock = gate.acquire(owner, [] { return false; });
                            waits[index] = cli::monotonic_ns() - arrival;
                            stage->write(2, index * 1_MiB, chunk);
                        }
                        else
                        {
                            auto lock = worker->acquire(false, true);
                            waits[index] = cli::monotonic_ns() - arrival;
                            worker->request(
                                lock,
                                [&]
                                {
                                    ++attempts[index];
                                    try
                                    {
                                        fs->write(2, index * 1_MiB, chunk, mode == "buffered");
                                    }
                                    catch (const logged_session::retry& e)
                                    {
                                        refusal[index] = e.what();
                                        windows[index] += refusal[index] == "reference window full";
                                        throw;
                                    }
                                }
                            );
                        }
                        writes[index] = cli::monotonic_ns() - arrival;
                        overtakes[index] = completed++ - earlier;
                    }
                }
            )
        );
    }
    const auto before = model.totals();
    const auto start = cli::monotonic_ns();
    ready.arrive_and_wait();
    for (auto& client : clients)
    {
        client.get();
    }
    if (stage)
    {
        stage->sync();
    }
    else
    {
        auto lock = worker->acquire(true);
        fs->sync();
    }
    const auto ns = cli::monotonic_ns() - start;
    const auto io = model.totals() - before;
    worker.reset();
    const auto stats = fs ? fs->log_stats() : fs_log_stats{};
    check((backlog || io.data_write_bytes >= count * 2_MiB) && io.data_writes, "missing threaded data");
    std::cout << "threaded " << mode << " MiB " << count << " MiB/s " << count * 1e9 / static_cast<double>(ns)
              << " commands " << io.commands << " data " << io.data_writes << " mean_KiB "
              << io.data_write_bytes / io.data_writes / 1024 << " seeks " << io.other_seeks << " flush " << io.flushes
              << " fua " << io.fua_writes << " installs " << stats.batches << " retries " << stats.retries << " packed "
              << stats.pages << " dirty_MiB " << stats.dirty / 1_MiB;
    const auto worst = std::ranges::max_element(writes) - writes.begin();
    std::cout << " worst_MiB " << worst << " attempts " << attempts[worst] << " window_refusals " << windows[worst]
              << " completed_during " << overtakes[worst];
    if (!refusal[worst].empty())
    {
        std::cout << " last_refusal \"" << refusal[worst] << '"';
    }
    report("write", writes);
    report("acquire", waits);
    std::cout << " passed_max " << std::ranges::max(overtakes) << '\n' << std::flush;
    check(!rewrite || writes.back() <= 2'000'000'000, "rewrite stalled behind the backlog");
    return {io, ns};
}

result measure(unsigned count, std::string_view mode, bool realtime, unsigned backlog = 0)
{
    v9_rig rig({raid_layout::raid10, 4}, zones + 4);
    {
        auto array = rig.create(zones);
        array->create_volume("vol", zones);
        const bool rewrite = mode == "rewrite";
        shora_fs fs(*array, "vol", shora_fs::mode::format, rewrite ? 655360 : backlog ? 65536 : 8192, 3);
        fs.create("stream");
        fs.create("sync");
        if (backlog)
        {
            const byte_buffer chunk(1_MiB, rewrite ? 0 : 17);
            const auto old = fs.create("old").ino;
            check(old == 4, "unexpected inode");
            for (std::uint64_t at = 0; at < (rewrite ? 32_GiB : backlog_bytes); at += chunk.size())
            {
                fs.write(rewrite ? 2 : old, at, chunk);
            }
        }
        fs.sync();
        array->checkpoint();
    }
    rig.restart();
    const auto leg = std::make_shared<v9_device>(std::make_shared<v9_media>("log", 4_GiB), rig.metadata.scheduler);
    if (mode != "stage")
    {
        // Keep the full binding audit outside the timing model.
        const zoned_file_set members{rig.metadata.devices, rig.devices};
        const write_log::devices logs{leg};
        write_log_fence::bind(members, "vol", logs, write_log_fence::mode::single);
        if (mode == "rewrite")
        {
            logged_session seed(members, "vol", logs, logged_session::mode::writable);
            const byte_buffer page(4_KiB, 42);
            std::mt19937_64 random(47011); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
            for (unsigned i = 0; i < backlog; ++i)
            {
                seed.write(2, random() % (32_GiB / 4_KiB) * 4_KiB, page);
            }
            seed.close();
            std::cout << "seed pages " << backlog << " dirty_MiB " << seed.stats().dirty_bytes / 1_MiB << '\n'
                      << std::flush;
        }
    }
    const auto model = std::make_shared<timing_model>(4, log_member(realtime));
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
        array_options options;
        if (realtime)
        {
            options.io = std::make_shared<io::engine>(io::backend::threads);
        }
        array = rig.open(true, options);
        stage = std::make_unique<shora_fs>(*array, "vol", shora_fs::mode::mount);
        stage->enable_staging(std::make_shared<v9_scratch>("scratch", 64_MiB));
        stage->enable_append_batching(true, 8_MiB, true);
    }
    if (realtime)
    {
        return threaded(rig, *model, stage.get(), leg, mode, count, backlog);
    }
    if (!stage)
    {
        const zoned_file_set members{rig.metadata.devices, rig.devices};
        const write_log::devices logs{leg};
        const auto clock = [model] { return static_cast<std::int64_t>(model->now()); };
        log =
            std::make_unique<logged_session>(members, "vol", logs, logged_session::mode::writable, std::nullopt, clock);
        log->enable_pipeline(mutex, io::backend::inline_only);
        // One 2 GiB/s leg, 50 us per flush or FUA. Its work is serial
        // with the member barriers that precede log body submission.
        auto transfer = [model](std::uint64_t bytes)
        { model->wait_until(model->sync() + log_leg.command_ns + bytes * 1'000'000'000 / 2_GiB); };
        leg->observe_read = [transfer](auto, auto bytes) { transfer(bytes.size()); };
        leg->observe_write = [transfer](auto, auto bytes) { transfer(bytes); };
        leg->before_barrier = [&] { model->wait_until(model->sync() + log_leg.rotation_ns + log_leg.command_ns); };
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
    // A freshly bound array may still need its recovery checkpoint.
    // Charge it here as the mounted worker does on the first refusal.
    if (log && log->remap_pending())
    {
        check(log->background_step(guard, log->background_budget(), true).remap, "missing recovery checkpoint");
    }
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
    unsigned refusals = 0;
    unsigned blocked = 0;
    unsigned longest = 0;
    while (completed < count)
    {
        bool refused = false;
        try
        {
            write();
            blocked = 0;
        }
        catch (const logged_session::retry& e)
        {
            check(mode == "rewrite", "unexpected FIFO refusal");
            refused = true;
            refusals += std::string_view(e.what()) == "reference window full";
            longest = std::max(longest, ++blocked);
        }
        if (mode == "mixed" && completed % depth == 0)
        {
            // Another file, one synchronous write per 16 completions,
            // with the stream FIFO still full. It covers the same prefix.
            const auto begin = model->sync();
            log->write(3, 0, page);
            log->sync();
            syncs.push_back(model->sync() - begin);
        }
        if (log && (refused || log->needs_service()))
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
                if (refused || mode == "mixed" || std::exchange(ran, true))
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
            const auto step = log->background_step(guard, log->background_budget(), refused, overlap);
            check(!refused || step.edits, "no progress on retry");
            installs += step.edits;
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
    if (mode == "rewrite")
    {
        std::cout << " window_refusals " << refusals << " consecutive_waits " << longest;
    }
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
    check(mode != "rewrite" || writes.back() <= 2'000'000'000, "rewrite stalled behind the backlog");
    return out;
}
} // namespace

int main(int argc, char** argv)
try
{
    const bool realtime = argc >= 3 && std::string_view(argv[2]) == "--realtime";
    const bool rewrite = argc == 5 && std::string_view(argv[4]) == "--rewrite";
    check(
        argc == 2 || (realtime && argc <= 4) || (rewrite && (realtime || std::string_view(argv[2]) == "--model")),
        "usage: shora_fs_log_stream MiB [--realtime [BACKLOG_PAGES] | (--model|--realtime) BACKLOG_PAGES --rewrite]"
    );
    const auto n = std::stoul(argv[1]);
    const auto backlog = argc >= 4 ? static_cast<unsigned>(std::stoul(argv[3])) : 0;
    check(!rewrite || backlog, "expected a rewrite backlog");
    check(n >= (backlog ? 256UL : 4096UL) && n <= 32768, "expected 4096..32768 MiB");
    const auto count = static_cast<unsigned>(n);
    if (backlog)
    {
        measure(count, rewrite ? "rewrite" : "direct", realtime, backlog);
        return 0;
    }
    const auto stage = measure(count, "stage", realtime);
    const auto direct = measure(count, "direct", realtime);
    const auto buffered = measure(count, "buffered", realtime);
    if (!realtime)
    {
        measure(count, "mixed", false);
    }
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
