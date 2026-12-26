// Time repeated reads of the same fragmented Format 3 tree with a warm radix cache.
#include <tau/shora/fs/shora_fs.hpp>
#include "v9-scratch.hpp"

#include <chrono>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <random>
#include <string_view>

int main(int argc, char** argv)
{
    using namespace tau::shora;
    using namespace tau::shora::test;
    using timer = std::chrono::steady_clock;
    const bool large = argc == 2 && std::string_view(argv[1]) == "--large";
    if (argc != 1 && !large)
    {
        std::cerr << "usage: shora_fs_tree_walk [--large]\n";
        return 2;
    }
    const auto batch = large ? 4096U : 1024U;
    v9_rig rig({raid_layout::raid10, 4}, 44, hc620_cmr, hc620_geometry);
    array_options options;
    auto a = rig.create(40, 64_KiB, options);
    a->create_volume("v", 40);
    shora_fs fs(*a, "v", shora_fs::mode::format, large ? 131072 : 32768, 3);
    fs.configure_split_cache(64_MiB);
    fs.configure_cache(0, false);
    fs.enable_append_batching(true);
    a->set_index_cache_pages("fs/v", 65536);
    a->set_index_cache_pages("native/checksums", 8192);
    fs.enable_staging(std::make_shared<v9_scratch>("file", large ? 512_MiB : 64_MiB), large);
    const auto ino = fs.create("large").ino;
    const auto size = large ? 19_GiB : 2_GiB;
    const byte_buffer zeros(1_MiB);
    const byte_buffer update(4_KiB, 2);
    for (std::uint64_t off = 0; off < size; off += zeros.size())
    {
        fs.write(ino, off, zeros);
    }
    fs.sync();
    std::mt19937 rng(47011); // NOLINT(bugprone-random-generator-seed) Fixed trace.
    for (unsigned i = 1; i <= 32 * batch; ++i)
    {
        fs.write(ino, (rng() % (size / 4_KiB)) * 4_KiB, update);
        if (i % batch == 0)
        {
            fs.sync();
        }
    }
    a->checkpoint();
    const auto count = fs.extent_count(ino);
    check(count > (large ? 250000U : 32000U), "small map");
    std::cout << "round,extents,slot_loads,slot_hits,radix_hits,radix_reads,wall_ms,cpu_ms\n";
    for (unsigned i = 0; i < (large ? 8U : 18U); ++i)
    {
        const auto before = a->index_stats("fs/v");
        const auto old = fs.tree_stats();
        auto start = timer::now();
        const auto cpu = std::clock();
        auto nodes = fs.extent_count(ino);
        const auto end = std::clock();
        check(cpu != -1 && end != -1 && end >= cpu, "process CPU time unavailable");
        const double cpu_ms = 1000.0 * static_cast<double>(end - cpu) / CLOCKS_PER_SEC;
        double wall_ms = std::chrono::duration<double, std::milli>(timer::now() - start).count();
        const auto now = fs.tree_stats();
        const auto after = a->index_stats("fs/v");
        check(
            count == nodes && now.nodes_read - old.nodes_read == count && after.reads == before.reads,
            "stale or cold map"
        );
        std::cout << i << ',' << nodes << ',' << now.slot_loads - old.slot_loads << ',' << now.slot_hits - old.slot_hits
                  << ',' << after.hits - before.hits << ',' << after.reads - before.reads << ',' << wall_ms << ','
                  << cpu_ms << '\n';
    }
}
