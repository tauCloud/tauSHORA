// In-process shoraFS format 3 comparison on sparse simulated RAID10 members.
// Build against either version of the library with the matching headers.
#include <tau/shora/fs/shora_fs.hpp>
#include "../tests/support/v9.hpp"

#include <iomanip>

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
} // namespace

int main()
{
    std::cout << std::setprecision(9)
              << "zones,tier,phase,calls,seconds,MiB_s,p50_us,p99_us,max_us,sync_ms,nodes,proofs,payload_bytes,resets,"
                 "moved_bytes,scans,tail_hits,slot_loads,slot_hits\n";
    for (auto tier : {false, true})
    {
        run(false, tier);
        run(true, tier);
    }
}
