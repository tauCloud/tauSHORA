// Single-owner 4 KiB random writes with one maintenance opportunity
// every 64 requests. The same seed and sync schedule run under both policies.
#include "v9-writeback.hpp"

#include <chrono>
#include <iomanip>
#include <iostream>
#include <random>
#include <string_view>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using namespace tau::shora::test::writeback;
using timer = std::chrono::steady_clock;
constexpr unsigned arena = 131072;
constexpr unsigned batch = 8192;

void run(unsigned mib, bool cache_edits, unsigned rep)
{
    v9_rig rig({raid_layout::raid10, 4}, 160);
    array_options options;
    options.stripe_stage = std::make_shared<v9_scratch>("raid", 512_MiB);
    options.index_cache_pages = 65536;
    options.index_cache_id = index_id;
    auto a = rig.create(156, 64_KiB, options);
    a->create_volume(volume, 156);
    shora_fs fs(*a, volume, shora_fs::mode::format, arena, 3);
    fs.configure_split_cache(64_MiB);
    fs.configure_cache(0, false);
    fs.enable_append_batching(true);
    a->set_index_cache_pages(index_id, 65536);
    fs.enable_staging(std::make_shared<v9_scratch>("file", 512_MiB), cache_edits);
    const auto ino = fs.create("large").ino;
    const byte_buffer zero(1_MiB);
    for (unsigned i = 0; i < mib; ++i)
    {
        fs.write(ino, i * 1_MiB, zero);
    }
    fs.sync();
    a->checkpoint();
    std::mt19937 rng(47011); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
    std::vector<std::uint64_t> trace;
    byte_buffer update(page);
    for (unsigned phase = 0; phase < 4; ++phase)
    {
        const sample before(fs, *a, rig);
        const auto start = timer::now();
        for (unsigned i = 0; i < batch; ++i)
        {
            const auto pos = rng() % (mib * 1_MiB / page);
            trace.push_back(pos);
            stamp(update, static_cast<std::uint32_t>(trace.size()));
            fs.write(ino, pos * page, update);
            if ((phase % 2) && i % 64 == 63)
            {
                fs.writeback_step();
            }
        }
        const auto issued = timer::now();
        const auto pending = fs.staging_stats().dirty;
        fs.sync();
        const auto end = timer::now();
        const auto elapsed = std::chrono::duration<double>(end - start).count();
        const auto sync = std::chrono::duration<double, std::milli>(end - issued).count();
        const sample after(fs, *a, rig);
        const auto& stage = after.stage;
        const auto& old = before.stage;
        check(
            !stage.dirty && !stage.failures && stage.staged == stage.replaced + stage.drained,
            "uncommitted staging overlay"
        );
        check(!after.raid.stripe_stage_errors && !after.raid.stripe_stage_corrupt, "failed RAID staging");
        check(cache_edits == stage.cache_edits, "unexpected edit cache policy");
        std::cout << mib << ',' << rep << ',' << cache_edits << ',' << phase << ',' << (phase % 2 ? "step64" : "burst")
                  << ',' << batch << ',' << batch / elapsed << ',' << sync << ',' << pending << ',' << stage.peak << ','
                  << stage.threshold << ',' << stage.cost_ns_per_mib << ',' << stage.proactive - old.proactive << ','
                  << stage.paced - old.paced << ',' << stage.packed_runs - old.packed_runs << ','
                  << stage.packed_ranges - old.packed_ranges << ',' << stage.slot_reads - old.slot_reads << ','
                  << after.tree.slot_loads - before.tree.slot_loads << ','
                  << after.tree.edit_hits - before.tree.edit_hits << ','
                  << after.tree.unchanged_nodes - before.tree.unchanged_nodes << ','
                  << after.meta_writes - before.meta_writes << ',' << after.writes - before.writes << ','
                  << after.raid.full_checkpoints - before.raid.full_checkpoints << ','
                  << after.work.drain_ns - before.work.drain_ns << ',' << after.work.barrier_ns - before.work.barrier_ns
                  << '\n';
    }
    // Drop both stages and all unflushed device caches before checking every byte.
    verify(rig.fork(power_cut_policy::drop_all), mib * 1_MiB, trace, arena);
}
} // namespace

int main(int argc, char** argv)
try
{
    const bool full = argc == 2 && std::string_view(argv[1]) == "--full";
    if (argc != 1 && !full)
    {
        std::cerr << "usage: shora_fs_t1_service [--full]\n";
        return 2;
    }
    std::cout
        << std::unitbuf << std::fixed << std::setprecision(3)
        << "mib,rep,cache_edits,phase,mode,requests,iops_incl_sync,sync_ms,pending_bytes,peak_bytes,threshold_bytes,"
           "cost_ns_per_mib,proactive,paced,packed_runs,ranges,slot_reads,slot_loads,edit_hits,unchanged_nodes,"
           "meta_write_bytes,hdd_write_bytes,checkpoints,drain_ns,barrier_ns\n";
    for (unsigned rep = 1; rep <= (full ? 1U : 2U); ++rep)
    {
        for (auto second : {false, true})
        {
            run(full ? 32768 : 4096, second != (rep % 2 == 0), rep);
        }
    }
    std::cerr << "PASS cacheless full-file verification after all trials\n";
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
