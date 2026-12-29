// In-process shoraFS format 3 comparison on sparse simulated RAID10 members.
// Build against either version of the library with the matching headers.
#include <tau/shora/fs/shora_fs.hpp>
#include "../tests/support/v9.hpp"

#include <iomanip>
#include <string_view>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using timer = std::chrono::steady_clock;

// A dash indicates telemetry unavailable on the reference build.
template <class Counters, class Tree>
void diagnostics(const Counters& start, const Counters& end, const Tree& old_tree, const Tree& tree)
{
    if constexpr (requires {
                      end.placement_scans;
                      tree.slot_hits;
                  })
    {
        std::cout << "," << end.placement_scans - start.placement_scans << "," << end.tail_hits - start.tail_hits << ","
                  << tree.slot_loads - old_tree.slot_loads << "," << tree.slot_hits - old_tree.slot_hits;
    }
    else
    {
        std::cout << ",-,-,-,-";
    }
}

void run(bool occupied, bool tier)
{
    const unsigned logical = occupied ? 40 : hc620_logical;
    const unsigned mib = occupied ? 152 : 128;
    const auto geometry = occupied ? physical_geometry{4096, 512, 512, 0, 0} : hc620_geometry;
    v9_rig rig({raid_layout::raid10, 4}, logical + 4, occupied ? 512_MiB : hc620_cmr, geometry);
    byte_buffer oracle(mib * 1_MiB);
    for (std::size_t i = 0; i < oracle.size(); ++i)
    {
        oracle[i] = static_cast<std::uint8_t>((i * 23 + i / 4096) % 251);
    }
    std::mt19937 rng(987654); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
    array_options options;
    options.stripe_cache_bytes = 0;
    {
        auto array = rig.create(logical, 64_KiB, options);
        array->create_volume("vol", logical);
        shora_fs fs(*array, "vol", shora_fs::mode::format, 0, 3);
        fs.configure_cache(0);
        if (tier)
        {
            fs.enable_append_batching(true);
            fs.enable_staging(
                std::make_shared<memory_device>(
                    std::make_shared<media_image>("stage", 4_MiB),
                    std::make_shared<simulation_scheduler>()
                )
            );
        }
        const auto ino = fs.create("dense").ino;
        const auto phase = [&](const char* name, unsigned count, std::size_t bytes, auto action)
        {
            const auto before = fs.tree_stats();
            const auto initial = fs.work_counters();
            std::vector<double> latency;
            latency.reserve(count);
            const auto start = timer::now();
            for (unsigned i = 0; i < count; ++i)
            {
                const auto at = timer::now();
                action(i);
                latency.push_back(std::chrono::duration<double, std::micro>(timer::now() - at).count());
                if (i % 32 == 31)
                {
                    fs.sync();
                }
            }
            if (count % 32)
            {
                fs.sync();
            }
            const auto seconds = std::chrono::duration<double>(timer::now() - start).count();
            const auto after = fs.tree_stats();
            const auto gc = fs.stats();
            check(gc.live == oracle.size(), "changed allocation");
            check(!occupied || gc.live * 100 == gc.capacity * 95, "expected 95 percent logical occupancy");
            std::ranges::sort(latency);
            std::cout << logical << "," << tier << "," << name << "," << count << "," << seconds << ","
                      << static_cast<double>(bytes * count) / seconds / 1_MiB << "," << latency[(count - 1) / 2] << ","
                      << latency[(count * 99 + 99) / 100 - 1] << "," << latency.back() << ","
                      << static_cast<double>(gc.drain_ns + gc.barrier_ns - initial.drain_ns - initial.barrier_ns) / 1e6
                      << "," << after.nodes_read - before.nodes_read << "," << after.proofs_read - before.proofs_read
                      << "," << after.payload_read - before.payload_read << "," << gc.resets - initial.resets << ","
                      << gc.relocated - initial.relocated;
            diagnostics(initial, gc, before, after);
            std::cout << '\n';
        };
        phase(
            "seq",
            mib,
            1_MiB,
            [&](unsigned i) { fs.write(ino, i * 1_MiB, std::span(oracle).subspan(i * 1_MiB, 1_MiB)); }
        );
        auto offset = [&] { return (rng() % (oracle.size() / 4096)) * 4096; };
        const auto read = [&](std::size_t pos)
        { check(std::ranges::equal(fs.read(ino, pos, 4096), std::span(oracle).subspan(pos, 4096)), "read mismatch"); };
        phase("random-read", 1024, 4096, [&](unsigned) { read(offset()); });
        phase(
            "mixed",
            occupied ? 2304 : 512,
            4096,
            [&](unsigned i)
            {
                auto pos = offset();
                if (i % 2)
                {
                    read(pos);
                    return;
                }
                auto data = std::span(oracle).subspan(pos, 4096);
                std::ranges::fill(data, static_cast<std::uint8_t>(i));
                fs.write(ino, pos, data);
            }
        );
        check(!occupied || fs.collections(), "expected GC");
    }
    rig.restart();
    auto array = rig.open(false, options);
    shora_fs fs(*array, "vol", shora_fs::mode::check);
    for (unsigned i = 0; i < mib; ++i)
    {
        check(
            std::ranges::equal(fs.read(2, i * 1_MiB, 1_MiB), std::span(oracle).subspan(i * 1_MiB, 1_MiB)),
            "cacheless replay failure"
        );
    }
}

// Measure repeat traversals separately from the full-drive data fill.
// Place eight disjoint 4 KiB extents in each of 96 different 256 GiB
// address windows. Every skip in the physical address space is sparse.
void overlap(bool shuffled)
{
    constexpr unsigned windows = 96;
    constexpr unsigned runs = 8;
    v9_rig rig({raid_layout::raid10, 4});
    array_options options;
    options.stripe_cache_bytes = 0;
    std::uint64_t ino = 0;
    byte_buffer oracle((windows * runs * 2 - 1) * 4_KiB);
    {
        auto array = rig.create(hc620_logical, 64_KiB, options);
        array->create_volume("vol", hc620_logical);
        {
            shora_fs fs(*array, "vol", shora_fs::mode::format, 4096, 3);
            ino = fs.create("probe").ino;
            fs.sync();
        }
        const auto stripe = array->stripe_bytes();
        for (unsigned i = 0; i < windows; ++i)
        {
            // Supply the only appendable tail before taking the lease.
            const auto z = i * 512 + 3;
            const auto start = array->report_volume_zone("vol", z).start;
            array->write_volume("vol", start, byte_buffer(stripe, 0x63));
            array->flush();
            {
                shora_fs fs(*array, "vol", shora_fs::mode::mount);
                for (unsigned j = 0; j < runs; ++j)
                {
                    const auto k = shuffled && i == windows - 1 ? runs - 1 - j : j;
                    const auto n = i * runs + k;
                    auto payload = std::span(oracle).subspan(n * 8_KiB, 4_KiB);
                    std::ranges::fill(payload, static_cast<std::uint8_t>(n % 251 + 1));
                    fs.write(ino, n * 8_KiB, payload);
                }
                fs.sync();
            }
            check(array->report_volume_zone("vol", z).wp == start + stripe / 4096 + runs, "missed window");
            array->manage_volume("vol", z, zone_op::finish);
        }
        array->flush();
        array->checkpoint();
    }
    using mode = shora_fs::mode;
    for (auto access : {mode::mount, mode::check, mode::bounded_check})
    {
        rig.restart();
        auto array = rig.open(access == mode::mount, options);
        shora_fs fs(*array, "vol", access);
        const auto stats = fs.tree_stats();
        check(fs.read(ino, 0, oracle.size()) == oracle, "window data mismatch");
        const std::string_view name = access == mode::mount ? "mount" : access == mode::check ? "check" : "bounded";
        std::cout << windows << ',' << shuffled << ',' << name << ',' << windows * runs << ',' << stats.nodes_read
                  << ',' << stats.slot_loads << ',' << stats.slot_hits << ',' << stats.payload_read << ','
                  << stats.overlap_bitmap_bytes << ',' << oracle.size() << '\n';
    }
}
} // namespace

int main(int argc, char** argv)
{
    if (argc == 2 && std::string_view(argv[1]) == "--overlap")
    {
        std::cout
            << "windows,shuffled,access,extents,nodes,slot_loads,slot_hits,payload_bytes,bitmap_bytes,verified_bytes\n";
        overlap(false);
        overlap(true);
        return 0;
    }
    check(argc == 1, "usage: shora_fs_v9_perf [--overlap]");
    std::cout << std::setprecision(9)
              << "zones,tier,phase,calls,seconds,MiB_s,p50_us,p99_us,max_us,sync_ms,nodes,proofs,payload_bytes,resets,"
                 "moved_bytes,scans,tail_hits,slot_loads,slot_hits\n";
    for (auto tier : {false, true})
    {
        run(false, tier);
        run(true, tier);
    }
}
