// Live sequencer and installer on timed sparse members. The wall
// clock includes host contention, unlike shora_fs_log_mixes.
#include "../apps/shorafs/logged_mount.hpp"
#include "../tests/support/v9.hpp"
#include "log-timing.hpp"

#include <future>
#include <random>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using timer = std::chrono::steady_clock;
using samples = std::vector<std::uint64_t>;

v9_rig seed(bool soak)
{
    const auto zones = soak ? 44U : 20U;
    v9_rig disk({raid_layout::raid10, 4}, zones + 4, 2_GiB);
    auto array = disk.create(zones, 64_KiB);
    array->create_volume("vol", zones);
    shora_fs fs(*array, "vol", shora_fs::mode::format, 262144, 3);
    const byte_buffer chunk(1_MiB);
    for (const auto* name : {"random", "stream"})
    {
        const auto ino = fs.create(name).ino;
        for (unsigned i = 0; i < 512; ++i)
        {
            fs.write(ino, i * 1_MiB, chunk);
        }
    }
    fs.sync();
    array->checkpoint();
    return disk;
}

void run(const v9_rig& disk, std::string_view mode, unsigned rate, unsigned seconds, bool soak = false)
{
    const auto media = std::make_shared<v9_media>("leg", soak ? 512_MiB : 4_GiB);
    write_log::devices logs{std::make_shared<v9_device>(media, disk.metadata.scheduler)};
    zoned_file_set members{disk.metadata.devices, disk.devices};
    write_log_fence::bind(members, "vol", logs, write_log_fence::mode::single);
    const auto drives = std::make_shared<timing_model>(4, log_member(true));
    for (unsigned i = 0; i < 4; ++i)
    {
        const auto timed = make_timed_member(drives, i, members.metadata[i], members.data[i]);
        members.metadata[i] = timed.metadata;
        members.data[i] = timed.data;
    }
    const auto ssd = std::make_shared<timing_model>(1, log_leg);
    const auto unused = std::make_shared<v9_media>("unused", hc620_geometry, 1);
    const auto dummy = std::make_shared<v9_zoned>(unused, disk.metadata.scheduler);
    logs[0] = make_timed_member(ssd, 0, logs[0], dummy).metadata;

    cli::logged_mount fs(members, "vol", logs, true, 0, false);
    fs.allow_fast_close();
    const bool random = mode == "random";
    const byte_buffer chunk(1_MiB);
    const byte_buffer page(4_KiB, 42);
    const auto start = timer::now();
    const auto end = start + std::chrono::seconds(seconds);
    samples times;
    unsigned writes = 0;
    unsigned unpaced = 0;
    unsigned uninterrupted = 0;
    double elapsed = 0;
    fs_log_stats prior;
    const auto overwrite = [&](unsigned i) { fs.write(2, (i * 7919ULL % 131072) * 4_KiB, page, false); };
    {
        cli::log_maintenance worker(fs);
        auto scatter = std::async(
            std::launch::async,
            [&]
            {
                while (timer::now() < end)
                {
                    auto guard = worker.acquire(false, true);
                    worker.request(guard, [&] { overwrite(writes); });
                    ++writes;
                    guard.unlock();
                    std::this_thread::sleep_until(
                        start + std::chrono::nanoseconds(1000000000LL * writes / (soak ? 3000 : 10000))
                    );
                }
            }
        );
        std::vector<std::future<samples>> clients;
        clients.reserve(random ? rate : 1U);
        for (unsigned lane = 0; lane < (random ? rate : 1U); ++lane)
        {
            clients.push_back(
                std::async(
                    std::launch::async,
                    [&, lane]
                    {
                        samples result;
                        std::mt19937 rng(47 + lane); // NOLINT(bugprone-random-generator-seed) Repeat each stream.
                        while (timer::now() < end)
                        {
                            const auto offset = random ? (rng() % 131072) * 4_KiB : result.size() % 512 * 1_MiB;
                            const auto length = random ? 4_KiB : 1_MiB;
                            const auto begin = timer::now();
                            auto guard = worker.acquire(false, mode == "write");
                            if (random)
                            {
                                if (auto fill = fs.prepare_read_hint(3, offset, length))
                                {
                                    guard.unlock();
                                    fill();
                                    guard.lock();
                                }
                            }
                            worker.request(
                                guard,
                                [&]
                                {
                                    if (mode == "write")
                                    {
                                        fs.write(3, offset, chunk, false);
                                    }
                                    else
                                    {
                                        check(fs.read(3, offset, length).size() == length, "short read");
                                    }
                                }
                            );
                            guard.unlock();
                            result.push_back(
                                std::chrono::duration_cast<std::chrono::microseconds>(timer::now() - begin).count()
                            );
                            if (rate && !random)
                            {
                                std::this_thread::sleep_until(
                                    start + std::chrono::nanoseconds(result.size() * 1000000000 / rate)
                                );
                            }
                        }
                        return result;
                    }
                )
            );
        }
        for (auto& task : clients)
        {
            const auto lane = task.get();
            times.insert(times.end(), lane.begin(), lane.end());
        }
        scatter.get();
        if (soak)
        {
            elapsed = std::chrono::duration<double>(timer::now() - start).count();
            {
                auto guard = worker.acquire();
                prior = fs.log_stats();
            }
            // A credit retry can precede the first paced admission.
            // Count both edges and cap offers at two full rings.
            for (; unpaced < 225556; ++unpaced)
            {
                auto guard = worker.acquire(false, true);
                worker.request(guard, [&] { overwrite(writes + unpaced); });
                const auto stats = fs.log_stats();
                if (stats.profile.pacing.count != prior.profile.pacing.count)
                {
                    break;
                }
                if (stats.retries == prior.retries)
                {
                    ++uninterrupted;
                }
            }
        }
    }
    if (!soak)
    {
        elapsed = std::chrono::duration<double>(timer::now() - start).count();
    }
    fs.finish(false);
    std::ranges::sort(times);
    check(!times.empty(), "no foreground traffic");
    const auto stats = fs.log_stats();
    if (soak)
    {
        std::cout << "sustained_paced=" << prior.profile.pacing.count << " installed_before=" << prior.pages
                  << " occupied_before=" << prior.occupied << " burst_unpaced=" << unpaced
                  << " before_either=" << uninterrupted << " burst_retries=" << stats.retries - prior.retries
                  << " foreground_rate=" << static_cast<double>(times.size()) / elapsed << ' ';
    }
    std::cout << mode << " rate_or_depth=" << rate << " seconds=" << elapsed << " writes=" << writes
              << " count=" << times.size() << " p50_us=" << times[times.size() / 2]
              << " p99_us=" << times[times.size() * 99 / 100] << " max_us=" << times.back()
              << " installed=" << stats.pages << " refused=" << stats.profile.refused.count << '\n'
              << std::flush;
}
} // namespace

int main(int argc, char** argv)
try
{
    // Give each trial a deep copy of the same media.
    const bool soak = argc > 2;
    const auto disk = seed(soak);
    const auto seconds = argc > 1 ? static_cast<unsigned>(std::stoul(argv[1])) : 5U;
    if (soak)
    {
        const std::string_view mode(argv[2]);
        check(mode == "random" || mode == "read" || mode == "write", "expected random, read or write");
        run(disk, mode, mode == "random" ? 1 : 40, seconds, true);
        return 0;
    }
    for (const auto* mode : {"read", "write"})
    {
        for (auto rate : {50U, 200U, 0U})
        {
            run(v9_rig(disk), mode, rate, seconds);
        }
    }
    for (auto depth : {1U, 32U})
    {
        run(v9_rig(disk), "random", depth, seconds);
    }
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
