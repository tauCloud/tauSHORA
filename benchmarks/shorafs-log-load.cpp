// Sparse RAID10 members. Compare the session before and after RFC 0047
// extent records using the same client requests and member counters.
#include <tau/shora/device/timed_device.hpp>
#include <tau/shora/fs/logged_session.hpp>
#include "../tests/support/v9.hpp"

#include <chrono>
#include <condition_variable>
#include <future>
#include <random>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using timer = std::chrono::steady_clock;
using session = logged_session;
constexpr unsigned depth = 16;
constexpr auto page = 4_KiB;

// The old session splits a client write into 64 KiB frames.
template <class T>
void configure(T& fs, std::mutex& mutex)
{
    if constexpr (requires { fs.enable_pipeline(mutex); })
    {
        fs.enable_pipeline(mutex);
    }
}

template <class T>
std::size_t budget(const T& fs)
{
    if constexpr (requires { fs.background_budget(); })
    {
        return fs.background_budget();
    }
    return 128;
}

void run(std::string_view mode, unsigned mib, unsigned log_mib)
{
    v9_rig rig{{raid_layout::raid10, 4}, 100, 16_GiB, hc620_geometry};
    const byte_buffer chunk(1_MiB);
    {
        auto array = rig.create(96, 64_KiB);
        array->create_volume("bench", 96);
        shora_fs fs(*array, "bench", shora_fs::mode::format, 65536, 3);
        fs.create("stream");
        fs.create("random");
        fs.create("sync");
        for (unsigned i = 0; i < 4; ++i)
        {
            fs.write(3, i * chunk.size(), chunk);
        }
        fs.write(4, 0, byte_buffer(page));
        fs.sync();
        array->checkpoint();
    }
    rig.restart();
    zoned_file_set members{rig.metadata.devices, rig.devices};
    const auto scheduler = rig.metadata.scheduler;
    const auto leg = std::make_shared<v9_device>(std::make_shared<v9_media>("log", log_mib * 1_MiB), scheduler);
    write_log::devices logs{leg};
    write_log_fence::bind(members, "bench", logs, write_log_fence::mode::single);
    const auto model = std::make_shared<timing_model>(4);
    for (unsigned i = 0; i < 4; ++i)
    {
        const auto disk = make_timed_member(model, i, members.metadata[i], members.data[i]);
        members.metadata[i] = disk.metadata;
        members.data[i] = disk.data;
    }
    std::mutex mutex;
    session fs(members, "bench", logs, session::mode::writable);
    configure(fs, mutex);
    const auto width = std::min(fs.max_write(), chunk.size());
    check(1_MiB % width == 0, "bad request geometry");
    const auto start_ns = model->sync();
    const auto initial = model->totals();
    const auto log_start = leg->write_bytes;
    std::condition_variable wake;
    unsigned waiting = 0;
    unsigned turns = 0;
    unsigned completed = 0;
    unsigned issued = 0;
    double longest_append = 0;
    double longest_turn = 0;
    std::size_t synced = 0;
    unsigned overwritten = 0;
    unsigned during = 0;
    std::uint64_t packed = 0;
    std::uint64_t carried = 0;
    std::uint64_t retries = 0;
    bool stopping = false;
    const auto start = timer::now();
    // A failed participant must wake peers waiting for its progress.
    std::exception_ptr failure;
    auto start_task = [&](auto task)
    {
        return std::async(
            std::launch::async,
            [&, task]
            {
                try
                {
                    task();
                }
                catch (...)
                {
                    const std::scoped_lock lock(mutex);
                    if (!failure)
                    {
                        failure = std::current_exception();
                    }
                    wake.notify_all();
                }
            }
        );
    };
    auto wait = [&](auto& lock, auto ready)
    {
        wake.wait(lock, [&] { return failure || ready(); });
        if (failure)
        {
            std::rethrow_exception(failure);
        }
    };
    auto worker = start_task(
        [&]
        {
            std::unique_lock lock(mutex);
            for (;;)
            {
                wait(lock, [&] { return waiting || stopping || fs.needs_service(budget(fs)); });
                const auto s = fs.stats();
                if (stopping && s.applied == s.visible)
                {
                    return;
                }
                const auto begin = timer::now();
                auto step = fs.background_step(lock, budget(fs), stopping || waiting);
                longest_turn =
                    std::max(longest_turn, std::chrono::duration<double, std::micro>(timer::now() - begin).count());
                ++turns;
                waiting = 0;
                packed += step.pages;
                carried += step.carried;
                wake.notify_all();
                if (!(turns % 512))
                {
                    const std::scoped_lock guard(scheduler->mutex);
                    scheduler->trace.clear();
                }
                if (!step.edits && !step.remap)
                {
                    wake.wait_for(lock, std::chrono::milliseconds(1));
                }
            }
        }
    );
    auto request = [&](auto& lock, auto operation)
    {
        for (;;)
        {
            try
            {
                operation();
                wake.notify_all();
                return;
            }
            catch (const session::retry&)
            {
                const auto before = turns;
                ++waiting;
                ++retries;
                wake.notify_all();
                wait(lock, [&] { return before != turns; });
                wake.notify_all();
            }
        }
    };
    const bool mixed = mode == "mixed";
    const bool stream = mode != "random";
    const unsigned random_count = mixed ? 8 * mib : stream ? 0 : 256 * mib;
    std::vector<std::future<void>> writers;
    auto launch = [&](auto f) { writers.push_back(start_task(f)); };
    std::vector<double> waits;
    double longest = 0;
    if (random_count)
    {
        launch(
            [&]
            {
                std::mt19937 rng(4701); // NOLINT(bugprone-random-generator-seed): reproducible workloads
                for (unsigned i = 0; i < random_count; ++i)
                {
                    const auto offset = rng() % 1024 * page;
                    const auto begin = timer::now();
                    std::unique_lock lock(mutex);
                    if (mixed)
                    {
                        wait(lock, [&] { return i / 8 < completed + depth; });
                    }
                    request(lock, [&] { fs.write(3, offset, std::span(chunk).first(page)); });
                    ++overwritten;
                    longest =
                        std::max(longest, std::chrono::duration<double, std::micro>(timer::now() - begin).count());
                    if (!(i % 65536))
                    {
                        const std::scoped_lock guard(scheduler->mutex);
                        scheduler->trace.clear();
                    }
                }
            }
        );
    }
    if (mixed)
    {
        launch(
            [&]
            {
                for (unsigned i = 0; i < mib; ++i)
                {
                    {
                        std::unique_lock lock(mutex);
                        wait(lock, [&] { return i < completed + depth; });
                    }
                    const auto begin = timer::now();
                    std::unique_lock lock(mutex);
                    request(lock, [&] { fs.write(4, 0, std::span(chunk).first(page)); });
                    fs.sync();
                    waits.push_back(std::chrono::duration<double, std::micro>(timer::now() - begin).count());
                }
            }
        );
    }
    if (stream)
    {
        for (unsigned i = 0; i < (mode == "fsync" ? 1 : depth); ++i)
        {
            launch(
                [&]
                {
                    for (;;)
                    {
                        const auto begin = timer::now();
                        std::unique_lock lock(mutex);
                        if (issued++ >= mib)
                        {
                            return;
                        }
                        for (auto bytes = std::span(chunk); !bytes.empty(); bytes = bytes.subspan(width))
                        {
                            request(lock, [&] { fs.append(2, bytes.first(width)); });
                        }
                        if (mode == "fsync")
                        {
                            fs.sync();
                        }
                        longest_append = std::max(
                            longest_append,
                            std::chrono::duration<double, std::micro>(timer::now() - begin).count()
                        );
                        if (++completed == mib)
                        {
                            synced = waits.size();
                            during = overwritten;
                        }
                        wake.notify_all();
                    }
                }
            );
        }
    }
    for (auto& writer : writers)
    {
        writer.get();
    }
    {
        const std::scoped_lock lock(mutex);
        stopping = true;
        wake.notify_all();
    }
    worker.get();
    if (failure)
    {
        std::rethrow_exception(failure);
    }
    const auto seconds = std::chrono::duration<double>(timer::now() - start).count();
    const auto virtual_ns = model->sync() - start_ns;
    const auto io = model->totals() - initial;
    const auto gib = mib / 1024.0;
    const auto file = fs.stat(2);
    check(file && file->size == completed * 1_MiB, "short append");
    std::cout << mode << " MiB " << mib << " ring " << fs.stats().ring_bytes << " width " << width << " seconds "
              << seconds << " MiB/s " << completed / seconds << " random/s " << random_count / seconds
              << " max_random_us " << longest << " commands/GiB " << static_cast<double>(io.commands) / gib
              << " flush/GiB " << static_cast<double>(io.flushes) / gib << " fua/GiB "
              << static_cast<double>(io.fua_writes) / gib << " model_s " << static_cast<double>(virtual_ns) / 1e9
              << " log_MiB " << (leg->write_bytes - log_start) / 1_MiB << " turns " << turns << " pages " << packed
              << " copies " << carried << " retries " << retries << " max_turn_us " << longest_turn << " max_append_us "
              << longest_append;
    if (!waits.empty())
    {
        std::cout << " concurrent_random " << during << " concurrent_sync " << synced;
        std::ranges::sort(waits);
        std::cout << " sync_us " << waits[(mib - 1) / 2] << ' ' << waits[mib - 1 - mib / 100] << ' ' << waits.back();
    }
    std::cout << '\n';
}
} // namespace

int main(int argc, char** argv)
try
{
    check(argc == 4, "usage: shora_fs_log_load stream|random|mixed|fsync MiB log_MiB");
    const std::string_view mode(argv[1]);
    check(mode == "stream" || mode == "mixed" || mode == "random" || mode == "fsync", "unknown workload");
    const auto mib = std::stoul(argv[2]);
    const auto log_mib = std::stoul(argv[3]);
    check(mib && mib < UINT32_MAX / 256 && log_mib && log_mib <= UINT32_MAX, "invalid workload size");
    run(mode, static_cast<unsigned>(mib), static_cast<unsigned>(log_mib));
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
