// Replays the mount guard and filesystem in process. No kernel FUSE,
// transport, interrupts or device latencies are simulated.
#include <tau/shora/fs/maintenance.hpp>
#include "../apps/shorafs/fair_requests.hpp"
#include "../tests/support/v9.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <iomanip>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using timer = std::chrono::steady_clock;
constexpr std::size_t requests = 256, depth = 16, unit = 1_MiB;

void label(byte_buffer& data, std::size_t i)
{
    for (std::size_t j = 0; j < 16; ++j)
    {
        data[j * 64_KiB] = static_cast<std::uint8_t>(i + 17 * j);
    }
}

void trial(const v9_rig& source, unsigned round, bool fair)
{
    v9_rig rig(source);
    std::array<std::shared_ptr<native_io_counts>, 4> members;
    for (unsigned i = 0; i < members.size(); ++i)
    {
        members[i] = std::make_shared<native_io_counts>();
        rig.devices[i] = std::make_shared<counted_zoned_device>(rig.devices[i], members[i]);
    }
    array_options options;
    options.index_cache_id = "fs/data";
    options.index_cache_pages = 16384;
    auto a = rig.open(true, options);
    shora_fs fs(*a, "data", shora_fs::mode::mount);
    const auto ino = require_value(fs.lookup("large"), errc::corrupt, "missing file").ino;
    fs.configure_cache(16_MiB, true);
    fs.enable_append_batching(true);
    for (auto& c : members)
    {
        c->read = 0;
        c->reads = 0;
    }
    fs_maintenance owner(fs);
    cli::fair_requests gate;
    std::array<timer::time_point, requests> issued{};
    std::array<double, requests> guard{};
    std::array<double, requests> response{};
    std::atomic<std::size_t> next{};
    std::size_t completed = 0;
    byte_buffer expected(unit);
    std::array<std::future<void>, 4> workers;
    std::promise<void> start;
    auto ready = start.get_future().share();
    for (auto& worker : workers)
    {
        worker = std::async(
            std::launch::async,
            [&, ready]
            {
                ready.get();
                for (;;)
                {
                    // Only four workers take requests. The 16-deep FIFO always
                    // has another outstanding item until all 256 have issued.
                    const auto i = next.fetch_add(1);
                    if (i >= requests)
                    {
                        return;
                    }
                    const auto before = timer::now();
                    auto hold = fair ? gate.acquire(owner, [] { return false; }) : owner.acquire();
                    guard[i] = std::chrono::duration<double, std::micro>(timer::now() - before).count();
                    auto data = fs.read(ino, i * unit, unit);
                    fs.touch_access(ino);
                    const auto done = timer::now();
                    response[i] = std::chrono::duration<double, std::micro>(done - issued[i]).count();
                    if (completed + depth < requests)
                    {
                        issued[completed + depth] = done;
                    }
                    ++completed;
                    label(expected, i);
                    require(data == expected, errc::corrupt, "read mismatch");
                }
            }
        );
    }
    const auto first = timer::now();
    std::fill_n(issued.begin(), depth, first);
    start.set_value();
    for (auto& worker : workers)
    {
        worker.get();
    }
    const auto seconds = std::chrono::duration<double>(timer::now() - first).count();
    require(completed == requests && !gate.pending(), errc::io, "unfinished requests");
    std::sort(guard.begin(), guard.end());
    std::sort(response.begin(), response.end());
    constexpr auto p99 = requests * 99 / 100;
    std::cout << source.metadata.config.name() << ',' << round << ',' << fair << ',' << gate.peak() << ','
              << static_cast<double>(requests) / seconds << ',' << guard[p99] << ',' << response[p99];
    for (const auto& c : members)
    {
        std::cout << ',' << c->read / 1_KiB << ',' << c->reads;
    }
    std::cout << '\n';
}

void run(raid_layout layout)
{
    v9_rig rig({layout, 4});
    {
        auto a = rig.create(130);
        a->create_volume("data", 130);
        shora_fs fs(*a, "data", shora_fs::mode::format, 393216, 3);
        fs.enable_append_batching(true);
        const auto ino = fs.create("large").ino;
        byte_buffer data(unit);
        for (std::size_t i = 0; i < requests; ++i)
        {
            label(data, i);
            fs.write(ino, i * unit, data);
        }
        fs.sync();
        a->close();
    }
    for (unsigned round = 1; round <= 6; ++round)
    {
        trial(rig, round, round % 2 == 0);
        trial(rig, round, round % 2 != 0);
    }
}
} // namespace

int main()
try
{
    std::cout << std::unitbuf << std::fixed << std::setprecision(3)
              << "layout,round,fair,peak,MiBps,guard_p99_us,qd_p99_us,d0_KiB,r0,d1_KiB,r1,d2_KiB,r2,d3_KiB,r3\n";
    for (auto layout : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        run(layout);
    }
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
