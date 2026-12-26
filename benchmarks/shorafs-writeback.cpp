// Reproduce the packed writeback boundary with zero-eliding v9 members.
// --smoke reduces the geometry. --small-index also tests ENOSPC and retry.
#include <tau/shora/fs/shora_fs.hpp>
#include "v9-scratch.hpp"

#include <chrono>
#include <iomanip>
#include <iostream>
#include <random>
#include <string_view>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using timer = std::chrono::steady_clock;
constexpr auto page = 4_KiB;
constexpr unsigned batches = 32, hot_zone = 64;
constexpr auto volume = "v";
constexpr auto index_id = "fs/v";

struct sample
{
    shora_fs::staging_statistics stage;
    shora_fs::tree_statistics tree;
    shora_fs::statistics work;
    stripe_concurrency_stats raid;
    std::uint64_t reads = 0, bytes = 0, writes = 0, meta_reads = 0, meta_bytes = 0, meta_writes = 0;

    sample(const shora_fs& fs, const stripe_array& array, const v9_rig& rig)
        : stage(fs.staging_stats())
        , tree(fs.tree_stats())
        , work(fs.work_counters())
        , raid(array.concurrency_stats())
    {
        for (std::size_t i = 0; i < rig.simulated.size(); ++i)
        {
            const auto& data = rig.simulated[i]->data;
            const auto& meta = *rig.metadata.simulated[i];
            reads += data.reads;
            bytes += data.read_bytes;
            writes += data.write_bytes;
            meta_reads += meta.reads;
            meta_bytes += meta.read_bytes;
            meta_writes += meta.write_bytes;
        }
    }
};

// Keep the large initial file sparse. Give every timed overwrite its own
// serial. Retrying a refused request uses that same serial.
void stamp(std::span<std::uint8_t> bytes, std::uint32_t serial)
{
    std::ranges::fill(bytes, static_cast<std::uint8_t>(serial % 255 + 1));
    for (unsigned i = 0; i < 4; ++i)
    {
        bytes[i] = static_cast<std::uint8_t>(serial >> (i * 8));
    }
}

void verify(const v9_rig& live, std::uint64_t length, const std::vector<std::uint64_t>& trace, unsigned pages)
{
    auto cut = live.fork(power_cut_policy::drop_all);
    array_options options;
    options.stripe_cache_bytes = 0;
    auto array = cut.open(false, options);
    shora_fs fs(*array, volume, shora_fs::mode::check);
    fs.configure_cache(0);
    const auto file = require_value(fs.lookup("large"), errc::corrupt, "missing recovered file");
    check(file.size == length && file.allocated == length && fs.format_version() == 3, "recovered file mismatch");
    check(array->index_stats(index_id).total_pages == pages, "recovered metadata arena mismatch");
    std::map<std::uint64_t, std::uint32_t> latest;
    std::uint32_t serial = 0;
    for (auto pos : trace)
    {
        latest[pos * page] = ++serial;
    }
    byte_buffer expected(1_MiB);
    auto it = latest.begin();
    for (std::uint64_t offset = 0; offset < length; offset += expected.size())
    {
        std::ranges::fill(expected, 0);
        for (; it != latest.end() && it->first < offset + expected.size(); ++it)
        {
            stamp(std::span(expected).subspan(it->first - offset, page), it->second);
        }
        check(fs.read(file.ino, offset, expected.size()) == expected, "cacheless readback mismatch");
    }
    check(it == latest.end(), "overwrite beyond EOF");
}

void run(bool smoke, bool small)
{
    // Both files fill exactly 64 logical zones before the hot stream starts.
    const auto mib = smoke ? 512U : 32768U;
    const auto pages = mib * 256ULL;
    // The two fixed batches use 512 hot pages. Leave 17 of 2048 pages
    // after 31 smoke batches so the final 49-page pack must split.
    const auto calls = smoke ? 49U : 4096U;
    auto geometry = hc620_geometry;
    if (smoke)
    {
        geometry.zone_blocks = geometry.capacity_blocks = 1024;
    }
    v9_rig rig({raid_layout::raid10, 4}, 160, hc620_cmr, geometry);
    std::vector<std::uint64_t> trace;
    trace.reserve(513 + calls * batches);
    unsigned arena = small ? (smoke ? 160U : 0U) : (smoke ? 2048U : 131072U);
    unsigned retries = 0;
    {
        array_options options;
        options.deferred_reset_limit = 8;
        options.schedule_reclamation = true;
        options.stripe_stage = std::make_shared<v9_scratch>("raid", 512_MiB);
        auto a = rig.create(156, 64_KiB, options);
        a->create_volume(volume, 156);
        shora_fs fs(*a, volume, shora_fs::mode::format, arena, 3);
        fs.configure_split_cache(64_MiB);
        fs.configure_cache(0, false);
        fs.enable_append_batching(true);
        a->set_index_cache_pages(index_id, 65536);
        a->set_index_cache_pages("native/checksums", 8192);
        fs.enable_staging(std::make_shared<v9_scratch>("file", 512_MiB));
        const auto ino = fs.create("large").ino;
        const byte_buffer zeros(1_MiB);
        byte_buffer update(page);
        const auto prepare = [&](std::uint64_t pos)
        {
            check(pos < pages, "overwrite beyond file");
            trace.push_back(pos);
            stamp(update, static_cast<std::uint32_t>(trace.size()));
        };
        std::mt19937 rng(47011); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
        std::cout
            << std::setprecision(10)
            << "mib,small_index,phase,batch,calls,host_ms,sync_ms,host_MiB_s,staged,drained,packed_runs,ranges,"
               "raidstaged,bypass,sreads,swrites,dirty,peak,treeread_bytes,slot_loads,hdd_reads,hdd_bytes,"
               "hdd_write_bytes,meta_reads,meta_bytes,meta_write_bytes,fs_index_pages,fs_index_entries,checks,"
               "barrier_ns,drain_ns,split_hits,split_misses,check_ns,check_flush_ns,jprep_ns,jflush_ns,jfua_ns,jtxn,"
               "index_limit,hot_pages_left,retries\n";
        const auto phase = [&](const char* name, unsigned batch, unsigned count, std::size_t unit, auto action)
        {
            sample before(fs, *a, rig);
            const auto start = timer::now();
            for (unsigned i = 0; i < count; ++i)
            {
                action(i);
            }
            const auto sync = timer::now();
            fs.sync();
            const auto end = timer::now();
            const auto wall = std::chrono::duration<double, std::milli>(end - start).count();
            const auto barrier = std::chrono::duration<double, std::milli>(end - sync).count();
            sample after(fs, *a, rig);
            const auto st = a->index_stats(index_id);
            const auto hot = a->report_volume_zone(volume, hot_zone);
            const auto left = hot.start + hot.capacity - hot.wp;
            // All I/O and time counters are deltas. The RAID dirty and peak byte counts,
            // index gauges, first hot zone headroom and total retries are end snapshots.
            const auto& old_stage = before.stage;
            const auto& stage = after.stage;
            const auto& old_raid = before.raid;
            const auto& raid = after.raid;
            const auto& old_tree = before.tree;
            const auto& tree = after.tree;
            check(
                !stage.dirty && !stage.failures && !raid.stripe_stage_errors && !raid.stripe_stage_corrupt
                    && !tree.split_cache_rejects,
                "stage or split failure"
            );
            check(stage.staged == stage.drained + stage.replaced, "undrained scratch");
            std::cout << mib << ',' << small << ',' << name << ',' << batch << ',' << count << ',' << wall << ','
                      << barrier << ',' << count * unit * 1000.0 / wall / 1_MiB << ','
                      << stage.staged - old_stage.staged << ',' << stage.drained - old_stage.drained << ','
                      << stage.packed_runs - old_stage.packed_runs << ','
                      << stage.packed_ranges - old_stage.packed_ranges << ','
                      << raid.stripe_staged_bytes - old_raid.stripe_staged_bytes << ','
                      << raid.stripe_bypass_bytes - old_raid.stripe_bypass_bytes << ','
                      << raid.stripe_stage_reads - old_raid.stripe_stage_reads << ','
                      << raid.stripe_stage_writes - old_raid.stripe_stage_writes << ',' << raid.stripe_stage_used_bytes
                      << ',' << raid.stripe_stage_peak_bytes << ',' << tree.payload_read - old_tree.payload_read << ','
                      << tree.slot_loads - old_tree.slot_loads << ',' << after.reads - before.reads << ','
                      << after.bytes - before.bytes << ',' << after.writes - before.writes << ','
                      << after.meta_reads - before.meta_reads << ',' << after.meta_bytes - before.meta_bytes << ','
                      << after.meta_writes - before.meta_writes << ',' << st.used_pages << ',' << st.entries << ','
                      << raid.full_checkpoints - old_raid.full_checkpoints << ','
                      << after.work.barrier_ns - before.work.barrier_ns << ','
                      << after.work.drain_ns - before.work.drain_ns << ','
                      << tree.split_cache_hits - old_tree.split_cache_hits << ','
                      << tree.split_cache_misses - old_tree.split_cache_misses << ','
                      << raid.checkpoint_ns - old_raid.checkpoint_ns << ','
                      << raid.checkpoint_flush_ns - old_raid.checkpoint_flush_ns << ','
                      << raid.journal_prepare_ns - old_raid.journal_prepare_ns << ','
                      << raid.journal_flush_ns - old_raid.journal_flush_ns << ','
                      << raid.journal_fua_ns - old_raid.journal_fua_ns << ','
                      << raid.journal_transactions - old_raid.journal_transactions << ',' << st.total_pages << ','
                      << left << ',' << retries << '\n'
                      << std::flush;
            if (!small && batch)
            {
                check((batch < batches) == (left > 0), "unexpected first hot zone boundary");
                check(stage.packed_ranges - old_stage.packed_ranges >= count * 9 / 10, "packing collapsed across zone");
            }
        };
        phase("seq", 0, mib, 1_MiB, [&](unsigned i) { fs.write(ino, i * 1_MiB, zeros); });
        const auto fixed = [&](unsigned i, unsigned k)
        {
            const auto pos = (i * 19ULL % (mib * 16ULL)) * 16 + k;
            prepare(pos);
            fs.write(ino, pos * page, update);
        };
        phase("aligned", 0, 256, page, [&](unsigned i) { fixed(i, 7); });
        phase("ragged", 0, 257, page, [&](unsigned i) { fixed(i, 5); });
        for (unsigned batch = 1; batch <= batches; ++batch)
        {
            phase(
                "random",
                batch,
                calls,
                page,
                [&](unsigned i)
                {
                    const auto pos = rng() % pages;
                    prepare(pos);
                    try
                    {
                        fs.write(ino, pos * page, update);
                    }
                    catch (const error& e)
                    {
                        if (!small || retries || e.code != errc::no_space)
                        {
                            throw;
                        }
                        check(!a->poisoned() && !fs.staging_stats().dirty, "unsafe metadata rejection");
                        fs.sync();
                        arena = smoke ? 2048 : 16384;
                        fs.grow_metadata(arena);
                        fs.write(ino, pos * page, update);
                        ++retries;
                    }
                    if (i % 16 == 15 && fs.staging_stats().dirty >= 8_MiB)
                    {
                        fs.writeback_step();
                    }
                }
            );
        }
        check(retries == static_cast<unsigned>(small), "missing metadata refusal");
        check(trace.size() == 513 + calls * batches, "incomplete overwrite trace");
        // Cut immediately after sync, before orderly teardown can persist anything else.
        verify(rig, mib * 1_MiB, trace, arena);
    }
    std::cerr << "PASS " << mib << " MiB, " << batches << " batches, " << retries << " retries, " << trace.size()
              << " stamped overwrites, full cacheless readback\n";
}
} // namespace

int main(int argc, char** argv)
try
{
    constexpr auto usage = "usage: shora_fs_writeback [--smoke] [--small-index]\n";
    if (argc == 2 && std::string_view(argv[1]) == "--help")
    {
        std::cout << usage
                  << "Simulate 32 GiB of sparse RAID10 writes and 32 random batches. CSV goes to stdout.\n"
                     "--smoke        Use a 512 MiB file and 49 overwrites per batch.\n"
                     "--small-index  Require an ENOSPC refusal, then grow and retry the same page.\n";
        return 0;
    }
    bool smoke = false;
    bool small = false;
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view arg(argv[i]);
        if (arg == "--smoke" && !smoke)
        {
            smoke = true;
        }
        else if (arg == "--small-index" && !small)
        {
            small = true;
        }
        else
        {
            std::cerr << usage;
            return 2;
        }
    }
    run(smoke, small);
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
