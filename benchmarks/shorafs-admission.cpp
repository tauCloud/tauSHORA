// In-process admission and real shoraFS reads over sparse v9 member images.
// The synthetic sleeps and read trials run separately. No kernel FUSE.
#include <tau/shora/fs/maintenance.hpp>
#include "../apps/shorafs/fair_requests.hpp"
#include "../tests/support/v9.hpp"

// An optional, separately supplied control header keeps historical
// implementations out of the frontend and the ordinary benchmark.
#ifdef TAU_SHORA_COMPARE_QUEUES
#include "admission_control.hpp"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <iomanip>
#include <iostream>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using timer = std::chrono::steady_clock;
constexpr std::size_t depth = 16;
constexpr std::size_t unit = 1_MiB;
constexpr std::size_t file_mib = 256;
constexpr std::size_t workers = 4;

enum class policy
{
    direct,
    fifo,
    grace
};
constexpr std::array<const char*, 3> labels = {"default", "fifo", "grace"};
constexpr auto d = policy::direct;
constexpr auto f = policy::fifo;
constexpr auto b = policy::grace;
using sequence = std::array<policy, 3>;
constexpr std::array<sequence, 6> orders = {{{d, f, b}, {f, b, d}, {b, d, f}, {b, f, d}, {f, d, b}, {d, b, f}}};

// Rebuild the owner from the same fixture for each call. In a paired
// build each policy permutation runs twice in each version order.
template <class Run>
void schedule(Run run)
{
#ifdef TAU_SHORA_COMPARE_QUEUES
    constexpr unsigned cycles = 4;
#else
    constexpr unsigned cycles = 1;
#endif
    for (unsigned round = 0; round < cycles * orders.size(); ++round)
    {
        for (auto mode : orders[round % orders.size()])
        {
            const auto grace = mode == policy::grace ? cli::fair_requests::poll : std::chrono::milliseconds{};
            auto candidate = [&]
            {
                cli::fair_requests queue(grace);
                run(round + 1, mode, queue);
            };
#ifdef TAU_SHORA_COMPARE_QUEUES
            const bool first = (round + round / orders.size()) % 2 == 0;
            for (bool control : {first, !first})
            {
                if (control)
                {
                    std::cout << "list,";
                    cli::control_requests queue(grace);
                    run(round + 1, mode, queue);
                }
                else
                {
                    std::cout << "stack,";
                    candidate();
                }
            }
#else
            candidate();
#endif
        }
    }
}

constexpr double micros(auto a, auto before)
{
    return std::chrono::duration<double, std::micro>(a - before).count();
}

struct plain
{
    std::mutex m;

    std::unique_lock<std::mutex> acquire()
    {
        return std::unique_lock(m);
    }
};

template <class Queue, class Owner, class Execute>
void trial(
    std::string_view workload,
    std::string_view layout,
    unsigned round,
    policy mode,
    Queue& gate,
    Owner& owner,
    std::size_t count,
    Execute execute
)
{
    std::vector<timer::time_point> issued(count);
    std::vector<double> waited(count);
    std::vector<double> service(count);
    std::vector<double> qd(count);
    std::vector<double> latency(count);
    std::atomic<std::size_t> next{};
    std::size_t complete = 0;
    std::size_t displacement = 0;
    std::uint64_t bytes = 0;
    std::array<std::future<void>, workers> jobs;
    std::promise<void> start;
    auto ready = start.get_future().share();
    for (auto& job : jobs)
    {
        job = std::async(
            std::launch::async,
            [&, ready]
            {
                ready.get();
                for (;;)
                {
                    const auto i = next.fetch_add(1);
                    if (i >= count)
                    {
                        return;
                    }
                    const auto before = timer::now();
                    auto hold = mode == policy::direct ? owner.acquire() : gate.acquire(owner, [] { return false; });
                    const auto entered = timer::now();
                    bytes += execute(i);
                    const auto done = timer::now();
                    waited[i] = micros(entered, before);
                    service[i] = micros(done, entered);
                    latency[i] = micros(done, before);
                    // Each completion issues another request. Queue depth
                    // exceeds worker count, so issued[i] is initialized by
                    // the time any worker can read it under this guard.
                    qd[i] = micros(done, issued[i]);
                    if (complete + depth < count)
                    {
                        issued[complete + depth] = done;
                    }
                    if (complete > i)
                    {
                        displacement = std::max(displacement, complete - i);
                    }
                    ++complete;
                }
            }
        );
    }
    const auto first = timer::now();
    std::fill_n(issued.begin(), depth, first);
    start.set_value();
    for (auto& job : jobs)
    {
        job.get();
    }
    const auto seconds = std::chrono::duration<double>(timer::now() - first).count();
    require(complete == count && !gate.pending(), errc::io, "unfinished requests");
    std::cout << workload << ',' << layout << ',' << round << ',' << labels[static_cast<unsigned>(mode)] << ',' << count
              << ',' << static_cast<double>(count) / seconds << ',' << static_cast<double>(bytes) / unit / seconds
              << ',' << gate.peak() << ',' << gate.passes() << ',' << displacement;
    for (auto* series : {&waited, &service, &latency, &qd})
    {
        std::sort(series->begin(), series->end());
        for (auto p : {50u, 99u, 100u})
        {
            std::cout << ',' << (*series)[(count * p - 1) / 100];
        }
    }
    std::cout << '\n';
}

void synthetic(std::string_view name, std::size_t count, std::array<unsigned, 4> delays)
{
    schedule(
        [&](unsigned round, policy mode, auto& gate)
        {
            plain owner;
            trial(
                name,
                "none",
                round,
                mode,
                gate,
                owner,
                count,
                [&](std::size_t i)
                {
                    const auto ms = delays[i % delays.size()];
                    if (ms)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                    }
                    return 0u;
                }
            );
        }
    );
}

void label(byte_buffer& data, std::size_t i)
{
    for (std::size_t j = 0; j < 16; ++j)
    {
        data[j * 64_KiB] = static_cast<std::uint8_t>(i + 17 * j);
    }
}

void filesystem(raid_layout layout)
{
    v9_rig source({layout, 4});
    {
        auto a = source.create(130);
        a->create_volume("data", 130);
        shora_fs fs(*a, "data", shora_fs::mode::format, 393216, 3);
        fs.enable_append_batching(true);
        const auto ino = fs.create("large").ino;
        byte_buffer data(unit);
        for (std::size_t i = 0; i < file_mib; ++i)
        {
            label(data, i);
            fs.write(ino, i * unit, data);
        }
        fs.sync();
        a->close();
    }
    for (bool mixed : {false, true})
    {
        schedule(
            [&](unsigned round, policy mode, auto& gate)
            {
                v9_rig rig(source);
                array_options options;
                options.index_cache_id = "fs/data";
                options.index_cache_pages = 16384;
                auto a = rig.open(true, options);
                shora_fs fs(*a, "data", shora_fs::mode::mount);
                const auto ino = require_value(fs.lookup("large"), errc::corrupt, "missing file").ino;
                fs.configure_cache(16_MiB, true);
                fs.enable_append_batching(true);
                fs_maintenance owner(fs);
                byte_buffer expected(unit);
                byte_buffer page(4_KiB);
                trial(
                    mixed ? "mixed-read" : "seq-read",
                    rig.metadata.config.name(),
                    round,
                    mode,
                    gate,
                    owner,
                    mixed ? 512 : file_mib,
                    [&](std::size_t i)
                    {
                        const bool small = mixed && i % 4;
                        const auto pos =
                            small ? ((i * 0x9e3779b9u) % (file_mib * 16)) * 64_KiB : (mixed ? i / 4 : i) * unit;
                        const auto size = small ? 4_KiB : unit;
                        auto data = fs.read(ino, pos, size);
                        fs.touch_access(ino);
                        if (small)
                        {
                            page[0] = static_cast<std::uint8_t>(pos / unit + 17 * (pos % unit / 64_KiB));
                            require(data == page, errc::corrupt, "bad page");
                        }
                        else
                        {
                            label(expected, pos / unit);
                            require(data == expected, errc::corrupt, "bad block");
                        }
                        return size;
                    }
                );
            }
        );
    }
}
} // namespace

int main()
try
{
#ifdef TAU_SHORA_COMPARE_QUEUES
    std::cout << "queue,";
#endif
    std::cout << std::unitbuf << std::fixed << std::setprecision(3)
              << "profile,layout,round,mode,count,iops,MiBps,peak,passes,displaced";
    for (const auto* p : {"wait", "hold", "callback", "qd"})
    {
        for (const auto* q : {"p50", "p99", "max"})
        {
            std::cout << ',' << p << '_' << q << "_us";
        }
    }
    std::cout << '\n';
    synthetic("noop", 65536, {});
    synthetic("2ms", 160, {2, 2, 2, 2});
    synthetic("8ms", 160, {8, 8, 8, 8});
    synthetic("mixed-hold", 160, {0, 2, 0, 8});
    for (auto layout : {raid_layout::raid10, raid_layout::stripe, raid_layout::raid5, raid_layout::raid6})
    {
        filesystem(layout);
    }
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
