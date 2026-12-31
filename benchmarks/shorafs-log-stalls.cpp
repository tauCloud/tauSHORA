// Drive the mount's actual sequencer, worker and shutdown on sparse media.
#include "../apps/shorafs/logged_mount.hpp"
#include "../tests/support/v9.hpp"
#include "log-timing.hpp"

#include <future>
#include <latch>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using timer = std::chrono::steady_clock;
constexpr auto page = 4_KiB;
constexpr auto size = 32_GiB;
constexpr unsigned depth = 32;

double elapsed(timer::time_point start)
{
    return std::chrono::duration<double, std::milli>(timer::now() - start).count();
}

v9_rig dense_file(std::uint64_t& arena)
{
    v9_rig rig({raid_layout::raid10, 4});
    const byte_buffer chunk(1_MiB);
    {
        auto array = rig.create();
        array->create_volume("files", 130);
        arena = array->metadata_bytes();
        shora_fs fs(*array, "files", shora_fs::mode::format, 655360, 3);
        fs.create("random");
        for (std::uint64_t at = 0; at < size; at += chunk.size())
        {
            fs.write(2, at, chunk);
        }
        fs.sync();
        array->checkpoint();
    }
    return rig;
}

void run(
    const v9_rig& image,
    std::uint64_t arena,
    std::string_view mode,
    unsigned capacity,
    unsigned requests,
    unsigned seed_value
)
{
    const bool first = mode == "first" || mode == "stop";
    const bool full = mode == "full" || mode == "full-mixed";
    const bool mixed = mode == "mixed" || mode == "full-mixed";
    check(first || full || mixed || mode == "random", "unknown workload");
    std::cout << mode << " log_mib=" << capacity << " requests=" << requests << '\n' << std::flush;
    v9_rig rig(image);
    const byte_buffer chunk(1_MiB);
    zoned_file_set members{rig.metadata.devices, rig.devices};
    const auto leg =
        std::make_shared<v9_device>(std::make_shared<v9_media>("log", capacity * 1_MiB), rig.metadata.scheduler);
    write_log::devices logs{leg};
    write_log_fence::bind(members, "files", logs, write_log_fence::mode::single);
    const byte_buffer block(page, 17);
    if (first || full)
    {
        logged_session seed(members, "files", logs, logged_session::mode::writable);
        std::mt19937 rng(seed_value);
        std::vector<bool> used(size / page);
        // Leave room for the two creates, then start 32 writers.
        while (full ? seed.stats().free_frames > 2 : seed.stats().dirty_bytes < 1331_MiB)
        {
            auto slot = rng() % used.size();
            if (!used[slot])
            {
                used[slot] = true;
                seed.write(2, slot * page, block);
            }
        }
        seed.close();
        std::cout << "seed_dirty=" << seed.stats().dirty_bytes << " seed_occupied=" << seed.stats().occupied_bytes
                  << " free_frames=" << seed.stats().free_frames << '\n'
                  << std::flush;
    }
    const auto disks = std::make_shared<timing_model>(4, log_member(true));
    for (unsigned i = 0; i < 4; ++i)
    {
        const auto disk = make_timed_member(disks, i, members.metadata[i], members.data[i]);
        members.metadata[i] = disk.metadata;
        members.data[i] = disk.data;
    }
    const auto flash = std::make_shared<timing_model>(1, log_leg);
    auto dummy =
        std::make_shared<v9_zoned>(std::make_shared<v9_media>("unused", hc620_geometry, 1), rig.metadata.scheduler);
    logs[0] = make_timed_member(flash, 0, leg, dummy).metadata;
    auto start = timer::now();
    member_io_counters last{};
    member_io_counters prior{};
    auto report = [&](const char* phase)
    {
        const auto a = disks->totals();
        const auto b = flash->totals();
        const auto d = a - last;
        const auto l = b - prior;
        std::cout << phase << " ms=" << elapsed(start) << " commands=" << d.commands << " reads=" << d.reads
                  << " read_bytes=" << d.read_bytes << " seeks=" << d.other_seeks + d.readback_seeks
                  << " data_reads=" << d.data_reads << " data_read_seeks=" << d.data_read_seeks
                  << " data_read_ms=" << d.data_read_ns / 1000000 << " busy_ms=" << d.busy_ns / 1000000
                  << " data_writes=" << d.data_writes << " metadata_writes=" << d.metadata_writes
                  << " fua=" << d.fua_writes << " flush=" << d.flushes << " log_reads=" << l.reads
                  << " log_read_bytes=" << l.read_bytes << " log_writes=" << l.metadata_writes
                  << " log_flush=" << l.flushes << '\n'
                  << std::flush;
        last = a;
        prior = b;
        start = timer::now();
    };
    cli::logged_mount fs(members, "files", logs, true, 16_MiB, true);
    report("mount");
    const auto stream = fs.create("stream", 1, {}).ino;
    const auto buffered = fs.create("buffered", 1, {}).ino;
    // The file index follows the native map and is the final arena.
    // Count a single replica of each 4 KiB tree page.
    std::uint64_t tree_pages = 0;
    rig.metadata.simulated.front()->observe_write = [&](auto at, auto bytes)
    {
        if (at >= arena)
        {
            tree_pages += bytes / page;
        }
    };
    std::promise<void> cold;
    std::atomic<bool> started = false;
    if (first)
    {
        for (auto& disk : rig.simulated)
        {
            disk->data.observe_read = [&](auto, auto)
            {
                if (!started.exchange(true))
                {
                    cold.set_value();
                }
            };
        }
    }
    const auto mounted = disks->totals();
    const auto begin_work = timer::now();
    auto worker = std::make_unique<cli::log_maintenance>(fs);
    auto write = [&](auto ino, auto at, const auto& data, bool cache = false)
    {
        const auto begin = timer::now();
        auto lock = worker->acquire(false, true);
        const auto wait = elapsed(begin);
        const auto retries = fs.log_stats().retries;
        worker->request(lock, [&] { fs.write(ino, at, data, cache); });
        const auto duration = elapsed(begin);
        if (duration >= 900)
        {
            std::cout << "slow_ms=" << duration << " acquire_ms=" << wait
                      << " concurrent_retries=" << fs.log_stats().retries - retries << " ino=" << ino << '\n';
        }
        return duration;
    };
    double maximum = 0;
    if (first)
    {
        // Start inside an install, during verification of the new pack.
        check(cold.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready, "no pack readback");
        if (mode == "first")
        {
            auto one = std::async(std::launch::async, [&] { return write(stream, 0, chunk); });
            const auto begin = timer::now();
            for (unsigned i = 0; i < 4; ++i)
            {
                write(buffered, i * chunk.size(), chunk, true);
            }
            const auto before = timer::now();
            {
                auto lock = worker->acquire(true);
                fs.sync();
            }
            const auto sync = elapsed(before);
            const auto total = elapsed(begin);
            const auto direct = one.get();
            maximum = std::max(total, direct);
            std::cout << "direct_ms=" << direct << " buffered_sync_ms=" << total << " sync_ms=" << sync << '\n'
                      << std::flush;
        }
    }
    else
    {
        std::latch ready(depth + 1);
        std::atomic<unsigned> next = 0;
        std::vector<std::future<double>> clients;
        clients.reserve(depth);
        for (unsigned i = 0; i < depth; ++i)
        {
            clients.push_back(
                std::async(
                    std::launch::async,
                    [&, i]
                    {
                        std::mt19937 rng(seed_value + i);
                        double longest = 0;
                        ready.arrive_and_wait();
                        while (next++ < requests)
                        {
                            longest = std::max(longest, write(2, rng() % (size / page) * page, block));
                        }
                        return longest;
                    }
                )
            );
        }
        ready.arrive_and_wait();
        unsigned emitted = 0;
        double slow = 0;
        while (mixed && next < requests && emitted < 2048)
        {
            slow = std::max(slow, write(stream, emitted++ * chunk.size(), chunk));
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        double longest = 0;
        for (auto& client : clients)
        {
            longest = std::max(longest, client.get());
        }
        maximum = std::max(longest, slow);
        std::cout << "requests=" << requests << " random_max_ms=" << longest << " stream_mib=" << emitted
                  << " stream_max_ms=" << slow << '\n'
                  << std::flush;
    }
    const auto work = elapsed(begin_work);
    report("work");
    const auto shutdown = timer::now();
    worker.reset();
    const auto install = elapsed(begin_work);
    report("join");
    fs.finish(false);
    const auto unmount = elapsed(shutdown);
    report("close");
    const auto s = fs.log_stats();
    std::cout << "dirty=" << s.dirty << " occupied=" << s.occupied << " capacity=" << s.capacity
              << " batches=" << s.batches << " pages=" << s.pages << " retries=" << s.retries << '\n'
              << std::flush;
    const auto totals = disks->totals() - mounted;
    std::cout << "unmount_ms=" << unmount << " iops=" << requests * 1000.0 / work
              << " pages_per_second=" << static_cast<double>(s.pages) * 1000 / install << " tree_pages=" << tree_pages
              << " metadata_bytes=" << totals.metadata_write_bytes << " data_reads=" << totals.data_reads
              << " data_read_seeks=" << totals.data_read_seeks << " data_read_ms=" << totals.data_read_ns / 1000000
              << " busy_ms=" << totals.busy_ns / 1000000 << " flush=" << totals.flushes << " fua=" << totals.fua_writes
              << '\n';
    check(!totals.data_reads, "installation read old data");
    check(unmount < 1000, "slow unmount");
    check(maximum < (first ? 200 : 1000), "request stalled");
    if (first)
    {
        check(s.batches == 1 && s.pages <= 1024 && s.dirty >= 1327_MiB, "drained past one turn");
    }
    if (capacity == 32 && requests == 4800)
    {
        check(s.batches, "log rollover stalled");
    }
}
} // namespace

int main(int argc, char** argv)
try
{
    check(argc >= 4 && argc % 3 == 1, "usage: shora_fs_log_stalls MODE LOG_MIB REQUESTS [...]");
    std::uint64_t arena = 0;
    const auto image = dense_file(arena);
    bool passed = true;
    for (int i = 1; i < argc; i += 3)
    {
        try
        {
            run(image, arena, argv[i], std::stoul(argv[i + 1]), std::stoul(argv[i + 2]), 12345);
        }
        catch (const std::exception& e)
        {
            std::cerr << argv[i] << ' ' << e.what() << '\n';
            passed = false;
        }
    }
    return passed ? 0 : 1;
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
