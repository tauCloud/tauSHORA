// The real owner drives writeback and maintenance. Sparse v9 members
// have no device service times. This is a software contention test.
#include <tau/shora/fs/maintenance.hpp>
#include "../apps/shorafs/fair_requests.hpp"
#include "v9-writeback.hpp"

#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <climits>
#include <ctime>
#include <future>
#include <iomanip>
#include <iostream>
#include <random>
#include <span>

#include <sys/resource.h>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using namespace tau::shora::test::writeback;
using timer = std::chrono::steady_clock;

constexpr unsigned calls = 4096, zones = 40;

struct config
{
    bool smoke = false, hot = false, fair = false, adaptive = false, cache_edits = false;
    unsigned batches = 0, writers = 1, audit_nodes = 0;
};

double us(timer::time_point first, timer::time_point last)
{
    return std::chrono::duration<double, std::micro>(last - first).count();
}

// Process time includes helper threads. It need not fit inside wall time.
std::uint64_t process_cpu_ns()
{
    timespec t{};
    check(!clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t), "process CPU clock");
    return static_cast<std::uint64_t>(t.tv_sec) * 1'000'000'000 + t.tv_nsec;
}

struct work
{
    std::uint64_t slices = 0, resets = 0, blocking = 0, moved = 0, drained = 0, drains = 0, gc_us = 0;

    explicit work(const shora_fs& fs)
        : work(fs.work_counters(), fs.staging_stats())
    {
    }

    work(const shora_fs::statistics& s, const shora_fs::staging_statistics& t)
        : slices(s.slices)
        , resets(s.resets)
        , blocking(s.blocking_gc)
        , moved(s.relocated)
        , drained(t.drained)
        , drains(t.proactive)
        , gc_us(s.move_us + s.barrier_us + s.reset_us)
    {
    }

    work() = default;

    bool gc() const
    {
        return slices || resets || blocking || moved;
    }

    void add(const work& a, const work& b)
    {
        slices += b.slices - a.slices;
        resets += b.resets - a.resets;
        blocking += b.blocking - a.blocking;
        moved += b.moved - a.moved;
        drained += b.drained - a.drained;
        drains += b.drains - a.drains;
        gc_us += b.gc_us - a.gc_us;
    }

    bool operator==(const work&) const = default;

    void emit() const
    {
        std::cout << ',' << slices << ',' << resets << ',' << blocking << ',' << moved << ',' << drained << ','
                  << drains << ',' << gc_us;
    }
};

struct event
{
    double wait = 0, hold = 0, service = 0;
    bool gap_gc = false, gap_drain = false, own_gc = false;
    unsigned writer = 0;
    unsigned peers = 0;
    timer::time_point arrival{}, admitted{}, locked{}, held_until{};

    double gate_us() const
    {
        return us(arrival, admitted);
    }

    double guard_us() const
    {
        return us(admitted, locked);
    }
};

struct coverage
{
    std::uint64_t gate_ns = 0, guard_ns = 0, count = 0, max_ns = 0;

    constexpr void add(timer::time_point first, timer::time_point last, const event& target)
    {
        first = std::max(first, target.arrival);
        last = std::min(last, target.locked);
        if (first >= last)
        {
            return;
        }
        const auto split = std::clamp(target.admitted, first, last);
        const std::uint64_t gate = std::chrono::duration_cast<std::chrono::nanoseconds>(split - first).count();
        const std::uint64_t guard = std::chrono::duration_cast<std::chrono::nanoseconds>(last - split).count();
        gate_ns += gate;
        guard_ns += guard;
        ++count;
        max_ns = std::max(max_ns, gate + guard);
    }

    bool operator==(const coverage&) const = default;
};

constexpr std::array labels{"peer", "gc_gap", "drain_gap", "other_gap"};
using partition = std::array<coverage, labels.size()>;

// The prefix is in guard acquisition order and ends with the target.
// A gap belongs to the following acquisition. Its counters describe
// progress anywhere in the gap, not necessarily in the clipped piece.
constexpr partition overlap(std::span<const event> prefix)
{
    const auto& target = prefix.back();
    partition result{};
    auto prior = target.arrival;
    for (const auto& e : prefix)
    {
        result[e.gap_gc ? 1 : e.gap_drain ? 2 : 3].add(prior, e.locked, target);
        result[0].add(e.locked, e.held_until, target);
        prior = e.held_until;
    }
    return result;
}

// Deterministic nanosecond fixtures. One wait starts inside a peer
// hold and splits the next one. A mixed gap belongs to GC only.
static_assert(
    []
    {
        auto at = [](int n) { return timer::time_point{std::chrono::nanoseconds{n}}; };
        std::array<event, 4> writes{
            {{.locked = at(10), .held_until = at(20)},
             {.gap_gc = true, .gap_drain = true, .locked = at(25), .held_until = at(40)},
             {.gap_drain = true, .locked = at(48), .held_until = at(57)},
             {.held_until = at(70)}}
        };
        const auto test = [&](int first, int split, int last)
        {
            auto& target = writes.back();
            target.arrival = at(first);
            target.admitted = at(split);
            target.locked = at(last);
            return overlap(writes);
        };
        return test(15, 31, 63) == partition{{{11, 18, 3, 15}, {5, 0, 1, 5}, {0, 8, 1, 8}, {0, 6, 1, 6}}}
               && test(22, 24, 63)[1] == coverage{2, 1, 1, 3} && test(5, 5, 63)[3] == coverage{0, 11, 2, 6}
               && test(50, 53, 57) == partition{{{3, 4, 1, 7}, {}, {}, {}}}
               && test(57, 60, 63) == partition{{{}, {}, {}, {3, 3, 1, 6}}}
               && test(57, 63, 63) == partition{{{}, {}, {}, {6, 0, 1, 6}}} && test(63, 63, 63) == partition{};
    }()
);

struct interval
{
    std::vector<event> writes{calls};
    work worker{}, foreground{}, sync{};
    std::atomic<unsigned> count = 0;
    unsigned max_peers = 0, busy_run = 0, max_busy_run = 0;
    bool busy = false;

    // Only the owner thread can change counters between foreground
    // operations. Several publications can occur in one gap. A wait can
    // also overlap earlier requests by other foreground writers.
    event measure(
        shora_fs& fs,
        work& previous,
        work& group,
        timer::time_point start,
        timer::time_point admitted,
        timer::time_point locked,
        auto prepare,
        auto operation
    )
    {
        const work before(fs);
        work gap{};
        gap.add(previous, before);
        worker.add(previous, before);
        prepare();
        const auto begin = timer::now();
        operation();
        const auto end = timer::now();
        // Count consecutive requests arriving after a busy release
        // without a productive worker gap. This bounds opportunities,
        // not scheduler wait time.
        busy_run = busy && !gap.gc() && !gap.drained ? busy_run + 1 : 0;
        max_busy_run = std::max(max_busy_run, busy_run);
        const auto stage = fs.staging_stats();
        busy = stage.dirty >= stage.threshold;
        previous = work(fs.work_counters(), stage);
        work current{};
        current.add(before, previous);
        group.add(before, previous);
        const auto wait = us(start, locked);
        const auto held_until = timer::now();
        return {
            .wait = wait,
            .hold = us(locked, held_until),
            .service = us(begin, end),
            .gap_gc = gap.gc(),
            .gap_drain = gap.drained != 0,
            .own_gc = current.gc(),
            .arrival = start,
            .admitted = admitted,
            .locked = locked,
            .held_until = held_until
        };
    }

    void emit_gate(unsigned writers) const
    {
        std::vector<unsigned> peers;
        peers.reserve(calls);
        for (const auto& e : writes)
        {
            peers.push_back(e.peers);
        }
        std::ranges::sort(peers);
        std::cout << ',' << peers[(calls * 99 + 99) / 100 - 1] << ','
                  << std::ranges::count_if(peers, [&](unsigned n) { return n >= writers; });
        std::vector<double> times;
        times.reserve(calls);
        for (auto get : {&event::gate_us, &event::guard_us})
        {
            times.clear();
            for (const auto& e : writes)
            {
                times.push_back((e.*get)());
            }
            std::ranges::sort(times);
            std::cout << ',' << times[(calls * 99 + 99) / 100 - 1] << ',' << times.back();
        }
    }

    // Keep the first slowest request in actual lock acquisition order.
    std::size_t emit() const
    {
        std::vector<double> times;
        times.reserve(calls);
        for (auto get : {&event::wait, &event::hold, &event::service})
        {
            times.clear();
            for (const auto& e : writes)
            {
                times.push_back(e.*get);
            }
            std::ranges::sort(times);
            std::cout << ',' << times[(calls * 99 + 99) / 100 - 1] << ',' << times.back() << ','
                      << std::ranges::count_if(times, [](double d) { return d >= 1e6; });
        }
        double max_wait_gc = 0;
        double max_wait_drain = 0;
        double max_wait_other = 0;
        double max_write_gc = 0;
        double max_write_other = 0;
        double max_request = 0;
        std::size_t worst = 0;
        unsigned gap_gc = 0;
        unsigned gap_drain = 0;
        unsigned direct_gc = 0;
        unsigned slow = 0;
        unsigned streak = 0;
        unsigned longest = 0;
        unsigned last = UINT_MAX;
        times.clear();
        for (const auto& e : writes)
        {
            auto& wait = e.gap_gc ? max_wait_gc : e.gap_drain ? max_wait_drain : max_wait_other;
            wait = std::max(wait, e.wait);
            auto& service = e.own_gc ? max_write_gc : max_write_other;
            service = std::max(service, e.service);
            gap_gc += e.gap_gc;
            gap_drain += !e.gap_gc && e.gap_drain;
            direct_gc += e.own_gc;
            const auto elapsed = e.wait + e.hold;
            if (elapsed > max_request)
            {
                max_request = elapsed;
                worst = times.size();
            }
            times.push_back(elapsed);
            slow += elapsed >= 1e6;
            streak = e.writer == last ? streak + 1 : 1;
            last = e.writer;
            longest = std::max(longest, streak);
        }
        std::ranges::sort(times);
        std::cout << ',' << times[(calls * 99 + 99) / 100 - 1] << ',' << max_request << ',' << slow << ',' << longest
                  << ',' << max_peers << ',' << max_busy_run << ',' << gap_gc << ',' << gap_drain << ',' << direct_gc
                  << ',' << max_wait_gc << ',' << max_wait_drain << ',' << max_wait_other << ',' << max_write_gc << ','
                  << max_write_other;
        return worst;
    }
};

void run(config c)
{
    constexpr physical_geometry small{4096, 8192, 8192, 0, 0};
    const auto geometry = c.smoke ? small : hc620_geometry;
    const auto zone = c.smoke ? 64_MiB : 512_MiB;
    const auto length = 38 * zone;
    const auto arena = c.smoke ? 16384U : 131072U;
    const auto pages = (c.hot ? 2 * zone : length) / page;
    std::mt19937 rng(47011); // NOLINT(bugprone-random-generator-seed) Fixed trace.
    std::vector<std::uint64_t> trace(static_cast<std::size_t>(c.batches) * calls);
    for (auto& pos : trace)
    {
        pos = rng() % pages;
    }
    v9_rig rig({raid_layout::raid10, 4}, zones + 4, c.smoke ? 1_GiB : hc620_cmr, geometry);
    std::optional<v9_rig> durable;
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
        fs.enable_staging(std::make_shared<v9_scratch>("file", 512_MiB), c.cache_edits, c.audit_nodes);
        const auto ino = fs.create("large").ino;
        byte_buffer zeros(1_MiB);
        for (std::uint64_t offset = 0; offset < length; offset += zeros.size())
        {
            fs.write(ino, offset, zeros);
        }
        fs.sync();
        const auto filled = fs.stats();
        check(filled.capacity == zones * zone && filled.live == length && filled.written == length, "prefill drift");
        std::cout << std::setprecision(10)
                  << "smoke,hot,writers,batch,calls,total_ms,MiB_s,wait_p99_us,wait_max_us,wait_ge_s,hold_p99_us,hold_"
                     "max_us,hold_ge_s,"
                     "write_p99_us,write_max_us,write_ge_s,request_p99_us,request_max_us,request_ge_s,writer_streak,"
                     "max_peers,busy_streak,"
                     "gap_gc,gap_drain,write_gc,wait_gc_max_us,wait_drain_max_us,wait_other_max_us,write_gc_max_us,"
                     "write_other_max_us,sync_wait_us,sync_hold_us,sync_us,sync_gap_gc,sync_gap_drain,sync_gc";
        for (const auto* name : {"worker", "writer", "sync"})
        {
            for (const auto* metric : {"slices", "resets", "blocking", "moved", "drained", "proactive", "gc_us"})
            {
                std::cout << ',' << name << '_' << metric;
            }
        }
        std::cout << ",capacity,live,written,staged,replaced,stage_peak,stage_paced,raid_staged,gc_plan_us,gc_audit_us,"
                     "drain_ns,barrier_ns,checkpoint_ns,member_data_bytes,member_meta_bytes,peak_kib,"
                     "fair,adaptive,grace_ms,pending_peak,passes,sync_gate_us,peers_p99,peers_ge_writers,"
                     "gate_p99_us,gate_max_us,guard_p99_us,guard_max_us,"
                     "stage_tree_cache,edit_hits,edit_misses,sync_drain_ns,sync_barrier_ns,sync_checkpoint_ns,"
                     "sync_gc_plan_us,sync_gc_audit_us,sync_cpu_ns,"
                     "worst_request_index,worst_request_writer,worst_request_peers,worst_request_gate_us,"
                     "worst_request_guard_us,worst_request_wait_us,worst_request_hold_us,worst_request_write_us,"
                     "worst_request_gap_gc,worst_request_gap_drain,worst_request_own_gc,"
                     "sync_dirty_before,sync_threshold_before,sync_threshold_after,sync_cost_ns_per_mib_before,"
                     "sync_cost_ns_per_mib_after,sync_runs,sync_packed_runs,sync_packed_ranges";
        for (const auto* name : labels)
        {
            std::cout << ",worst_request_gate_" << name << "_ns,worst_request_guard_" << name << "_ns,worst_request_"
                      << name << "_count,worst_request_" << name << "_max_ns";
        }
        std::cout << ",gc_full_plans,gc_fragment_plans,gc_fragment_fallbacks"
                     ",gc_predictions,gc_prediction_matches,gc_prediction_misses,gc_pressure_yields"
                     ",gc_audit_nodes,gc_audit_yields,gc_audit_resumes,gc_audit_invalidations\n";
        sample previous(fs, *a, rig);
        work last(fs);
        auto start = timer::now();
        fs_maintenance owner(fs);
        cli::fair_requests gate(c.adaptive ? cli::fair_requests::poll : std::chrono::milliseconds{});
        const auto acquire = [&](timer::time_point& admitted)
        {
            if (!c.fair && !c.adaptive)
            {
                return owner.acquire();
            }
            // Use the frontend queue without a FUSE session or interrupts.
            // The head callback also runs for a grace-period pass.
            return gate.acquire(owner, [] { return false; }, [&] { admitted = timer::now(); });
        };
        std::uint64_t previous_passes = 0;
        for (unsigned batch = 0; batch < c.batches; ++batch)
        {
            interval row;
            std::atomic<bool> failed = false;
            auto writer = [&](unsigned id)
            {
                byte_buffer update(page);
                for (unsigned i = 0; i < calls / c.writers && !failed.load(); ++i)
                {
                    const auto seen = row.count.load(std::memory_order_relaxed);
                    const auto arrival = timer::now();
                    auto admitted = arrival;
                    const auto guard = acquire(admitted);
                    const auto locked = timer::now();
                    const auto index = row.count.load(std::memory_order_relaxed);
                    row.max_peers = std::max(row.max_peers, index - seen);
                    // The true order at the mutex assigns both the position
                    // and serial, even when different writers hit one page.
                    const auto serial = batch * calls + index;
                    const auto offset = trace[serial] * page;
                    auto& event = row.writes[index];
                    event = row.measure(
                        fs,
                        last,
                        row.foreground,
                        arrival,
                        admitted,
                        locked,
                        [&] { stamp(update, serial + 1); },
                        [&] { fs.write(ino, offset, update); }
                    );
                    event.writer = id;
                    event.peers = index - seen;
                    row.count.store(index + 1, std::memory_order_relaxed);
                }
            };
            if (c.writers == 1)
            {
                writer(0);
            }
            else
            {
                std::vector<std::future<void>> peers;
                peers.reserve(c.writers);
                for (unsigned id = 0; id < c.writers; ++id)
                {
                    peers.push_back(
                        std::async(
                            std::launch::async,
                            [&, id]
                            {
                                try
                                {
                                    writer(id);
                                }
                                catch (...)
                                {
                                    failed = true;
                                    throw;
                                }
                            }
                        )
                    );
                }
                for (auto& peer : peers)
                {
                    peer.get();
                }
            }
            check(row.count == calls, "wrong number of writes");
            const auto arrival = timer::now();
            auto admitted = arrival;
            auto guard = acquire(admitted);
            const auto locked = timer::now();
            // The worker may have drained pages since the final write.
            // Sample under the guard, before both service clocks. Keep
            // the array sample here and off the per-write path.
            const auto before = fs.staging_stats();
            const auto prior = fs.work_counters();
            const auto checkpoint = a->concurrency_stats().checkpoint_ns;
            std::uint64_t cpu = 0;
            const auto sync = row.measure(
                fs,
                last,
                row.sync,
                arrival,
                admitted,
                locked,
                [] {},
                [&]
                {
                    const auto begin = process_cpu_ns();
                    fs.sync();
                    cpu = process_cpu_ns() - begin;
                }
            );
            const auto done = fs.work_counters();
            const auto checkpoints = a->concurrency_stats().checkpoint_ns - checkpoint;
            const auto elapsed = us(start, timer::now()) / 1000;
            if (batch + 1 == c.batches)
            {
                durable.emplace(rig.fork(power_cut_policy::drop_all));
            }
            const sample after(fs, *a, rig);
            const auto gc = fs.stats();
            guard.unlock();
            start = timer::now();
            const auto& t = after.stage;
            const auto& r = after.raid;
            const auto& s = previous.stage;
            const auto& g = previous.work;
            check(
                !t.dirty && !t.failures && !r.stripe_stage_errors && !r.stripe_stage_corrupt && !r.resets_failed
                    && !after.tree.split_cache_rejects,
                "cache or reset failure"
            );
            check(gc.capacity == zones * zone && gc.live == length && !gc.refused, "lost 95 percent occupancy");
            check(t.staged == t.drained + t.replaced && t.staged - s.staged == calls * page, "staging accounting");
            check(t.cache_edits == c.cache_edits && done.syncs == prior.syncs + 1, "invalid sync sample");
            check(
                before.dirty == row.sync.drained && before.drained + before.dirty == t.drained
                    && before.staged == t.staged && before.replaced == t.replaced,
                "sync backlog mismatch"
            );
            work total{};
            work classified{};
            total.add(work(g, s), last);
            for (auto part : {row.worker, row.foreground, row.sync})
            {
                classified.add(work{}, part);
            }
            check(total == classified, "unattributed work");
            rusage usage{};
            check(!getrusage(RUSAGE_SELF, &usage), "getrusage");
            std::cout << c.smoke << ',' << c.hot << ',' << c.writers << ',' << batch + 1 << ',' << calls << ','
                      << elapsed << ',' << calls * page * 1000.0 / elapsed / 1_MiB;
            const auto worst = row.emit();
            std::cout << ',' << sync.wait << ',' << sync.hold << ',' << sync.service << ',' << sync.gap_gc << ','
                      << sync.gap_drain << ',' << sync.own_gc;
            row.worker.emit();
            row.foreground.emit();
            row.sync.emit();
            std::cout << ',' << gc.capacity << ',' << gc.live << ',' << gc.written << ',' << t.staged - s.staged << ','
                      << t.replaced - s.replaced << ',' << t.peak << ',' << t.paced - s.paced << ','
                      << r.stripe_staged_bytes - previous.raid.stripe_staged_bytes << ','
                      << gc.gc_plan_us - g.gc_plan_us << ',' << gc.gc_audit_us - g.gc_audit_us << ','
                      << gc.drain_ns - g.drain_ns << ',' << gc.barrier_ns - g.barrier_ns << ','
                      << r.checkpoint_ns - previous.raid.checkpoint_ns << ',' << after.writes - previous.writes << ','
                      << after.meta_writes - previous.meta_writes << ',' << usage.ru_maxrss;
            check(!gate.pending(), "foreground queue did not drain");
            const auto passes = gate.passes();
            std::cout << ',' << c.fair << ',' << c.adaptive << ',' << gate.grace().count() << ',' << gate.peak() << ','
                      << passes - previous_passes << ',' << us(arrival, admitted);
            row.emit_gate(c.writers);
            std::cout << ',' << t.cache_edits << ',' << after.tree.edit_hits - previous.tree.edit_hits << ','
                      << after.tree.edit_misses - previous.tree.edit_misses << ',' << done.drain_ns - prior.drain_ns
                      << ',' << done.barrier_ns - prior.barrier_ns << ',' << checkpoints << ','
                      << done.gc_plan_us - prior.gc_plan_us << ',' << done.gc_audit_us - prior.gc_audit_us << ','
                      << cpu;
            const auto& e = row.writes[worst];
            std::cout << ',' << worst << ',' << e.writer << ',' << e.peers << ',' << e.gate_us() << ',' << e.guard_us()
                      << ',' << e.wait << ',' << e.hold << ',' << e.service << ',' << e.gap_gc << ',' << e.gap_drain
                      << ',' << e.own_gc << ',' << before.dirty << ',' << before.threshold << ',' << t.threshold << ','
                      << before.cost_ns_per_mib << ',' << t.cost_ns_per_mib << ',' << t.runs - before.runs << ','
                      << t.packed_runs - before.packed_runs << ',' << t.packed_ranges - before.packed_ranges;
            for (const auto& part : overlap(std::span(row.writes).first(worst + 1)))
            {
                std::cout << ',' << part.gate_ns << ',' << part.guard_ns << ',' << part.count << ',' << part.max_ns;
            }
            std::cout << ',' << gc.gc_full_plans - g.gc_full_plans << ',' << gc.gc_fragment_plans - g.gc_fragment_plans
                      << ',' << gc.gc_fragment_fallbacks - g.gc_fragment_fallbacks << ','
                      << gc.gc_predictions - g.gc_predictions << ','
                      << gc.gc_prediction_matches - g.gc_prediction_matches << ','
                      << gc.gc_prediction_misses - g.gc_prediction_misses << ','
                      << gc.gc_pressure_yields - g.gc_pressure_yields << ',' << c.audit_nodes << ','
                      << gc.gc_audit_yields - g.gc_audit_yields << ',' << gc.gc_audit_resumes - g.gc_audit_resumes
                      << ',' << gc.gc_audit_invalidations - g.gc_audit_invalidations << '\n'
                      << std::flush;
            previous_passes = passes;
            previous = after;
        }
        check(last.resets && last.moved, "did not reclaim");
        std::cerr << "GC resets=" << last.resets << " moved=" << last.moved << " blocked=" << last.blocking
                  << " worker drains=" << last.drains << '\n';
    }
    verify(require_value(std::move(durable), errc::corrupt, "missing snapshot"), length, trace, arena);
    std::cerr << "PASS " << trace.size() << " updates, all " << length << " bytes after cache loss\n";
}
} // namespace

int main(int argc, char** argv)
try
{
    constexpr auto usage = "usage: shora_fs_maintenance [--smoke] [--hot] [--writers 1|2|4|8] [--fair|--adaptive] "
                           "[--stage-tree-cache] [--gc-audit-nodes 256..65536] [--batches N]\n";
    config c;
    bool set = false;
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view option = argv[i];
        if (option == "--help" && argc == 2)
        {
            std::cout << usage
                      << "Queue options require at least two writers.\nDefault: 96 batches at 19 GiB live (range "
                         "34..256). Smoke: 8 batches at 2432 MiB (range 6..16).\n";
            return 0;
        }
        if ((option == "--fair" || option == "--adaptive") && !c.fair && !c.adaptive)
        {
            c.fair = option == "--fair";
            c.adaptive = option == "--adaptive";
        }
        else if (option == "--smoke" && !c.smoke)
        {
            c.smoke = true;
        }
        else if (option == "--stage-tree-cache" && !c.cache_edits)
        {
            c.cache_edits = true;
        }
        else if (option == "--hot" && !c.hot)
        {
            c.hot = true;
        }
        else if (
            ((option == "--batches" && !c.batches) || (option == "--writers" && !set)
             || (option == "--gc-audit-nodes" && !c.audit_nodes))
            && i + 1 < argc
        )
        {
            const std::string_view value = argv[++i];
            unsigned n = 0;
            const auto parsed = std::from_chars(value.begin(), value.end(), n);
            if (parsed.ec != std::errc{} || parsed.ptr != value.end() || !n)
            {
                std::cerr << usage;
                return 2;
            }
            if (option == "--gc-audit-nodes")
            {
                if (n < 256 || n > 65536)
                {
                    std::cerr << usage;
                    return 2;
                }
                c.audit_nodes = n;
            }
            else if (option == "--writers")
            {
                set = true;
                c.writers = n;
            }
            else
            {
                c.batches = n;
            }
        }
        else
        {
            std::cerr << usage;
            return 2;
        }
    }
    if (!c.batches)
    {
        c.batches = c.smoke ? 8 : 96;
    }
    if ((c.writers != 1 && c.writers != 2 && c.writers != 4 && c.writers != 8)
        || ((c.fair || c.adaptive) && c.writers < 2)
        || (c.smoke ? c.batches < 6 || c.batches > 16 : c.batches < 34 || c.batches > 256))
    {
        std::cerr << usage;
        return 2;
    }
    run(c);
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
