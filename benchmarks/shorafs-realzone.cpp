// RAID10 Format 3 pressure at the HC620 zone size. Sparse simulation only.
#include "v9-writeback.hpp"

#include <charconv>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <random>
#include <string_view>

#include <sys/resource.h>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using timer = std::chrono::steady_clock;
using namespace tau::shora::test::writeback;
constexpr unsigned default_batches = 34, calls = 4096, zones = 40, arena = 131072;
constexpr std::uint64_t file_size = 19_GiB;

double ms(timer::time_point begin)
{
    return std::chrono::duration<double, std::milli>(timer::now() - begin).count();
}

auto peak_kib()
{
    rusage usage{};
    check(!getrusage(RUSAGE_SELF, &usage), "getrusage");
    return usage.ru_maxrss;
}

void run(bool hot, unsigned batches)
{
    const auto updates = std::size_t{batches} * calls;
    v9_rig rig({raid_layout::raid10, 4}, 44, hc620_cmr, hc620_geometry);
    std::optional<v9_rig> durable;
    std::vector<std::uint64_t> trace;
    trace.reserve(updates);
    {
        array_options options;
        options.deferred_reset_limit = 8;
        options.schedule_reclamation = true;
        options.stripe_stage = std::make_shared<v9_scratch>("raid", 512_MiB);
        auto a = rig.create(zones, 64_KiB, options);
        a->create_volume(volume, zones);
        shora_fs fs(*a, volume, shora_fs::mode::format, arena, 3);
        fs.configure_split_cache(64_MiB);
        fs.configure_cache(0, false);
        fs.enable_append_batching(true);
        a->set_index_cache_pages(index_id, 65536);
        a->set_index_cache_pages("native/checksums", 8192);
        fs.enable_staging(std::make_shared<v9_scratch>("file", 512_MiB));
        const auto ino = fs.create("large").ino;
        byte_buffer zeros(1_MiB);
        byte_buffer update(page);
        auto now = timer::now();
        for (std::uint64_t off = 0; off < file_size; off += zeros.size())
        {
            fs.write(ino, off, zeros);
        }
        fs.sync();
        const auto filled = fs.stats();
        check(filled.capacity == 20_GiB && filled.live == file_size && filled.written == file_size, "prefill drift");
        std::cerr << "prefilled " << filled.live << " bytes in " << ms(now) << " ms, peak " << peak_kib() << " KiB\n";
        const auto pages = (hot ? 1_GiB : file_size) / page;
        std::mt19937 rng(47011); // NOLINT(bugprone-random-generator-seed) Fixed trace.
        std::cout << std::setprecision(10)
                  << "hot,batch,calls,total_ms,MiB_s,write_p99_us,write_max_us,step_ms,step_max_ms,sync_ms,"
                     "drain_ns,barrier_ns,staged,replaced,drained,proactive_bytes,ranges,packed_runs,stripe_staged,"
                     "written,reserve,resets,relocated,reclaimed,slices,blocking_gc,sync_blocking,move_us,gc_reads,"
                     "gc_extents,gc_read_us,gc_publish_us,gc_barrier_us,reset_us,checks,check_ns,check_flush_ns,"
                     "hdd_reads,hdd_read_bytes,hdd_write_bytes,meta_reads,meta_read_bytes,meta_write_bytes,split_hits,"
                     "split_misses,slot_loads,fs_used_pages,payload_read_bytes,peak_kib,step_resets,sync_resets,"
                     "inline_resets,async_done,reset_service_ns,reset_wait_ns,stage_peak,raid_peak,live,capacity,loans,"
                     "borrowed_bytes,proactive_resets,gc_plan_us,gc_audit_us,gc_resumed_slices,gc_stale_hints\n";
        for (unsigned batch = 1; batch <= batches; ++batch)
        {
            const sample before(fs, *a, rig);
            double step_ms = 0;
            double step_max = 0;
            double sync = 0;
            double elapsed = 0;
            std::uint64_t step_resets = 0;
            std::uint64_t sync_resets = 0;
            std::vector<double> writes;
            writes.reserve(calls);
            const char* operation = "write";
            auto start = timer::now();
            try
            {
                for (unsigned i = 0; i < calls; ++i)
                {
                    const auto pos = rng() % pages;
                    stamp(update, static_cast<std::uint32_t>(trace.size() + 1));
                    operation = "write";
                    auto begin = timer::now();
                    fs.write(ino, pos * page, update);
                    writes.push_back(ms(begin) * 1000);
                    trace.push_back(pos);
                    if (i % 16 == 15 && fs.staging_stats().dirty >= 8_MiB)
                    {
                        operation = "writeback";
                        const auto resets = fs.collections();
                        begin = timer::now();
                        fs.writeback_step();
                        const auto elapsed = ms(begin);
                        step_ms += elapsed;
                        step_max = std::max(step_max, elapsed);
                        step_resets += fs.collections() - resets;
                    }
                }
                operation = "sync";
                const auto resets = fs.collections();
                const auto begin = timer::now();
                fs.sync();
                sync = ms(begin);
                elapsed = ms(start);
                if (batch == batches)
                {
                    // Preserve only data durable at the final barrier, before
                    // sampling further counters or releasing either live cache.
                    durable.emplace(rig.fork(power_cut_policy::drop_all));
                }
                sync_resets = fs.collections() - resets;
            }
            catch (...)
            {
                const auto gc = fs.work_counters();
                std::cerr << "failure batch=" << batch << " op=" << operation << " acked=" << writes.size()
                          << " dirty=" << fs.staging_stats().dirty << " resets=" << gc.resets
                          << " moved=" << gc.relocated << " refused=" << gc.refused << " poisoned=" << a->poisoned()
                          << '\n';
                throw;
            }
            const sample after(fs, *a, rig);
            const auto& old = before.work;
            const auto gc = fs.stats();
            const auto& stage = after.stage;
            const auto& raid = after.raid;
            const auto& prev = before.raid;
            const auto& tree = after.tree;
            check(
                !stage.dirty && !stage.failures && !raid.stripe_stage_errors && !raid.stripe_stage_corrupt
                    && !raid.resets_failed && !tree.split_cache_rejects,
                "cache or reset failure"
            );
            check(gc.capacity == 20_GiB && gc.live == file_size && !gc.refused, "lost 95 percent occupancy");
            check(
                stage.staged == stage.drained + stage.replaced && stage.staged == trace.size() * page,
                "staging accounting"
            );
            std::ranges::sort(writes);
            std::cout << hot << ',' << batch << ',' << calls << ',' << elapsed << ','
                      << calls * page * 1000.0 / elapsed / 1_MiB << ',' << writes[(calls * 99 + 99) / 100 - 1] << ','
                      << writes.back() << ',' << step_ms << ',' << step_max << ',' << sync << ','
                      << gc.drain_ns - old.drain_ns << ',' << gc.barrier_ns - old.barrier_ns << ','
                      << stage.staged - before.stage.staged << ',' << stage.replaced - before.stage.replaced << ','
                      << stage.drained - before.stage.drained << ','
                      << stage.proactive_bytes - before.stage.proactive_bytes << ','
                      << stage.packed_ranges - before.stage.packed_ranges << ','
                      << stage.packed_runs - before.stage.packed_runs << ','
                      << raid.stripe_staged_bytes - prev.stripe_staged_bytes << ',' << gc.written << ',' << gc.reserve
                      << ',' << gc.resets - old.resets << ',' << gc.relocated - old.relocated << ','
                      << gc.reclaimed - old.reclaimed << ',' << gc.slices - old.slices << ','
                      << gc.blocking_gc - old.blocking_gc << ',' << gc.sync_blocking - old.sync_blocking << ','
                      << gc.move_us - old.move_us << ',' << gc.gc_reads - old.gc_reads << ','
                      << gc.gc_extents - old.gc_extents << ',' << gc.gc_read_us - old.gc_read_us << ','
                      << gc.gc_publish_us - old.gc_publish_us << ',' << gc.barrier_us - old.barrier_us << ','
                      << gc.reset_us - old.reset_us << ',' << raid.full_checkpoints - prev.full_checkpoints << ','
                      << raid.checkpoint_ns - prev.checkpoint_ns << ','
                      << raid.checkpoint_flush_ns - prev.checkpoint_flush_ns << ',' << after.reads - before.reads << ','
                      << after.bytes - before.bytes << ',' << after.writes - before.writes << ','
                      << after.meta_reads - before.meta_reads << ',' << after.meta_bytes - before.meta_bytes << ','
                      << after.meta_writes - before.meta_writes << ','
                      << tree.split_cache_hits - before.tree.split_cache_hits << ','
                      << tree.split_cache_misses - before.tree.split_cache_misses << ','
                      << tree.slot_loads - before.tree.slot_loads << ',' << a->index_stats(index_id).used_pages << ','
                      << tree.payload_read - before.tree.payload_read << ',' << peak_kib() << ',' << step_resets << ','
                      << sync_resets << ',' << raid.inline_resets - prev.inline_resets << ','
                      << raid.resets_done - prev.resets_done << ',' << raid.reset_service_ns - prev.reset_service_ns
                      << ',' << raid.reset_wait_ns - prev.reset_wait_ns << ',' << stage.peak << ','
                      << raid.stripe_stage_peak_bytes << ',' << gc.live << ',' << gc.capacity << ','
                      << gc.loans - old.loans << ',' << gc.borrowed_bytes - old.borrowed_bytes << ','
                      << gc.proactive_resets - old.proactive_resets << ',' << gc.gc_plan_us - old.gc_plan_us << ','
                      << gc.gc_audit_us - old.gc_audit_us << ',' << gc.gc_resumed_slices - old.gc_resumed_slices << ','
                      << gc.gc_stale_hints - old.gc_stale_hints << '\n'
                      << std::flush;
        }
        const auto total = fs.stats();
        check(trace.size() == updates && total.resets && total.relocated && total.reclaimed, "did not reclaim");
        std::cerr << "GC resets=" << total.resets << " relocated=" << total.relocated
                  << " reclaimed=" << total.reclaimed << '\n';
    }
    const auto start = timer::now();
    verify(require_value(std::move(durable), errc::corrupt, "missing final snapshot"), file_size, trace, arena);
    std::cerr << "PASS " << trace.size() << " updates, all " << file_size << " bytes after cache loss, " << ms(start)
              << " ms, peak " << peak_kib() << " KiB\n";
}
} // namespace

int main(int argc, char** argv)
try
{
    constexpr auto usage = "usage: shora_fs_realzone [--hot] [--batches 34..256]\n";
    if (argc == 2 && std::string_view(argv[1]) == "--help")
    {
        std::cout << usage << "Replay 16 MiB batches of 4 KiB overwrites on a 19 GiB simulated RAID10 file.\n"
                  << "By default 34 batches exercise the first GC. Each run verifies the entire file.\n"
                  << "--hot    Confine overwrites to its first GiB.\n";
        return 0;
    }
    bool hot = false;
    unsigned batches = 0;
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view option = argv[i];
        if (option == "--hot" && !hot)
        {
            hot = true;
        }
        else if (option == "--batches" && !batches && i + 1 < argc)
        {
            const std::string_view arg = argv[++i];
            const auto parsed = std::from_chars(arg.begin(), arg.end(), batches);
            if (parsed.ec != std::errc{} || parsed.ptr != arg.end() || batches < default_batches || batches > 256)
            {
                std::cerr << usage;
                return 2;
            }
        }
        else
        {
            std::cerr << usage;
            return 2;
        }
    }
    run(hot, batches ? batches : default_batches);
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
