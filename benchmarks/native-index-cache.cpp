#include "../tests/support/v9.hpp"

#include <chrono>
#include <iomanip>
#include <iostream>
#include <random>

#include <malloc.h>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using bench_clock = std::chrono::steady_clock;
constexpr unsigned leaves = 65536;

std::uint64_t heap_bytes()
{
    const auto info = mallinfo2();
    return info.uordblks + info.hblkhd;
}

void fill(v9_rig& rig)
{
    auto array = rig.create(4, 4_KiB);
    array->create_volume("v", 4);
    const auto lease = array->acquire_volume("v");
    array->create_index("v", "fs/data", leaves * 64ULL, 98304, lease);
    for (unsigned start = 0; start < leaves; start += 1024)
    {
        std::vector<paged_index::index_change> changes;
        for (unsigned i = start; i < start + 1024; ++i)
        {
            changes.push_back({i * 64ULL, paged_index::index_payload{}});
        }
        array->index_apply("v", "fs/data", changes, {}, lease);
        array->checkpoint();
    }
    array->close();
}

void run()
{
    v9_rig rig({raid_layout::mirror, 2}, 6, 1_GiB, {4096, 32, 28, 0, 0});
    fill(rig);
    std::cout << std::unitbuf << std::fixed << std::setprecision(3)
              << "pages,used,cached,heap_delta_MiB,hot_leaves,lookups,reads,ns_per_lookup\n";
    for (const auto limit : {64U, 4096U, 8192U, 16384U, 65536U})
    {
        rig.restart();
        array_options options;
        options.index_cache_id = "fs/data";
        options.index_cache_pages = limit;
        const auto before = heap_bytes();
        auto a = rig.open(false, options);
        const auto bytes = heap_bytes() - before;
        const auto info = a->index_stats("fs/data");
        require(info.cached_pages == limit, errc::corrupt, "incomplete LRU fill");
        for (const auto active : {16U, limit / 2})
        {
            const auto probe = [&](unsigned i)
            { require(a->index_get("fs/data", i * 64ULL).has_value(), errc::corrupt, "missing leaf"); };
            for (unsigned i = 0; i < active; ++i)
            {
                probe(i);
            }
            constexpr unsigned samples = 262144;
            std::mt19937 rng(17); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
            const auto reads = a->index_stats("fs/data").reads;
            const auto t = bench_clock::now();
            for (unsigned i = 0; i < samples; ++i)
            {
                probe(rng() % active);
            }
            const auto ns = std::chrono::duration<double, std::nano>(bench_clock::now() - t).count();
            const auto more = a->index_stats("fs/data").reads - reads;
            require(!more, errc::corrupt, "unexpected warm metadata reads");
            std::cout << limit << ',' << info.used_pages << ',' << info.cached_pages << ','
                      << static_cast<double>(bytes) / 1_MiB << ',' << active << ',' << samples << ',' << more << ','
                      << ns / samples << '\n';
        }
    }
}
} // namespace

int main()
{
    try
    {
        run();
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
