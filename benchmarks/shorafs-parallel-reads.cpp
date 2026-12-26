// Offline only, synthetic member service time. No FUSE or kernel submission.
#include <tau/shora/fs/maintenance.hpp>
#include <tau/shora/io/engine.hpp>
#include "../apps/shorafs/fair_requests.hpp"
#include "../tests/support/v9.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <iomanip>
#include <iostream>
#include <span>
#include <stdexcept>
#include <thread>
#include <vector>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using clock_t = std::chrono::steady_clock;
constexpr unsigned requests = 256;
constexpr std::uint64_t unit = 64_KiB, page = 4_KiB;
enum class pattern
{
    cold,
    packed,
    pinned,
    replay
};

const char* name(pattern p)
{
    if (p == pattern::replay)
    {
        return "replay";
    }
    return p == pattern::cold ? "cold" : (p == pattern::packed ? "packed" : "pinned");
}

std::uint64_t address(pattern p, unsigned i)
{
    if (p == pattern::packed)
    {
        return i * (2 * page);
    }
    return ((i * 137u + 27) % requests) * unit + (i % 16) * page;
}

byte_buffer data(std::uint64_t offset)
{
    byte_buffer out(page, static_cast<std::uint8_t>((offset / page * 17 + offset / unit) % 251 + 1));
    return out;
}

void trial(const v9_rig& image, unsigned rep, bool t1, pattern workload, unsigned depth, bool hint)
{
    v9_rig rig(image);
    std::array<std::shared_ptr<native_io_counts>, 4> devices;
    std::atomic<unsigned> active{};
    std::atomic<unsigned> maximum{};
    for (unsigned i = 0; i < devices.size(); ++i)
    {
        devices[i] = std::make_shared<native_io_counts>();
        rig.devices[i] = std::make_shared<counted_zoned_device>(rig.devices[i], devices[i]);
    }
    array_options options;
    options.io = std::make_shared<io::engine>(io::backend::threads);
    options.stripe_cache_bytes = 512_KiB;
    options.readahead_streams = 0;
    auto array = rig.open(true, options);
    shora_fs fs(*array, "files", shora_fs::mode::mount);
    const auto file = fs.lookup(workload == pattern::packed ? "packed" : "cold");
    if (!file)
    {
        throw std::runtime_error("missing test file");
    }
    const auto ino = file->ino;
    cache_rig tier(4099);
    tier.cache->enable_random_fills();
    fs.configure_cache(1_MiB, true, t1 ? tier.cache : nullptr);
    if (workload == pattern::pinned)
    {
        for (unsigned i = 0; i < requests; ++i)
        {
            fs.cache_file(ino, shora_fs::selection::pin, address(workload, i), page);
        }
    }
    if (workload == pattern::replay)
    {
        for (unsigned i = 0; i < requests; ++i)
        {
            const auto off = address(workload, i);
            require(fs.read(ino, off, page) == data(off), errc::corrupt, "verification failed");
        }
    }
    for (auto& m : devices)
    {
        m->read = m->reads = 0;
        m->before_read = [&]
        {
            auto n = ++active;
            auto peak = maximum.load();
            while (peak < n && !maximum.compare_exchange_weak(peak, n))
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            --active;
        };
    }
    fs_maintenance owner(fs);
    cli::fair_requests gate;
    // A logical queue with one replacement per completion. There are never
    // more workers than depth. Completion and timestamp accesses share the
    // maintenance lock. The time spent waiting for a worker counts too.
    std::array<clock_t::time_point, requests> issued{};
    std::array<double, requests> response{};
    std::array<double, requests> hold_ms{};
    std::promise<void> begin;
    auto start = begin.get_future().share();
    std::atomic<unsigned> next{};
    unsigned complete = 0;
    unsigned hints = 0;
    const auto before = array->read_stats();
    const auto t0 = fs.tier_stats();
    auto work = [&]
    {
        start.get();
        for (;;)
        {
            const auto i = next++;
            if (i >= requests)
            {
                return;
            }
            const auto off = address(workload, i);
            auto acquire = [&] { return gate.acquire(owner, [] { return false; }); };
            auto guard = acquire();
            auto t = clock_t::now();
            if (hint)
            {
                auto warm = fs.prepare_read_hint(ino, off, page);
                if (warm)
                {
                    ++hints;
                    hold_ms[i] = std::chrono::duration<double, std::milli>(clock_t::now() - t).count();
                    guard.unlock();
                    warm();
                    guard = acquire();
                    t = clock_t::now();
                }
            }
            // A hint never supplies the reply. Read the current file under
            // the lock again, including cache and integrity checks.
            auto v = fs.read(ino, off, page);
            fs.touch_access(ino);
            require(v == data(off), errc::corrupt, "bytes changed");
            const auto stop = clock_t::now();
            hold_ms[i] += std::chrono::duration<double, std::milli>(stop - t).count();
            response[i] = std::chrono::duration<double, std::milli>(stop - issued[i]).count();
            if (complete + depth < requests)
            {
                issued[complete + depth] = stop;
            }
            ++complete;
        }
    };
    std::vector<std::future<void>> workers;
    workers.reserve(4);
    try
    {
        for (unsigned i = 0; i < std::min(4U, depth); ++i)
        {
            workers.push_back(std::async(std::launch::async, work));
        }
    }
    catch (...)
    {
        // A partially created worker pool must not wait forever on the start signal.
        begin.set_exception(std::current_exception());
        throw;
    }
    auto first = clock_t::now();
    std::fill_n(issued.begin(), depth, first);
    begin.set_value();
    for (auto& w : workers)
    {
        w.get();
    }
    auto seconds = std::chrono::duration<double>(clock_t::now() - first).count();
    require(complete == requests && !gate.pending(), errc::io, "undrained queue");
    std::sort(response.begin(), response.end());
    std::sort(hold_ms.begin(), hold_ms.end());
    auto s = array->read_stats();
    auto tier_stats = fs.tier_stats();
    std::size_t total = 0;
    for (auto& dev : devices)
    {
        total += dev->reads;
    }
    require(s.member_reads - before.member_reads == total, errc::io, "unaccounted I/O");
    if (workload == pattern::replay)
    {
        require(
            tier_stats.eligible_hits - t0.eligible_hits == requests && !total && !hints,
            errc::io,
            "tier candidate bypassed"
        );
    }
    if (workload == pattern::pinned)
    {
        require(fs.cache_stats().hits == requests && !total && !hints, errc::io, "pin ignored");
    }
    if (workload == pattern::cold)
    {
        require(total == requests, errc::io, "amplified cold reads");
    }
    constexpr unsigned percentile = (99 * requests + 99) / 100 - 1;
    std::cout << rep << ',' << t1 << ',' << name(workload) << ',' << depth << ',' << hint << ',' << requests / seconds
              << ',' << response[percentile] << ',' << response.back() << ',' << hold_ms[percentile] << ',' << maximum
              << ',' << total << ',' << hints << ',' << (s.prefetched - before.prefetched) << ','
              << (s.cache_hits - before.cache_hits) << ',' << (tier_stats.eligible - t0.eligible) << ','
              << (tier_stats.eligible_hits - t0.eligible_hits) << ',' << fs.cache_stats().hits;
    for (auto& dev : devices)
    {
        std::cout << ',' << dev->reads;
    }
    std::cout << '\n';
}

void run(unsigned rep)
{
    v9_rig rig({raid_layout::raid10, 4}, 16, 64_MiB, {4096, 2048, 2048, 0, 0});
    {
        auto a = rig.create(12, unit);
        a->create_volume("files", 10);
        shora_fs fs(*a, "files", shora_fs::mode::format, 1024, 3);
        auto cold = fs.create("cold").ino;
        byte_buffer buf(1_MiB);
        for (unsigned k = 0; k < 16; ++k)
        {
            for (unsigned j = 0; j < 256; ++j)
            {
                std::ranges::copy(data(k * 1_MiB + j * page), std::span(buf).subspan(j * page).begin());
            }
            fs.write(cold, k * 1_MiB, buf);
        }
        auto packed = fs.create("packed").ino;
        for (unsigned i = 0; i < requests; ++i)
        {
            auto off = address(pattern::packed, i);
            fs.write(packed, off, data(off));
        }
        fs.sync();
        a->close();
    }
    for (bool t1 : {false, true})
    {
        for (auto workload : {pattern::cold, pattern::packed, pattern::pinned, pattern::replay})
        {
            if (workload == pattern::replay && !t1)
            {
                continue;
            }
            for (unsigned depth : {1U, 32U})
            {
                for (int j = 0; j < 2; ++j)
                {
                    trial(rig, rep, t1, workload, depth, (rep + j) % 2 == 0);
                }
            }
        }
    }
}
} // namespace

int main(int argc, char** argv)
{
    std::cout << std::unitbuf << std::fixed << std::setprecision(4)
              << "rep,t1,workload,depth,hint,iops,p99_ms,max_ms,hold_p99_ms,peak,members,plans,prefetched,hits,tier_"
                 "eligible,tier_hits,ram_hits,r0,r1,r2,r3\n";
    try
    {
        if (argc != 2 || argv[1][0] < '1' || argv[1][0] > '6' || argv[1][1] != '\0')
        {
            std::cerr << "usage: shora_fs_parallel_reads REP (1..6)\n";
            return 2;
        }
        run(static_cast<unsigned>(argv[1][0] - '0'));
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
