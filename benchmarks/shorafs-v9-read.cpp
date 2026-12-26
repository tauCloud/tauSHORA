#include <tau/shora/fs/maintenance.hpp>
#include <tau/shora/fs/read_ahead.hpp>
#include <tau/shora/fs/shora_fs.hpp>
#include "../tests/support/v9.hpp"

#include <atomic>
#include <barrier>
#include <charconv>
#include <chrono>
#include <climits>
#include <future>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>

using namespace tau::shora;
using namespace tau::shora::test;

namespace
{
using timer = std::chrono::steady_clock;
constexpr std::size_t unit = 1_MiB;
constexpr std::size_t length = 256_MiB;

void label(byte_buffer& data, std::size_t i)
{
    for (unsigned j = 0; j < 16; ++j)
    {
        data[j * 64_KiB] = static_cast<std::uint8_t>(i + 17ULL * j);
    }
}

void read_pass(
    const v9_rig& image,
    const std::string& layout,
    std::size_t request,
    unsigned skew,
    bool stripe,
    unsigned round
)
{
    v9_rig rig(image);
    std::array<std::shared_ptr<native_io_counts>, 4> per;
    for (unsigned i = 0; i < 4; ++i)
    {
        per[i] = std::make_shared<native_io_counts>();
        rig.devices[i] = std::make_shared<counted_zoned_device>(rig.devices[i], per[i]);
    }
    array_options opts;
    opts.index_cache_pages = 16384;
    opts.index_cache_id = "fs/data";
    if (!stripe)
    {
        opts.stripe_cache_bytes = 0;
    }
    auto a = rig.open(true, opts);
    shora_fs fs(*a, "data", shora_fs::mode::mount);
    fs.configure_cache(16_MiB, true);
    fs.enable_append_batching(true);
    fs_read_ahead window(0);
    const auto ino = require_value(fs.lookup("large"), errc::corrupt, "missing file").ino;
    for (auto& counter : per)
    {
        counter->reads = 0;
        counter->read = 0;
    }
    auto before = a->read_stats();
    auto tree = fs.tree_stats();
    std::mt19937 rng(47011); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
    std::vector<std::uint64_t> order(length / request);
    std::iota(order.begin(), order.end(), 0);
    for (std::size_t first = 0; skew && first < order.size(); first += skew)
    {
        std::shuffle(order.begin() + first, order.begin() + first + skew, rng);
    }
    byte_buffer expected(unit);
    std::vector<double> us;
    std::vector<double> wait;
    std::vector<double> qd;
    std::size_t completed = 0;
    std::vector<timer::time_point> issued(order.size());
    auto request_one = [&](std::size_t i, timer::time_point entered)
    {
        auto offset = i * request;
        auto started = timer::now();
        label(expected, offset / unit);
        window.read(
            ino,
            1,
            offset,
            request,
            [&](std::size_t n) { return fs.read(ino, offset, n); },
            [&](std::span<const std::uint8_t> bytes)
            {
                fs.touch_access(ino);
                const auto finished = timer::now();
                us.push_back(std::chrono::duration<double, std::micro>(finished - started).count());
                wait.push_back(std::chrono::duration<double, std::micro>(started - entered).count());
                if (!skew)
                {
                    qd.push_back(std::chrono::duration<double, std::micro>(finished - issued[i]).count());
                    if (completed + 16 < issued.size())
                    {
                        issued[completed + 16] = finished;
                    }
                    ++completed;
                }
                require(
                    std::ranges::equal(bytes, std::span(expected).subspan(offset % unit, request)),
                    errc::corrupt,
                    "data mismatch"
                );
            }
        );
    };
    if (!skew)
    {
        // Model the dispatch queue in front of the mount's actual guard. Four
        // workers can never empty the 16-deep FIFO: one completion issues the
        // next request, and every worker can claim just one entry at a time.
        fs_maintenance owner(fs);
        std::atomic<std::size_t> next = 0;
        std::barrier start(5);
        std::vector<std::future<void>> group;
        group.reserve(4);
        for (unsigned n = 0; n < 4; ++n)
        {
            group.push_back(
                std::async(
                    std::launch::async,
                    [&]
                    {
                        start.arrive_and_wait();
                        for (;;)
                        {
                            const auto i = next.fetch_add(1);
                            if (i >= order.size())
                            {
                                break;
                            }
                            auto t = timer::now();
                            auto hold = owner.acquire();
                            request_one(i, t);
                        }
                    }
                )
            );
        }
        std::fill_n(issued.begin(), 16, timer::now());
        start.arrive_and_wait();
        for (auto& done : group)
        {
            done.get();
        }
    }
    else
    {
        for (auto i : order)
        {
            request_one(i, timer::now());
        }
    }
    std::sort(wait.begin(), wait.end());
    std::sort(qd.begin(), qd.end());
    auto now = a->read_stats();
    auto total = std::accumulate(us.begin(), us.end(), 0.);
    std::sort(us.begin(), us.end());
    auto measure = fs.cache_stats();
    std::cout << layout << ',' << round << ',' << request / 1_KiB << ',' << skew << ',' << stripe << ','
              << static_cast<double>(length) / 1_MiB * 1e6 / total << ',' << us[us.size() / 2] << ','
              << us[us.size() * 99 / 100] << ',' << (fs.tree_stats().payload_read - tree.payload_read) / 1_KiB << ','
              << now.member_reads - before.member_reads << ',' << now.cache_hits - before.cache_hits << ','
              << now.prefetched - before.prefetched << ',' << measure.promotions << ',' << wait[wait.size() * 99 / 100]
              << ',' << (qd.empty() ? 0. : qd[qd.size() * 99 / 100]);
    for (auto& c : per)
    {
        std::cout << ',' << c->read / 1_KiB << ',' << c->reads;
    }
    std::cout << '\n';
}

void run(raid_layout layout, unsigned rounds)
{
    raid_config cfg{layout, 4};
    v9_rig rig(cfg);
    {
        auto a = rig.create(130);
        a->create_volume("data", 130);
        shora_fs fs(*a, "data", shora_fs::mode::format, 393216, 3);
        fs.enable_append_batching(true);
        auto ino = fs.create("large").ino;
        byte_buffer data(unit);
        for (std::size_t i = 0; i < length / unit; ++i)
        {
            label(data, i);
            fs.write(ino, i * unit, data);
        }
        fs.sync();
        a->close();
    }
    for (unsigned round = 1; round <= rounds; ++round)
    {
        read_pass(rig, cfg.name(), unit, 1, true, round);
        read_pass(rig, cfg.name(), unit, 0, true, round);
        read_pass(rig, cfg.name(), unit, 4, true, round);
        read_pass(rig, cfg.name(), unit, 16, true, round);
        read_pass(rig, cfg.name(), 128_KiB, 1, true, round);
        read_pass(rig, cfg.name(), unit, 1, false, round);
    }
}
} // namespace

int main(int argc, char** argv)
try
{
    require(argc <= 2, errc::invalid, "usage: shora_fs_v9_read [ROUNDS]");
    unsigned rounds = 1;
    if (argc == 2)
    {
        const std::string_view value = argv[1];
        const auto parsed = std::from_chars(value.begin(), value.end(), rounds);
        require(
            parsed.ec == std::errc{} && parsed.ptr == value.end() && rounds && rounds < UINT_MAX,
            errc::invalid,
            "expected a positive number of rounds below UINT_MAX"
        );
    }
    std::cout << std::unitbuf << std::fixed << std::setprecision(3);
    std::cout << "layout,round,KiB,shuffle,stripes,MiBps,p50_us,p99_us,fs_KiB,member_reads,hits,prefetch,promoted,"
                 "guard_p99_us,qd_p99_us,d0_KiB,r0,d1_KiB,r1,d2_KiB,r2,d3_KiB,r3\n";
    for (auto l : {raid_layout::raid10, raid_layout::stripe, raid_layout::raid5, raid_layout::raid6})
    {
        run(l, rounds);
    }
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
