// A single caller drives one aligned 1 MiB Format 3 append per request.
// The sparse member devices are synchronous and share a scheduler.
#include <tau/shora/fs/shora_fs.hpp>
#include "../tests/support/v9.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <iostream>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
constexpr unsigned count = 96;

std::uint64_t thread_ns()
{
    timespec ts{};
    require(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0, errc::io, "thread CPU clock");
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000 + static_cast<std::uint64_t>(ts.tv_nsec);
}

void mark(byte_buffer& data, unsigned i)
{
    data.front() = static_cast<std::uint8_t>(i);
    data.back() = static_cast<std::uint8_t>(i ^ 171);
}

void trial(raid_layout layout, bool split)
{
    v9_rig rig({layout, 4}, 44);
    std::size_t writes = 0;
    auto io = std::make_shared<native_io_counts>();
    io->before_write = [&] { ++writes; };
    for (auto& member : rig.devices)
    {
        member = std::make_shared<counted_zoned_device>(member, io);
    }
    array_options options;
    options.index_cache_pages = 16384;
    options.index_cache_id = "fs/data";
    auto a = rig.create(40, 64_KiB, options);
    a->create_volume("data", 40);
    shora_fs fs(*a, "data", shora_fs::mode::format, 131072, 3);
    fs.configure_cache(16_MiB, true);
    if (split)
    {
        fs.configure_split_cache(64_MiB);
    }
    fs.enable_append_batching(true);
    const auto ino = fs.create("large").ino;
    fs.sync();
    byte_buffer data(1_MiB);
    for (std::size_t i = 0; i < data.size(); ++i)
    {
        data[i] = static_cast<std::uint8_t>(i ^ (i / 64_KiB));
    }
    std::array<std::uint64_t, count> latency{};
    writes = 0;
    io->written = 0;
    const auto wall = std::chrono::steady_clock::now();
    const auto start = thread_ns();
    for (unsigned i = 0; i < count; ++i)
    {
        mark(data, i);
        const auto t = thread_ns();
        fs.write(ino, i * 1_MiB, data);
        latency[i] = thread_ns() - t;
    }
    const auto end = thread_ns();
    fs.sync();
    const auto durable = thread_ns();
    const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - wall).count();
    check(
        !fs.work_counters().append_calls && writes == count * rig.devices.size(),
        "expected four member writes per direct append"
    );
    auto cut = rig.fork(power_cut_policy::drop_all);
    auto reader = cut.open(false);
    shora_fs cold(*reader, "data", shora_fs::mode::check);
    for (unsigned i = 0; i < count; ++i)
    {
        mark(data, i);
        check(cold.read(ino, i * 1_MiB, 1_MiB) == data, "bad cold payload");
    }
    std::ranges::sort(latency);
    const auto us = [](std::uint64_t t) { return static_cast<double>(t) * 0.001; };
    std::cout << rig.metadata.config.name() << ',' << split << ',' << count << ',' << writes << ',' << io->written
              << ',' << us(end - start) / count << ',' << us(latency[count / 2]) << ','
              << us(latency[(count * 99 - 1) / 100]) << ',' << us(durable - end) << ',' << count / elapsed << '\n';
}
} // namespace

int main()
try
{
    std::cout << std::fixed << std::setprecision(2) << std::unitbuf
              << "layout,split,MiB,writes,member_bytes,cpu_us_per_MiB,cpu_p50_us,cpu_p99_us,sync_cpu_us,wall_MiBps\n";
    for (bool split : {false, true})
    {
        for (auto layout : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
        {
            trial(layout, split);
        }
    }
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
