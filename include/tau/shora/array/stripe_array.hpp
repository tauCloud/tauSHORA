#pragma once
#include <tau/shora/array/band_allocator.hpp>
#include <tau/shora/base/config.hpp>
#include <tau/shora/base/ranked_mutex.hpp>
#include <tau/shora/device/zoned_device.hpp>
#include <tau/shora/meta/checkpoint_store.hpp>
#include <tau/shora/meta/journal.hpp>
#include <tau/shora/meta/journal_replay.hpp>
#include <tau/shora/meta/paged_index.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <shared_mutex>

namespace tau::shora
{
// on_commit reads every stripe back right after writing it; on_read checks the stripe CRCs on every
// read instead (RFC 0023 5.5).
enum class stripe_verification
{
    on_commit,
    on_read
};

// The default for all layouts is on_read; the D8 build keeps the readback (5.5).
inline constexpr stripe_verification default_stripe_verification =
    per_request_durability ? stripe_verification::on_commit : stripe_verification::on_read;

// Queue-owner hint for a single prepared batch. Reset with every batch.
// Entries count prospective cache misses, never outstanding I/O or reservations.
struct stripe_read_batch
{
    // raid_config::validate accepts up to ten members.
    std::array<std::uint32_t, 10> planned{};
};

struct stripe_zone_report
{
    std::uint64_t generation = 0;
    std::uint64_t start = 0, length = 0, capacity = 0, wp = 0;
    zone_state state = zone_state::empty;
    std::uint32_t logical = 0;
};

// Absolute targets, including any additional pool zones the owner needs.
struct stripe_volume_growth
{
    std::uint32_t pool_zones = 0, target_pool_zones = 0;
    std::uint32_t volume_zones = 0, target_volume_zones = 0;
    std::uint32_t metadata_pages = 0, target_metadata_pages = 0;
    std::uint64_t capacity_bytes = 0, target_capacity_bytes = 0;

    bool changed() const
    {
        return volume_zones != target_volume_zones || metadata_pages != target_metadata_pages;
    }

    bool operator==(const stripe_volume_growth&) const = default;
};

struct stripe_group_info
{
    raid_config config;
    std::vector<std::string> members;
};

struct stripe_replacement
{
    std::shared_ptr<storage_device> metadata;
    std::shared_ptr<zoned_device> data;
};

struct stripe_rebuild
{
    std::uint64_t epoch = 0;
    std::map<std::uint32_t, std::string> targets;
    byte_buffer done;
    std::uint32_t zone = 0, member = 0;
    std::uint64_t copied_bytes = 0; // Progress hint; never substitutes for readback.
    bool paused = false;
};
enum class stripe_maintenance_kind : std::uint8_t
{
    scrub,
    rebalance
};

struct stripe_maintenance
{
    stripe_maintenance_kind kind = stripe_maintenance_kind::scrub;
    std::uint64_t epoch = 0;
    std::uint32_t zone = 0; // Earlier logical zones completed durably.
    bool paused = false;
    std::uint32_t repair_kib_per_second = 0; // Per member. Zero for a reporting scrub or rebalance.
};

// Array limits (RFC 0023 7.3). Creation records the journal entries in the native checkpoint; an
// assembly takes the rest from the options it is opened with.
struct array_options
{
    // Per-member journal region, a multiple of 1 MiB. 0 picks clamp(free auxiliary / 4, 4 MiB, 1 GiB),
    // the free auxiliary space being what follows the checksum arena (3.2).
    std::uint64_t journal_bytes = 0;
    // Largest journal group: a multiple of 4 KiB in [4 KiB, journal_bytes / 4].
    std::uint32_t group_max_bytes = 1_MiB;
    // Index overlay limit in pages. Creation lowers it to the size of the checksum tree and reserves
    // that many extra pages in the checksum arena for deferred publication (4.7.2).
    std::uint32_t dirty_page_limit = paged_index::default_dirty_page_limit;
    // Ring chunks journal recovery retains for the merge and apply (4.6 step 3).
    std::size_t journal_cache_bytes = journal_recovery_cache_bytes;
    // Assembly only. When the journal proves that an acknowledged transaction is missing, assemble
    // read-only with the state before the gap instead of failing with errc::corrupt (4.6 step 3).
    bool accept_journal_loss = false;
    // tick() commits once some completed request has waited this long for a commit (4.4, 7.3).
    std::chrono::milliseconds commit_interval{5000};
    // The queues the journal barrier, the journal's FUA writes and every member zone operation go
    // through (7, S1-9, S1-11). Null keeps the store's engine, backend::automatic unless the store was
    // given one.
    std::shared_ptr<io::engine> io;
    // Execution mode (7.4). 0 is inline mode: callers run the commits themselves (FLUSH, FUA, reset,
    // finish, tick()). Any other value starts one commit thread per writable array, which also runs the
    // spontaneous commits (commit_soft_bytes, commit_interval); the io engine owns the issuer threads.
    std::uint32_t threads = 0;
    // Threaded mode: a commit starts once this much journal state is pending (4.4).
    std::uint64_t commit_soft_bytes = 256_KiB;
    // Admission budgets (5.2 step 1, 7.3, S1-12a); a request waits for them before it takes L4 (R6).
    // Member writes in flight per member (each piece of a member run takes one), and the memory the writes
    // in flight hold: their member runs, parity included, and tails.
    std::uint32_t queue_depth = 32;
    std::uint64_t writeback_bytes = 256_MiB;
    // Staging (5.2 step 3, S1-12b): a write that is not FUA and changes no index completes once its stripes
    // are appended to its zone's open batch in RAM. A batch is written when it reaches this size, when a
    // FLUSH or FUA forces it, when its zone fills or drains, or under writeback_bytes pressure. 0 picks
    // up to 16 MiB per data member when all adapters support larger queued runs (one quarter of the
    // physical write-back budget), otherwise min(8 MiB x data members, writeback_bytes / 16).
    // `staging` false, writeback_bytes 0 and the D8 build
    // disable it: every write then completes once its member writes have (S1-12a tickets).
    std::uint64_t zone_batch_bytes = 0;
    bool staging = true;
    // A staged batch nothing else closes is written once it has waited this long (5.2 step 3), and once it
    // heads its zone's FIFO: by the commit thread within about two intervals, or in inline mode when tick()
    // runs. It counts as at least 1 ms (the commit thread checks at most once per interval) and at most 24
    // hours (so clock arithmetic never overflows).
    std::chrono::milliseconds staging_interval{50};
    // Pending journal state: beyond it, admission waits for a commit (inline mode runs it).
    std::uint64_t commit_hard_bytes = 4_MiB;
    // The read path (8, S1-15). Verified sealed shards use an LRU cache. Logged RAID10 file scans can
    // temporarily add up to 512 MiB to the ordinary stripe_cache_bytes budget
    // (less than one stripe unit disables it, and read-ahead with it). A stream read contiguously three times
    // in a row prefetches into it, in a window that starts at 2 stripes and doubles up to readahead_window
    // (at most half the cache); readahead_streams streams are tracked. A prefetch that would take the read
    // buffers in flight beyond read_inflight_bytes is dropped; a demand read never waits for that budget.
    std::uint64_t stripe_cache_bytes = 64_MiB;
    std::uint32_t readahead_streams = 16;
    std::uint64_t readahead_window = 8_MiB;
    std::uint64_t read_inflight_bytes = 64_MiB;
    // Per member. The background worker charges each run before copying it.
    std::uint32_t read_repair_kib_per_second = 16384;
    std::chrono::milliseconds read_failure_window{60000};
    // Tests only: called at named points of the lock split, on the thread that reaches them, so a test
    // can hold a thread there. "reclaim.claimed" (band; the band is pinned, no lock held),
    // "reclaim.finishing" (band; a full zone's band about to be pinned for its finish, no lock held),
    // "barrier.flushed" (after the barrier's flushes, before the FUA writes; the commit lock held),
    // "commit.fits" (returning true makes the captured transaction not fit, so a checkpoint
    // supersedes it; L4 not held), "ticket.written" (zone; a write's member writes completed, before
    // it may be installed; no lock held), "jobs.drained" (a job or administration closed admission and
    // drained the requests; L3d held), "admission.woken" (a request waiting for admission woke; no lock
    // held), "remap.copied" (zone; the remap job wrote a quantum to its spare; only L3d held). The return
    // value matters only at "commit.fits" and "checkpoint.near" (simulate
    // soft ring pressure at a scheduled durability boundary).
    // "read.issued" (zone; a read took its snapshot and pinned its band, no lock held, before its member I/O).
    // "read.join" (zone; a hint joins a leader before native admission, with no locks held).
    // "index.scan_pair" (first key; before a full tree scan probes a pair, no array or index locks held).
    std::function<bool(const char* point, std::uint64_t value)> test_hook;
    // Optional per-index target for disjoint COW extents at an existing
    // commit boundary. Zero keeps the page and journal limits alone.
    std::uint32_t checkpoint_run_target = 0;
    // Optional per-index target for nonempty overlay pages at the same
    // boundary. This affects scheduling only, never the on-disk reserve.
    std::uint32_t checkpoint_page_target = 0;
    // B1 quarantine for leased batch releases. Finite limits require the
    // paced policy and physically full bands across the entire group.
    // Zero reclaims inline. Positive bounds queued plus executing physical bands.
    std::uint32_t deferred_reset_limit = 0;

    // Coalesce releases and protect foreground headroom during evacuation.
    // Prefer journal publication over starting new retirement I/O.
    bool schedule_reclamation = false;

    // Give the first foreground writes a bounded head start when there is
    // spare queue capacity. A drain or allocation waiter overrides the delay.
    bool pace_resets = false;

    struct reset_event
    {
        std::uint64_t ticket = 0, band = 0, queued_ns = 0, service_ns = 0;
        // The service interval is shared by all tickets of this group.
        std::uint64_t first_ticket = 0, group_size = 1;
        std::chrono::steady_clock::time_point started{};
    };

    // Optional diagnostic sink on the reset worker. Do not block or reenter the array.
    std::function<void(reset_event)> reset_observer;

    // Optional data-barrier diagnostic. Called on the commit path after
    // completion with slot, queue ns and service ns. Do not block or reenter.
    std::function<void(std::size_t, std::uint64_t, std::uint64_t)> data_flush_observer;
    // Same constraints. Only adapters with phase instrumentation populate the fields.
    std::function<void(std::size_t, const flush_sample&)> data_flush_phases;

    // Optional disposable RAID journal-patch staging (RFC 0040). Dedicated, writable,
    // 4 KiB aligned scratch, never consulted on recovery. Reuses staging_interval.
    // Independent of the RAM member-run batches and of any filesystem cache.
    std::shared_ptr<storage_device> stripe_stage;

    // Creation only. Assembly always reads the certified version from the members.
    std::uint32_t format_version = 8;

    // Volatile decoded pages per tree, starting with the recovery walk. Only
    // the native checksum tree and this exact optional user index get the
    // configured budget. Other trees retain their 64-page default.
    std::size_t index_cache_pages = 64;
    std::string index_cache_id;

    // Use the nearest last issued read end to break idle RAID10 ties on
    // isolated sealed shards. This is volatile scheduling state only.
    bool nearby_mirror_reads = false;

    // Check checkpoint history and journal copies before the first
    // replay, including before writable recovery can retire a group.
    bool require_clean_history = false;

    // Opt-in native v9 RAID6 tracking of reordered whole-stripe reads.
    // Uses the existing stream table and read-ahead budgets.
    bool join_raid6_reads = false;

    // Optional reuse of a verified full-shard point hint. Keep it at
    // lowest priority after use to limit interference with hot shards.
    bool retain_read_hints = false;

    // A consumer may ask for a whole shard to verify just one page.
    // Keep the shards of short verification reads for reuse.
    bool retain_single_shards = false;
};

struct durability_wait_stats
{
    std::uint64_t count = 0;
    std::uint64_t total_ns = 0;
    std::uint64_t max_ns = 0;
};

// Counters of the lock split (RFC 0023 6, S1-11), cumulative over the array's life.
struct stripe_concurrency_stats
{
    std::uint64_t full_checkpoints = 0;
    std::uint64_t checkpoint_ns = 0, last_checkpoint_ns = 0, max_checkpoint_ns = 0;
    checkpoint_store::commit_times last_commit;
    std::uint64_t last_capture_ns = 0, last_barrier_ns = 0, last_publish_unix_ns = 0;
    std::uint64_t last_checkpoint_runs = 0, max_checkpoint_runs = 0;
    // Disjoint journal stages. Checkpoint flush is a subset of checkpoint_ns.
    std::uint64_t journal_prepare_ns = 0, journal_flush_ns = 0, journal_fua_ns = 0, checkpoint_flush_ns = 0;
    std::uint64_t inline_resets = 0, inline_reset_ns = 0;
    std::uint64_t resets_queued = 0, resets_done = 0, resets_failed = 0, reset_peak = 0;
    std::uint64_t reset_groups = 0, reset_yields = 0, reserve_limits = 0, early_checkpoints = 0;
    std::uint64_t reset_graces = 0, reset_urgent = 0, reset_delay_ns = 0;
    std::uint64_t reset_service_ns = 0, reset_waits = 0, reset_wait_ns = 0;
    std::uint64_t journal_transactions = 0;
    std::uint64_t journal_groups = 0; // logical groups, independent of replica count
    // Successful waits for a durability target. Clean FLUSHes and zone management do not wait here.
    durability_wait_stats flush_waits;
    durability_wait_stats fua_waits;
    std::uint64_t admissions = 0; // foreground requests admitted: writes, appends, zone operations, index changes
    // Of those, admitted while a captured transaction was being committed: capture and commit overlap
    // foreground admissions (the S1-11 acceptance counter).
    std::uint64_t overlapped = 0;
    std::uint64_t captures = 0;       // journal transactions captured under L4
    std::uint64_t thread_commits = 0; // commit rounds the commit thread ran
    // S1-12a: writes admitted while an earlier write of their zone was still in flight, and requests
    // that waited for an admission budget.
    std::uint64_t pipelined = 0;
    std::uint64_t budget_waits = 0;
    // Installations that found an index page cold and released their locks to read it (R4): the
    // prefetch at admission missed it.
    std::uint64_t cold_retries = 0;
    std::uint64_t inline_tails = 0; // indexed writes installed at admission without a member run
    // S1-12b: requests completed into staging, batches written, and of those the ones a FLUSH or FUA
    // forced. A FLUSH round forces the batches tagged at or below its target, waits for them, then
    // captures (4.4); `flush_rounds` is the most rounds one FLUSH took, and `flush_zone_rounds` the most
    // rounds in which one zone had such a batch, which the RFC bounds by 2.
    std::uint64_t staged = 0;
    std::uint64_t batches = 0;
    std::uint64_t forced = 0;
    std::uint64_t flush_rounds = 0;
    std::uint64_t flush_zone_rounds = 0;
    // Batches the staging timer wrote, and the most member writes (per member) issued and not yet ended at
    // once, which queue_depth bounds (7.3) unless one request is larger than the whole budget.
    std::uint64_t timed = 0;
    std::uint64_t peak_member_writes = 0;
    // S1-13: zone remaps the job installed (5.4), and requests that waited for one (the first write to a zone
    // waiting for its recovery remap boosts it to the front of the job).
    std::uint64_t remaps = 0;
    std::uint64_t remap_waits = 0;
    // RFC 0040. Logical patch bytes staged and bytes going straight into sealed
    // stripes. Occupancy counts 4 KiB slots including padding and in-flight captures.
    std::uint64_t stripe_staged_bytes = 0, stripe_bypass_bytes = 0;
    std::uint64_t stripe_stage_used_bytes = 0, stripe_stage_peak_bytes = 0;
    std::uint64_t stripe_stage_reads = 0, stripe_stage_writes = 0;
    std::uint64_t stripe_stage_errors = 0, stripe_stage_corrupt = 0, stripe_stage_busy = 0;
    std::uint64_t stripe_pressure_drains = 0, stripe_timed_drains = 0;
};

struct member_repair_stats
{
    std::uint64_t findings = 0, queued = 0, repaired = 0, dropped = 0, unrepairable = 0;
    bool failing = false;
};

struct fragment_stats
{
    enum result : std::uint8_t
    {
        filled,
        clean,
        cancelled,
        changed,
        metadata,
        addresses,
        budget,
        inflight,
        error,
        count
    };

    std::array<std::uint64_t, count> outcomes{};
    std::uint64_t started = 0, metadata_pages = 0, metadata_splits = 0, address_splits = 0, budget_splits = 0;
};

// Counters of the read path (RFC 0023 8, S1-15). Member slots are in roster order.
struct stripe_read_stats
{
    std::uint64_t member_reads = 0;     // member read requests issued, read-ahead included
    std::uint64_t cache_hits = 0;       // shards served from the stripe cache
    std::uint64_t prefetched = 0;       // shards read ahead into the cache
    std::uint64_t prefetch_dropped = 0; // read-ahead windows dropped over read_inflight_bytes
    std::uint64_t degraded =
        0;                     // stripes decoded with parity or the other copy after a CRC mismatch or a missing member
    std::uint64_t retries = 0; // zone reads redone after a racing reset or band change (6.2)
    std::uint64_t cached_bytes = 0;                              // what the stripe cache holds now
    std::uint64_t member_read_bytes = 0;                         // same requests as member_reads
    std::uint64_t inflight_bytes = 0;                            // outstanding demand and speculative read buffers
    std::uint64_t scan_refills = 0, overlapping_refills = 0;     // queued pairs, those issued during another pair
    std::uint64_t fragment_windows = 0, fragment_peak_bytes = 0; // logged file windows and peak shard payload
    std::uint64_t guarded_reads = 0;                             // logged requests that gave up on unlocked I/O
    fragment_stats fragments{};
    std::array<member_repair_stats, 10> repairs{};
    std::uint32_t repair_depth = 0, repair_kib_per_second = 0;
};

// The asynchronous array API (RFC 0023 7.5, S1-12a).
enum class volume_op : std::uint8_t
{
    read,
    write,
    append,
    write_zeroes, // not supported yet: completes with errc::unsupported
    flush,
    open,
    close,
    finish,
    reset
};

// Caller-owned from submit() until it completes; `completed` is set, then `done` runs (if set), on the
// submitting thread. LBAs are the view's: a volume's own, or the array's for a view of the whole array.
struct volume_request
{
    volume_op op = volume_op::read;
    bool fua = false;
    std::uint64_t lba = 0;        // any LBA of the zone for append, open, close, finish and reset
    std::uint32_t blocks = 0;     // read: into `data`, which holds at least that many
    std::span<std::uint8_t> data; // write and append: the bytes; only read
    std::uint64_t result_lba = 0; // where a write or append went
    status result{};
    void (*done)(volume_request&) noexcept = nullptr;
    void* context = nullptr;
    bool completed = false;
};

class stripe_array;

// A writer's view of one volume, or of the whole array, holding its lease (7.5). Writes and appends are
// pipelined: submit() admits them, writes their stripes to the members and returns, and they complete
// in zone order once their member writes have (tickets, 5.2). Reads, FLUSH and zone operations complete
// within submit(). Completions are delivered to the submitting thread when it calls poll() or run().
class volume_view
{
public:
    volume_view(const volume_view&) = delete;
    volume_view& operator=(const volume_view&) = delete;
    volume_view(volume_view&&) = delete;
    volume_view& operator=(volume_view&&) = delete;
    // Completes the calling thread's requests first.
    ~volume_view();
    // Waits only for the admission budgets (R6), progressing the caller's own requests meanwhile.
    void submit(volume_request& r);
    status run(volume_request& r);
    // Completes the calling thread's finished requests of the array and runs their `done`; with `wait`,
    // waits for progress first. False when the thread has nothing in flight on the array.
    bool poll(bool wait);

private:
    friend class stripe_array;
    volume_view(stripe_array& array, std::string id, std::shared_ptr<void> lease);
    // The array zone of view LBA `lba`, and the view LBA its zone starts at.
    std::pair<std::uint32_t, std::uint64_t> zone_of(std::uint64_t lba) const;

    stripe_array& array_;
    std::string id_;
    std::shared_ptr<void> lease_;
};

// The journal descriptor of the durable native checkpoint (RFC 0023 3.3), as v8 stores it.
struct stripe_journal_layout
{
    std::uint64_t region_offset = 0; // auxiliary-relative, 1 MiB aligned
    std::uint64_t region_bytes = 0;  // per member, a multiple of 1 MiB
    std::uint8_t replicas = 0;       // parity() + 1; 2 for RAID10 mirror pairs
    std::uint64_t epoch = 0;         // store sequence of the checkpoint that started the epoch
    std::uint64_t next_lsn = 1;      // first LSN of the epoch
    std::uint64_t membership = 0;    // membership epoch the epoch's rings are written under
    std::uint32_t group_max_bytes = 0;
    std::uint32_t dirty_page_limit = 0;
    std::uint32_t logical_max_open = 0;   // advertised and, from S1-7b, enforced at admission
    std::uint32_t logical_max_active = 0; // likewise; never 0
    std::uint32_t reserved_spares = 0;    // spare bands withheld from foreground allocation (S1-7b)
};

// Logical zone limits a native array enforces at admission (RFC 0023 3.3).
struct stripe_zone_limits
{
    std::uint32_t max_open = 0, max_active = 0, reserved_spares = 0;
};

// Worst-case certified payload, including enrollment on redundant layouts,
// and the separate capacity of a format 9 page arena.
// This is a capacity check only. Replacement also requires suitable members and zone resources.
struct stripe_checkpoint_budget
{
    static constexpr auto limit_bytes = checkpoint_store::max_payload;
    std::uint64_t required_bytes = 0, replacement_bytes = 0;
    std::uint64_t map_required_bytes = 0, map_limit_bytes = 0;

    bool fits() const
    {
        return required_bytes <= limit_bytes && map_required_bytes <= map_limit_bytes;
    }
};

// S5 offline physical audit (RFC 0043). Errors count the initial pass. A
// successful repair preserves those counts and sets verified after reassembly.
struct native_media_audit
{
    std::uint64_t zones = 0, stripes = 0, map_pages = 0, index_pages = 0, tails = 0;
    std::uint64_t checkpoint_errors = 0, journal_errors = 0, replica_errors = 0, shard_errors = 0;
    std::uint64_t pointer_errors = 0, missing_members = 0, uncorrectable = 0;
    std::uint64_t repaired_replicas = 0, repaired_zones = 0;
    bool complete = false, verified = false;

    bool clean() const
    {
        return complete && !uncorrectable && !missing_members
               && (verified
                   || (!checkpoint_errors && !journal_errors && !replica_errors && !shard_errors && !pointer_errors));
    }
};

// Physical full stripes plus replicated HDD partial tails. RFCs 0003/0004; native format v8 (RFC 0023 3).
//
// Durability (RFC 0023 2.1, 2.2, docs/durability.md): a write or append completes once its stripes are
// staged in RAM (S1-12b) or written to the members' volatile caches, and its tail is in RAM. flush() and
// a FUA write make every request completed before them durable through a journal commit. Reset, finish
// and administration commit before they complete; open and close are volatile. A failed mutation poisons
// the array: every later request, flush included, fails with errc::io until reassembly. The destructor
// issues no I/O and loses the unflushed state, as a power cut would; close() is the clean shutdown.
// The D8 build (per_request_durability) makes every write FUA.
class stripe_array
{
public:
    // Maximum fresh nodes across all v9 overlays. Capture and replay can
    // temporarily retain the preceding generation as well (J7).
    static constexpr std::uint32_t v9_overlay_pages = 16384;

    // Start an offline repairing scrub before writable recovery folds
    // the journal. The first job checkpoint also starts the new epoch.
    static void start_repair(
        checkpoint_store store,
        std::vector<std::shared_ptr<zoned_device>> devices,
        std::uint32_t kib_per_second
    );

    // Assemble without ordinary writable recovery. No repair write before
    // preflight. An invalid root, journal loss or unavailable source can throw.
    static native_media_audit audit_media(
        checkpoint_store store,
        std::vector<std::shared_ptr<zoned_device>> devices,
        bool repair = false
    );

    stripe_array(
        checkpoint_store store,
        std::vector<std::shared_ptr<zoned_device>> devices,
        std::uint32_t logical_zones,
        std::uint32_t stripe_unit = 4096,
        bool rotate = false,
        array_options options = {}
    );
    // Assembles a v8 or v9 array. Native checkpoints v5-v7 are errc::unsupported: recreate the array (D3).
    stripe_array(
        checkpoint_store store,
        std::vector<std::shared_ptr<zoned_device>> devices,
        array_options options = {}
    );
    stripe_array(const stripe_array&) = delete;
    stripe_array& operator=(const stripe_array&) = delete;
    stripe_array(stripe_array&&) = delete;
    stripe_array& operator=(stripe_array&&) = delete;
    ~stripe_array();

    std::uint32_t format_version() const
    {
        return format_version_;
    }

    // Geometry ceiling including the format's minimum spare bands. Publication
    // also requires enough metadata space for the configured volumes and jobs.
    std::uint32_t logical_zone_limit() const;
    // Conventional prefix reserved per member including the checkpoint store.
    std::uint64_t metadata_bytes() const;
    // The creation defaults of 3.3, scaled down for small geometries: with h(x) = min(3, x / 4), a
    // device limit x gives x - h(x) open and x - max(1, h(x)) active zones, an unlimited device 128 of
    // each, and min(2, physical - logical) reserved spares.
    static stripe_zone_limits default_zone_limits(
        const physical_geometry& geometry,
        std::uint32_t physical_zones,
        std::uint32_t logical_zones
    );
    std::vector<stripe_zone_report> report_zones() const;
    byte_buffer read(std::uint64_t lba, std::uint32_t blocks) const;
    // A FUA write is durable, with every request completed before it, when it returns.
    void write(std::uint64_t lba, std::span<const std::uint8_t> bytes, bool fua = false);
    std::uint64_t append(std::uint32_t zone, std::span<const std::uint8_t> bytes, bool fua = false);
    void manage(std::uint32_t index, zone_op operation);
    // FLUSH (2.1): every request completed before the call is durable when it returns. Issues nothing
    // when nothing is pending; otherwise one flush per written data flush domain and one journal
    // transaction (or a checkpoint when the rings or an overlay need one, 4.5).
    void flush();
    // The spontaneous commit (4.4): commits when some completed request has waited
    // array_options::commit_interval. Inline mode has no commit thread, so the owner calls it.
    void tick();
    // The clean shutdown (7.4): commits and checkpoints whatever the durable checkpoint does not hold
    // yet; the array then refuses mutations. Without it, destruction loses the unflushed state.
    void close();
    // Writes a checkpoint now (4.5): the journal folds into it and a new epoch starts.
    void checkpoint();
    stripe_concurrency_stats concurrency_stats() const;
    io::queue_counts queues_created();
    stripe_read_stats read_stats() const;
    static constexpr std::size_t repair_queue_limit = 16;
    static constexpr std::size_t read_failure_limit = 8;
    // Inline executors call tick() or offer a single idle turn directly.
    bool read_repair_pending() const;
    void step_read_repair();
    void clear_failing(std::uint32_t member);
    // Commits first (a FLUSH), so it checks durable state only (4.7.4).
    // Strict callers still get an exception after the pass.
    void scrub();
    scrub_report scrub_media();
    scrub_report maintenance_report() const;
    void repair_zone(std::uint32_t index);
    void begin_maintenance(stripe_maintenance_kind kind, std::uint32_t repair_kib_per_second = 0);
    // Wait outside the array and filesystem locks. A step before this expires does no copy I/O.
    std::chrono::nanoseconds maintenance_delay() const;
    bool step_maintenance(std::size_t max_bytes = 1_MiB);
    void pause_maintenance(bool paused);
    void cancel_maintenance();
    std::optional<stripe_maintenance> maintenance_status() const;
    void create_volume(const std::string& id, std::uint32_t count);
    // Atomically claim an otherwise empty group (used by pool bootstrap).
    void initialize_volumes(const std::map<std::string, std::uint32_t>& volumes);
    void grow_pool(std::uint32_t count);
    void grow_volume(const std::string& id, std::uint32_t count);
    stripe_zone_report report_volume_zone(const std::string& id, std::uint64_t zone) const;
    std::vector<stripe_zone_report> report_volume(const std::string& id) const;
    std::vector<std::string> volume_ids() const;
    // Exclusive in-process view. Mutations of its zones require this capability;
    // releasing it permits another view to recover the volume's current state.
    std::shared_ptr<void> acquire_volume(const std::string& id);
    // The asynchronous API (7.5) for volume `id`, whose lease the view holds, or for the whole array when
    // `id` is empty (array LBAs, no lease).
    std::unique_ptr<volume_view> open_view(const std::string& id = {});
    byte_buffer read_volume(const std::string& id, std::uint64_t lba, std::uint32_t blocks) const;

    struct index_update
    {
        std::string id;
        std::span<const paged_index::index_change> changes;
        byte_buffer context;
        // One leased, contiguous write with data-only prefix tickets.
        // The final ticket alone publishes this update in zone FIFO order.
        bool pipeline = false;
        // Allow one still-open member band for contiguous, leased v9 tickets.
        bool defer_band_close = false;
        // A preflighted extent edit for one contiguous append window.
        // Allow a single ticket when its checksums and member runs fit.
        bool append_group = false;
        // One preflighted Format 3 staging pack, never an ordinary small write.
        // Relax only the minimum payload for an otherwise eligible deferred CLOSE.
        bool packed_writeback = false;
        // A barrier follows this drain. Use the normal RAM journal patch
        // instead of writing scratch just to read it back at capture.
        bool ram_tail = false;
    };

    void write_volume(
        const std::string& id,
        std::uint64_t lba,
        std::span<const std::uint8_t> bytes,
        const std::shared_ptr<void>& lease = {},
        const index_update* update = nullptr,
        stripe_verification verification = default_stripe_verification,
        bool fua = false
    );
    std::uint64_t append_volume(
        const std::string& id,
        std::uint32_t index,
        std::span<const std::uint8_t> bytes,
        const std::shared_ptr<void>& lease = {},
        bool fua = false
    );
    void manage_volume(
        const std::string& id,
        std::uint32_t index,
        zone_op operation,
        const std::shared_ptr<void>& lease = {}
    );
    // Drain, publish all releases with any pending index changes, then reclaim.
    // Returns time spent in the shared durability barrier (excluding reclamation).
    std::chrono::microseconds reset_volume_zones(
        const std::string& id,
        std::span<const std::uint32_t> indexes,
        const std::shared_ptr<void>& lease
    );
    // Wait for already queued physical releases, surfacing worker failure.
    // Logical durability (FLUSH) never needs a successful physical reset.
    void drain_resets();
    // Soft budget of new physical bands for one collection pass.
    std::size_t gc_band_budget(std::size_t limit) const;
    // CMR index arenas share the native checkpoint and its writer lease.
    void create_index(
        const std::string& owner,
        const std::string& id,
        std::uint64_t limit,
        std::uint32_t pages,
        const std::shared_ptr<void>& lease
    );
    void grow_index(
        const std::string& owner,
        const std::string& id,
        std::uint64_t limit,
        std::uint32_t pages,
        const std::shared_ptr<void>& lease
    );
    bool prepare_index_step();
    bool has_index(const std::string& id) const;
    bool index_writable(const std::string& id) const;
    std::optional<paged_index::index_payload> index_get(const std::string& id, std::uint64_t key) const;
    std::optional<paged_index::index_pair> index_get_pair(const std::string& id, std::uint64_t first) const;
    byte_buffer index_context(const std::string& id) const;
    paged_index::statistics index_stats(const std::string& id) const;
    void set_index_cache_pages(const std::string& id, std::size_t pages);
    std::optional<paged_index::statistics> checksum_stats() const;
    std::uint64_t index_limit(const std::string& id) const;
    // Completes in RAM like a write; the next commit carries it (S1-7e, S1-8a).
    void index_apply(
        const std::string& owner,
        const std::string& id,
        std::span<const paged_index::index_change> changes,
        const std::optional<byte_buffer>& context,
        const std::shared_ptr<void>& lease
    );
    bool writable() const;

    // A failed mutation or commit poisoned the array: every request fails with errc::io until reassembly
    // (2.7). Any thread may ask; a frontend fails its device on it (S1-16).
    bool poisoned() const noexcept
    {
        return poisoned_;
    }

    // A mounted owner can require that no other view is active across
    // roster enrollment. Offline callers need no volume token.
    void begin_replacement(
        const std::map<std::uint32_t, stripe_replacement>& replacements,
        const std::shared_ptr<void>& sole_lease = {}
    );
    std::uint32_t logical_zone_count() const;
    // One stripe-work quantum, including incremental verification. Zoned data
    // I/O <= (members + 2) * max_bytes; tails/checkpoints have separate bounds.
    bool step_rebuild(std::size_t max_bytes = 1_MiB);
    // The recovery remap job (5.4, S1-13): zones whose members' pointers do not match their band after a
    // crash (stripes submitted but not committed) are copied to a spare band, one zone at a time, in quanta of
    // rebuild's budget (max_bytes per member), with reads served from the old band meanwhile. The commit
    // thread runs it in threaded mode, tick() in inline mode; the first write to such a zone waits for it,
    // boosted. One quantum here; true when no zone waits for a remap.
    bool step_remap(std::size_t max_bytes = 1_MiB);
    // Zones waiting for the job; a zone it failed to copy is not counted (its writes fail until a reset).
    std::uint32_t pending_remaps() const;
    std::vector<std::uint32_t> remap_zones() const;
    void pause_rebuild(bool paused);
    std::optional<stripe_rebuild> rebuild_status() const;
    bool redundancy_restored() const;
    // The number of durable commits: checkpoints (including the recovery checkpoint of a writable
    // assembly), maintenance, replacement and rebuild publications, and journal transactions. A
    // request may commit more than once (a remap commits before the write). Only differences within
    // one object are meaningful.
    std::uint64_t checkpoint_sequence() const;
    // True when assembly accepted a proven journal loss (array_options::accept_journal_loss): the
    // array is read-only and holds the state before the missing transaction.
    bool journal_loss() const;
    stripe_journal_layout journal_layout() const;
    // Includes replayed index contexts and outstanding reservations. Safe on a read-only assembly.
    stripe_checkpoint_budget checkpoint_budget() const;
    // Bytes reserved immediately after the journal on each v9 member.
    static std::uint64_t map_region_size(std::uint32_t physical_zones);
    // How often this object allocated or copied its whole zone table: once at creation or assembly,
    // and once per growth. Requests and jobs mutate the table in place (S1-7b).
    std::uint64_t zone_table_copies() const;
    // The physical band of every logical zone, UINT32_MAX for none; on a read-only assembly, the bands
    // of the durable state (checkpoint plus replayed journal). For B1 audits.
    std::vector<std::uint32_t> zone_bands() const;
    // Physical ordering hints for complete, read-only offline verification.
    std::vector<std::uint32_t> offline_volume_bands(const std::string& id) const;

    std::uint32_t block_size() const
    {
        return geometry_.block_size;
    }

    stripe_group_info group_info() const;
    // Prepared reads are valid while the owning export holds its volume lease
    // and excludes mutations until the batch completes.
    std::function<byte_buffer()> prepare_stripe_read(
        const std::string& id,
        std::uint64_t lba,
        std::uint32_t sectors,
        stripe_read_batch* batch = nullptr
    ) const;
    std::uint64_t stripe_bytes() const;
    static std::size_t indexed_write_limit(std::uint64_t stripe_bytes);
    std::size_t stripe_io_limit() const;
    std::size_t stripe_write_limit(stripe_verification verification = default_stripe_verification) const;

    const std::string& identity() const
    {
        return store_.incarnation();
    }

private:
    friend class shora_fs;
    friend class write_log_fence;
    friend class logged_session;
    // Under the bound volume lease, while the only other operations
    // are reads. Retire before another checkpoint can reuse CoW pages.
    stripe_array(const stripe_array& source, const std::string& volume, const std::string& index);
    friend class native_migration;
    friend class storage_pool;
    friend class block_volume;
    friend class volume_view;
    using pair_scan = paged_index::pair_scan;
    using page_probe = paged_index::page_probe;
    std::shared_ptr<const void> begin_index_scan(const std::string& id, std::size_t pages) const;
    std::optional<paged_index::index_pair> scan_index_pair(
        const std::string& id,
        std::uint64_t first,
        pair_scan& scan
    ) const;
    // Format 3 supplies unique, in-range keys under its index lease.
    // Test only space after a hypothetical checkpoint. Nothing is held.
    bool index_batch_fits(const std::string& id, std::span<const paged_index::index_change> changes) const;
    std::function<byte_buffer()> record_read(
        const std::string& id,
        std::uint64_t lba,
        std::uint32_t sectors,
        bool verify_shard = false,
        stripe_read_batch* batch = nullptr
    ) const;
    static constexpr std::uint32_t no_band = UINT32_MAX;
    static_assert(no_band == band_allocator::no_owner, "a missing band pins and owns nothing");

    struct zone_mapping
    {
        std::uint32_t logical = 0; // Stable checksum key namespace, including remapped copies.
        std::size_t sealed = 0;    // Version 5 stores a count, never an in-memory checksum vector.
        std::uint64_t generation = 0;
        zone_state state = zone_state::empty;
        std::uint32_t band = no_band;
        // A retained snapshot or a scratch transfer requires an immutable
        // view. Only an unshared tail may grow under the zone lock.
        std::shared_ptr<byte_buffer> tail_value;

        const byte_buffer& tail() const
        {
            static const byte_buffer empty;
            return tail_value ? *tail_value : empty;
        }

        void replace_tail(byte_buffer bytes)
        {
            tail_value = bytes.empty() ? nullptr : std::make_shared<byte_buffer>(std::move(bytes));
        }

        std::uint64_t tail_version = 0;
        std::uint32_t tail_slot = no_band; // V9 assigns a record only at checkpoint.
    };
    // The read path's state (8, S1-15): the verified stripe cache, read-ahead streams, read budgets.
    struct scan_refill;
    struct read_state;
    std::shared_ptr<read_state> reads_;
    std::uint32_t read_member(const zone_mapping& zone, std::size_t stripe, std::uint32_t logical) const;
    // RAID10 (8): prefer lower live load, then the next contiguous sector.
    // For random prepared reads, break ties by the queue owner's batch hint
    // before using stripe parity. Never select a pending target over a usable copy.
    std::uint32_t read_copy(
        const zone_mapping& zone,
        std::size_t stripe,
        std::uint32_t shard,
        const stripe_read_batch* batch = nullptr,
        bool nearby = false
    ) const;
    checkpoint_store store_;
    std::vector<std::shared_ptr<zoned_device>> devices_;
    std::vector<std::shared_ptr<zoned_device>> all_devices_;
    std::map<std::string, std::shared_ptr<void>> leases_;
    std::optional<stripe_rebuild> rebuild_;

    // Verified scan progress is deliberately volatile: reopening rechecks media.
    struct rebuild_scan
    {
        enum class phase_kind
        {
            prefix,
            sources,
            copy,
            verify
        };
        std::uint32_t zone = 0, band = no_band, member = 0;
        std::uint64_t generation = 0;
        std::size_t stripes = 0, cursor = 0, prefix = 0;
        phase_kind phase = phase_kind::prefix;
    };

    std::optional<rebuild_scan> rebuild_scan_;
    std::optional<stripe_maintenance> maintenance_;
    scrub_report maintenance_report_{.complete = false, .findings = {}};

    // Scratch is never authoritative before the atomic mapping publication.
    // Restart discards this cursor and rechecks/recopies the unfinished zone.
    struct maintenance_scan
    {
        std::uint32_t zone = 0, band = no_band, scratch = no_band;
        std::uint64_t generation = 0;
        std::size_t stripes = 0, cursor = 0;
        bool verifying = false;
        std::size_t charged = 0;
        std::string last_scrubbed_index{};
        paged_index::scrub_cursor index_cursor{};
        scrub_report report{};
    };

    std::optional<maintenance_scan> maintenance_scan_;
    std::chrono::steady_clock::time_point repair_due_{};
    void start_maintenance(stripe_maintenance_kind kind, std::uint32_t rate, scrub_report initial);
    void pace_repair(std::uint32_t kib_per_second, std::size_t stripes);
    void abandon_repair(maintenance_scan& scan);
    void install_repair(std::uint32_t index, const maintenance_scan& scan);
    bool advance_maintenance(stripe_maintenance& job, std::size_t max_bytes, bool& blocked, bool background);
    void read_damage(const zone_mapping& source, std::size_t stripe, std::uint32_t members, bool lost = false) const;
    void copy_repair_run(const zone_mapping& source, maintenance_scan& scan, std::size_t end);
    physical_geometry geometry_;
    std::uint32_t physical_zones_ = 0, unit_ = 0;
    // Defined in stripe_internal.hpp (RFC 0023 5.1).
    struct stripe_spool;
    std::unique_ptr<stripe_spool> spool_; // outlives the zone patches
    struct zone_runtime;
    std::unique_ptr<zone_runtime[]> zones_;
    std::uint32_t zone_count_ = 0;
    std::uint64_t zone_table_copies_ = 0;
    // Locks L3d-L8 other than zones, bands and indexes, and what L8 guards (RFC 0023 6.1, S1-11).
    struct concurrency;
    std::unique_ptr<concurrency> sync_;
    class operation;         // a foreground request: admitted while jobs are not draining
    class exclusive_section; // administration and jobs: L3d, drain, L3e, L4 exclusive
    friend class operation;
    friend class exclusive_section;
    mutable band_allocator bands_; // mutable: a read pins the band it reads (B1)
    zone_mapping& mapping(std::uint32_t index);
    const zone_mapping& mapping(std::uint32_t index) const;
    // A tail-less copy of `zone` addressed at `band`, for reading or verifying a relocated copy.
    static zone_mapping band_view(const zone_mapping& zone, std::uint32_t band);
    void resize_zones(std::uint32_t count);
    void count_zones();
    // A write or append from admission to completion (5.1, 5.2, S1-12a); stripe_internal.hpp.
    struct write_ticket;
    // The calling thread's tickets, of any array, until it finishes them.
    static write_ticket*& own_tickets() noexcept;
    bool owns_tickets() const noexcept;
    // The admission budgets (7.3), before L4 (R6): array_options::queue_depth tickets, writeback_bytes of
    // write buffers and commit_hard_bytes of pending journal state. Progresses the caller's own tickets
    // while it waits.
    void reserve_budget(std::uint64_t bytes, std::uint32_t slots);
    std::size_t logged_write_limit() const;
    void configure_logged_index(const std::string& id);
    bool fold_logged_index(
        const std::string& id,
        const std::shared_ptr<void>& lease,
        std::shared_ptr<paged_index::dense_fold>& job,
        std::uint32_t pairs,
        const std::function<paged_index::index_pair(std::uint32_t)>& read,
        const byte_buffer& context,
        bool sliced
    );
    bool single_append_ticket(const index_update& update, std::size_t size) const;
    void release_budget(std::uint64_t bytes, std::uint32_t slots) noexcept;
    // Admits a write or append (5.2), submits its member writes and returns; its completion fills `owner`
    // with result_lba = `base` + the zone-relative LBA written. `relative` is UINT64_MAX to append. With
    // `finish`, the ticket's own completion makes it durable when FUA and reclaims a filled zone; the
    // synchronous wrappers do that themselves. Throws when it is not admitted.
    void submit_write(
        std::uint32_t index,
        std::uint64_t relative,
        std::span<const std::uint8_t> bytes,
        const std::shared_ptr<void>& lease,
        const index_update* update,
        stripe_verification verification,
        bool fua,
        std::uint64_t base,
        volume_request& owner,
        bool finish
    );
    // submit_write once; false, with nothing admitted, when the zone waits for its remap (await_remap).
    bool try_submit_write(
        std::uint32_t index,
        std::uint64_t relative,
        std::span<const std::uint8_t> bytes,
        const std::shared_ptr<void>& lease,
        const index_update* update,
        stripe_verification verification,
        bool fua,
        std::uint64_t base,
        volume_request& owner,
        bool finish
    );
    // Delivers the calling thread's completed member writes, installs what is ready in zone order and
    // finishes the thread's installed tickets; with `wait`, first waits until something of the thread's
    // can progress. False when the thread has no ticket on this array. No lock may be held.
    bool progress(bool wait);
    void handle_written(write_ticket& t);
    bool finish_own();
    // Installs, in zone order, the zone's tickets whose member writes completed (5.2 step 5).
    void install_ready(std::uint32_t index);
    // Staging (5.2 step 3): the batch size, 0 when staging is off.
    std::uint64_t batch_bytes() const;
    // Joins the calling thread's tickets and submits the ticket's member writes. Its zone's lock is held.
    void issue(write_ticket& t);
    // Closes the zone's staged batch and submits its member writes; the calling thread owns it from now
    // on. Its zone's lock is held.
    void submit_batch(write_ticket& b);
    // Submits every staged batch tagged at or below `target` (4.4 step 1). With `rounds`, which has an
    // entry per affected zone, counts each zone that holds any batch so tagged. Takes L4 shared and each zone's lock.
    // With `before`, only batches staged no later than it (the staging timer).
    void submit_staged(
        std::uint64_t target,
        std::map<std::uint32_t, std::uint8_t>* rounds,
        std::chrono::steady_clock::time_point before = std::chrono::steady_clock::time_point::max()
    );
    // The staging timer (5.2 step 3): writes the batches staged at least staging_interval ago and completes
    // them on the calling thread. No lock may be held.
    void write_stale();

    // array_options::staging_interval within [1 ms, 24 hours].
    std::chrono::milliseconds staging_interval() const
    {
        return std::clamp<std::chrono::milliseconds>(
            options_.staging_interval,
            std::chrono::milliseconds(1),
            std::chrono::hours(24)
        );
    }

    // Waits until no submitted batch of the zone is tagged at or below `target` (4.4 step 2). No lock held.
    void wait_batches(std::uint32_t index, std::uint64_t target);
    // A batch that never left its zone: its resources released, then freed (reset, unowned installation).
    void free_batch(write_ticket* b) noexcept;
    // require_live(), but on a poisoned array the calling thread's tickets end first (failed), so none is
    // left that nobody else can end. No lock may be held.
    void require_live_own();
    enum class staged : std::uint8_t
    {
        applied,
        full, // an overlay is full (J7): checkpoint and retry
        cold  // a resident change needs a page that is not cached: prefetch and retry
    };
    // The ticket's completion under L4 shared and its zone's lock.
    struct stage_transfer;
    staged install(
        write_ticket& t,
        deferred_source source,
        stage_transfer& transfer,
        std::span<const std::uint8_t> extension = {}
    );
    struct prefetch_set;
    // Under the ticket's zone lock: what prefetch() reads, copied.
    prefetch_set prefetch_keys(const write_ticket& t) const;
    void prefetch(const prefetch_set& keys) const;
    // The thread's ended tickets (a list through next_own), each with its result in `failure`: resources
    // released for all of them first, then `owner` completed and the ticket freed, one by one.
    void end_tickets(write_ticket* ended) noexcept;
    // After a cut: every ticket the thread owns on this array is failed and freed (its I/O is abandoned).
    void abandon_own() noexcept;
    // Waits, the zone held busy by the caller and no lock held, until no ticket of it is in flight. A
    // staged batch is submitted and waited for too, unless `keep_staged`: then it is left heading the FIFO.
    void drain_zone(std::uint32_t index, bool keep_staged = false);
    // Counts one completed request (4.4) and returns its completion number; the first after a commit
    // starts the commit timer. Takes L8.
    // A staged completion (`staged`) gives a capture nothing to record until its batch is installed.
    std::uint64_t complete(std::uint64_t journal_bytes = 0, bool staged = false);
    // The zone's L5 is held (or L4 exclusively). Without `completes` (a batch's installation, whose
    // requests completed when they were staged), no completion number is taken.
    std::uint64_t mark_dirty(std::uint32_t index, bool completes = true);
    // The capture cut's coverage (4.4): every completion up to it is represented in the zones' installed
    // state. L4 exclusive.
    std::uint64_t covered_cut(std::uint64_t cut) const;
    void set_state(std::uint32_t index, zone_state state);
    // Admission (5.2): the logical open and active caps for `index` going from `from` to `to`; on success
    // the counts move with it. Takes L8.
    void admit_state(zone_state from, zone_state to);
    // Waits, with the zone's lock, until the zone is not busy (5.2); `state` is released while waiting.
    void wait_idle(
        std::shared_lock<ranked_shared_mutex>& state,
        std::unique_lock<ranked_mutex>& zone,
        std::uint32_t index
    );
    void clear_busy(std::uint32_t index) noexcept;
    // The zone's installed fields, consistent under its lock; shares the immutable tail bytes.
    zone_mapping snapshot(std::uint32_t index) const;
    // What a read of zone bytes [from, from + length) sees (8, S1-12b): the installed stripes on the members,
    // and the completed bytes beyond them, tail and staged or in-flight stripes, copied from RAM.
    struct read_view;
    // With `pin`, the zone's band is pinned there under the zone's lock (L6 under L5), so a reset's release can
    // never let the band be reclaimed between the snapshot and the pin (B1, S1-15).
    read_view view(std::uint32_t index, std::uint64_t from, std::uint64_t length, band_pin* pin = nullptr) const;
    // The zone's report: its completed write pointer and state, staged requests included.
    stripe_zone_report report_zone(std::uint32_t index, std::uint64_t start) const;
    // True when the zone still has `zone`'s generation and band.
    bool unchanged(std::uint32_t index, const zone_mapping& zone) const;
    // Installs `band` as the zone's band; the old band stays durably owned until the next durable
    // commit, a journal transaction or a checkpoint (B1). L4 exclusive.
    void install_band(std::uint32_t index, std::uint32_t band, std::uint32_t from = band_allocator::no_owner);
    void drop_scratch();
    std::map<std::string, std::vector<std::uint32_t>> volumes_;

    struct index_state
    {
        std::string owner;
        std::uint64_t offset = 0;
        std::uint32_t pages = 0;
        byte_buffer root;
        std::unique_ptr<paged_index> tree;
        // The v2 root has fixed-width fields except for its context. L8 guards the live size
        // while an overlay is ahead of the checkpoint.
        std::size_t root_header = 0, live_root_bytes = 0;
        // Journal state (RFC 0023 4.4, S1-7e): the changes since the last capture, coalesced by key, and
        // the context that capture recorded; the next index_delta patches it. Changed under `stage`
        // (L7a) with L4 shared, captured under L4 exclusive (S1-11).
        std::map<std::uint64_t, std::optional<paged_index::index_payload>> pending;
        byte_buffer committed_context;
        bool dirty = false;
        std::unique_ptr<ranked_mutex> stage = std::make_unique<ranked_mutex>(lock_rank::index_stage);
    };

    std::map<std::string, index_state> indexes_;
    void configure_overlay_limits();

    std::uint32_t index_dirty_limit(const std::string& id) const
    {
        return index(id).tree->dirty_limit_;
    }
    struct root_reservation;
    stripe_checkpoint_budget checkpoint_budget_locked(std::uint32_t zones) const;
    void check_checkpoint_budget(std::uint32_t zones) const; // L4 and L8 held
    bool compact_tails_ = false, rotate_ = false;
    std::uint32_t format_version_ = 8;
    array_options options_;
    std::optional<std::size_t> logged_file_pages_;
    stripe_journal_layout journal_;
    std::atomic<std::uint64_t> journal_commits_{0}; // journal transactions this object committed
    // One past every LSN replay saw; the next checkpoint starts its epoch there (4.6 step 3).
    std::uint64_t replayed_lsn_end_ = 0;
    // Offline logged drains always certify a complete checkpoint.
    bool checkpoint_only_ = false;
    // The writer of the current epoch; null until this object's first durable checkpoint (J4).
    std::unique_ptr<journal> journal_writer_;
    bool journal_loss_ = false;
    std::atomic<bool> closed_{false};
    // The tree publishing its own root (membership repair); a checkpoint then must not capture it.
    const paged_index* publishing_ = nullptr;
    struct replay_sink_impl;
    journal_format::journal_descriptor journal_descriptor() const;
    journal_replay::replay_limits replay_limits() const;
    struct captured_zone;
    struct captured_index;
    // Commits the dirty zones and indexes as one journal transaction, or as a checkpoint when the rings
    // or an index overlay need one (4.4, 4.5). The commit lock is held and `state` holds L4 exclusively:
    // the capture takes only pointer swaps under it; then, unless `hold`, L4 is released (and stays
    // released) for the encoding, the barrier and the FUA writes. The barrier first flushes every data
    // flush domain written since the last one (J1).
    void commit_captured(std::unique_lock<ranked_shared_mutex>& state, bool hold);
    // Inline mode, or the commit thread: one commit round unless `target` is already durable. Takes the
    // commit lock and L4; a failure poisons the array.
    void commit_until(std::uint64_t target);
    // The FLUSH procedure (4.4): returns once completion `target` is durable. Each round forces the batches
    // tagged at or below `target` and waits for them, then a capture taken after that: inline mode commits
    // on the calling thread, threaded mode asks the commit thread and waits. No lock may be held.
    void wait_durable(std::uint64_t target, durability_wait_stats* waits = nullptr);
    // One capture taken from now on, unless `target` is durable already (a spontaneous commit: nothing is
    // forced). No lock may be held.
    void commit_round(std::uint64_t target);
    // A checkpoint for a foreground request that found an overlay full (J7): the commit lock and L4
    // exclusive, no drain. No lock may be held.
    void checkpoint_now();
    // The commit thread (7.4).
    void commit_loop();
    void stop_commit_thread() noexcept;
    void reset_loop() noexcept;
    void stop_resets() noexcept;
    void queue_resets(std::span<const std::uint32_t> bands);
    void wait_resets(std::uint64_t below);
    std::uint32_t allocate_band(std::uint32_t index);
    // array_options::test_hook, if set.
    bool test_point(const char* point, std::uint64_t value = 0) const;
    // Any failure after admission poisons the array (2.7): sets the flag under L8 and wakes every
    // waiter, so none misses it. No lock may be held but L4 or L5.
    void poison() noexcept;
    // Flushes each flush domain some member's data was written to since the last barrier, once.
    // `skip_metadata` leaves out the members whose data shares the metadata device's domain, which a
    // checkpoint flushes anyway.
    void data_barrier(bool skip_metadata);
    // Applies a change of an embedded index to its overlay and records it for the next commit, under the
    // index's staging lock; L4 is held. staged::full, with nothing changed, when the overlay is full (J7):
    // the caller releases its locks, checkpoints and retries; staged::cold likewise for a resident source.
    staged stage_index(
        index_state& item,
        std::span<const paged_index::index_change> changes,
        const std::optional<byte_buffer>& context,
        deferred_source source = deferred_source::request
    );
    // Some deferred index overlay should be checkpointed (4.5).
    bool overlay_due() const;
    // After a durable commit: no index has changes beyond it.
    void indexes_committed();
    static void add_index_deltas(journal_transaction& txn, std::vector<captured_index>& indexes);
    // 4.6 steps 2-5 into RAM; writes nothing (J8).
    void replay_journal(native_media_audit* report = nullptr);
    // J4: the checkpoint that starts a new epoch before a writable assembly accepts anything.
    void recovery_checkpoint();
    // Decode and replay again on a live object (J5c); refuses unrepresented completions (4.7.1).
    void recover();
    void create_journal_layout();
    void validate_journal() const;
    // Pages of a full checksum tree plus its copy-on-write reserve; `levels` receives its height.
    std::uint64_t checksum_tree_pages(unsigned* levels = nullptr) const;
    std::uint64_t metadata_end() const;
    std::uint32_t physical_slot(std::size_t stripe, std::uint32_t logical) const;
    std::vector<byte_buffer> physical_shards(std::size_t stripe, std::span<const std::uint8_t> bytes) const;
    static constexpr const char* checksum_index = "native/checksums";
    std::size_t stripe_count(const zone_mapping& zone) const;
    std::uint64_t checksum_limit() const;
    std::uint32_t checksum_slots() const;
    std::uint64_t checksum_key(std::uint32_t zone, std::size_t stripe, std::uint32_t slot) const;
    bool checksum_ready() const;
    void create_checksum_index();
    std::vector<std::uint32_t> stripe_checksums(
        const zone_mapping& zone,
        std::size_t stripe,
        page_probe* probe = nullptr
    ) const;
    // staged::full when the checksum overlay is full (J7): a retry after a checkpoint reapplies the same
    // values; staged::cold only for a resident source.
    staged persist_checksums(
        std::uint32_t zone,
        std::size_t first,
        const std::vector<std::vector<std::uint32_t>>& sums,
        deferred_source source = deferred_source::request
    );
    // Checksum index changes for consecutive stripes from `first`, one CRC per member each.
    std::vector<paged_index::index_change> checksum_changes(
        std::uint32_t zone,
        std::size_t first,
        std::span<const std::uint32_t> sums
    ) const;
    paged_index::root_publisher index_publisher(const std::string& id);
    std::size_t index_cache_limit(const std::string& id) const;
    const index_state& index(const std::string& id) const;
    void check_index_growth(const index_state& item, std::uint64_t limit, std::uint32_t pages) const;
    stripe_volume_growth grow_leased(
        const std::string& owner,
        const std::string& id,
        const std::shared_ptr<void>& lease,
        std::uint32_t volume_zones,
        std::uint32_t metadata_pages,
        std::uint32_t keys_per_page,
        bool apply
    );
    std::map<std::string, std::weak_ptr<void>> volume_leases_;
    std::atomic<bool> poisoned_{false};
    std::uint64_t capacity_blocks() const;
    std::uint64_t zone_blocks() const;
    std::uint64_t valid_bytes(const zone_mapping& zone) const;
    std::uint64_t write_pointer(const zone_mapping& zone) const;
    bool can_write() const;
    // Poison => EIO (RFC 0023 2.7, brought forward from S1-8a): a failed mutation may have changed
    // the in-place table without committing it, so nothing reads or reports it any more.
    void require_live() const;
    // Administration and jobs: EIO after a poison (2.7), and nothing after close().
    void require_mutable() const;

    // A read beyond the physical pointer can return zeros or stale media.
    // Do not trust those bytes as reconstruction evidence.
    struct stripe_probe
    {
        std::vector<std::uint64_t> pointers;
        std::size_t first = 0;
        std::vector<io::buffer> runs;
        std::uint32_t bad = 0;
        std::vector<std::uint32_t> missing;

        std::uint32_t missing_mask() const
        {
            std::uint32_t mask = 0;
            for (auto member : missing)
            {
                mask |= 1U << member;
            }
            return mask;
        }
    };

    stripe_probe probe_zone(const zone_mapping& zone) const;
    void scrub_stripe(
        const zone_mapping& zone,
        std::size_t stripe,
        stripe_probe& probe,
        scrub_report& report,
        std::vector<byte_buffer>* verified_shards = nullptr
    ) const;
    void scrub_metadata(scrub_report& report, std::vector<std::uint8_t>* refresh = nullptr) const;
    void scrub_journal(scrub_report& report) const;
    std::uint64_t replayed_end_ = 0;

    struct audit_tag
    {
        native_media_audit& report;
        bool repair = false;
        bool log_transition = false;
        std::size_t checksum_pages = 64;
        std::string logged_index{};
        std::size_t file_pages = 64;
    };

    stripe_array(audit_tag request, checkpoint_store store, std::vector<std::shared_ptr<zoned_device>> devices);
    void audit_replicas(native_media_audit& report, bool restore);
    std::vector<std::uint32_t> audit_stripes(native_media_audit& report);
    void audit_journal(native_media_audit& report, const journal_recovery& found) const;
    void attach(std::vector<std::shared_ptr<zoned_device>> devices, bool require_leases = false);
    byte_buffer encode() const;
    static constexpr std::uint32_t map_chunk = 4000;

    struct map_reference
    {
        std::uint64_t generation;
        std::uint32_t slot, checksum;
    };

    struct map_image
    {
        std::uint64_t offset = 0, membership = 0;
        std::uint32_t physical_zones = 0;
        bool pooled = false;
        std::vector<map_reference> directory;
        byte_buffer bytes;
    };

    struct map_capture
    {
        map_image image;
        std::vector<byte_buffer> writes;
    };

    map_image durable_map_;
    std::uint64_t map_region_offset() const;
    byte_buffer capture_map(
        map_capture& capture,
        std::vector<checkpoint_store::auxiliary_page>& pages,
        std::span<const std::uint8_t> refresh
    ) const;
    void recover_map(decoder& root);
    void repair_map_pages(std::uint32_t member);
    void scrub_map_pages() const;
    byte_buffer map_page(const map_image& image, std::uint32_t page) const;
    void decode_map_page(map_image& image, std::uint32_t page, std::span<const std::uint8_t> bytes) const;
    void decode();
    void validate() const;
    // Commits the in-place state as a checkpoint; the live band owners become durable.
    void publish(std::span<const std::uint8_t> refresh = {}, bool verify = false);
    // Reads every available member's shard in parallel and decodes, checking the shard CRCs (`sums`, one per
    // member, when the caller has them; looked up otherwise) and, when degraded, parity (5.5). `have`, if not
    // empty, holds per member a shard the caller already read and verified (moved from) or an empty buffer;
    // those members are not read again.
    byte_buffer read_stripe(
        const zone_mapping& zone,
        std::size_t stripe,
        bool require_all = false,
        std::uint32_t exclude = UINT32_MAX,
        std::span<const std::uint32_t> sums = {},
        std::span<byte_buffer> have = {},
        stripe_probe* probe = nullptr
    ) const;
    void close_retained_band();
    // Member zone operations go through the io queues (S1-11).
    void manage_band(const std::vector<std::shared_ptr<zoned_device>>& devices, std::uint32_t band, zone_op op);
    // Relocation uses unowned scratch. Finish every write before the
    // band barrier and verify every member before changing ownership.
    std::size_t relocation_units(std::size_t budget) const;
    void fill_run(stripe_probe& probe, const zone_mapping& zone, std::size_t first, std::size_t end, bool strict);
    stripe_probe read_run(const zone_mapping& zone, std::size_t first, std::size_t end, bool strict = false);
    std::vector<byte_buffer> copy_run(
        const zone_mapping& source,
        std::size_t first,
        std::size_t end,
        bool require_all,
        maintenance_scan* repair = nullptr
    );
    void write_scratch(std::uint32_t band, std::size_t first, const std::vector<byte_buffer>& runs);
    void flush_scratch();
    void verify_scratch(const zone_mapping& source, std::uint32_t band, std::size_t first, std::size_t end);
    // B1 reclaim and physical finish/close reconciliation. Takes each zone's L5 briefly and claims a
    // band before resetting it, so it runs inside a foreground request without L4, or under L4.
    bool reclaim(bool one_operation = false, std::uint32_t keep_open = no_band);
    // The band a write of zone `index` (busy, by the caller) appends to: `zone`'s when the members'
    // pointers match it, a first band, or no_band when the zone now needs a remap (5.4, S1-13).
    std::uint32_t ensure_band(std::uint32_t index, const zone_mapping& zone);
    // A synchronous remap for repair_zone: the array is drained, and the commit lock and L4 exclusive are
    // held (`state`).
    void remap(std::uint32_t index, std::unique_lock<ranked_shared_mutex>& state);
    // The zone's members' pointers match its band (sealed stripes, not finished). No lock held: it reports
    // every member.
    bool band_aligned(const zone_mapping& zone) const;
    // Resets `band` on every member that holds anything in it; nothing references it (B1).
    void reset_stale(std::uint32_t band);
    // The recovery remap (5.4, S1-13). Marks the misaligned zones of a writable assembly (4.6 step 6).
    void find_remaps();
    // Under the zone's L5: the zone needs a remap before its next stripes; or it no longer does (installed,
    // aligned, reset, finished, repaired); or the job failed to copy it with `code`.
    void mark_remap(std::uint32_t index);
    void unmark_remap(std::uint32_t index);
    void fail_remap(std::uint32_t index, errc code);
    // Wakes the commit thread for the job, and every request waiting for a remap.
    void rearm_remap(bool ended);
    bool remap_pending(std::uint32_t index) const;
    // One quantum of the remap job, `preferred` first when it waits; L3d held. False when nothing could be
    // done. A failure poisons the array.
    bool remap_step(std::size_t max_bytes, std::uint32_t preferred);
    // The job's parts, L3d held: start the zone in sync_->remap (false when it ended: aligned or failed), and
    // copy or verify one quantum (true once the zone is copied and verified). An error fails the zone only.
    bool remap_start(const zone_mapping& zone);
    bool remap_copy(std::size_t max_bytes);
    void fail_job(errc code);
    // The commit thread or tick(): one quantum unless a job holds L3d, which it never waits for.
    bool remap_background();
    // step_maintenance under its section; `blocked` when the remap job holds the spares it needs.
    bool try_step_maintenance(std::size_t max_bytes, bool& blocked);
    // remap_background on the commit thread: a failure poisons the array, as a commit failure does.
    bool remap_quantum() noexcept;
    // L3d held: drops the job's zone, frees its spare and clears its busy flag; the zone still needs a remap.
    void abandon_remap();
    // A write or zone operation found the zone waiting for its remap; no lock and no operation held. Threaded
    // mode boosts it and waits for the commit thread; inline mode runs the job on the calling thread (7.4).
    void await_remap(std::uint32_t index);
    void authorize_zone(std::uint32_t zone, const std::shared_ptr<void>& lease) const;
    // A synchronous write or append (5.2): submit_write, then the calling thread's progress until its
    // ticket completes. `relative` is the zone-relative LBA, or UINT64_MAX to append; returns the LBA
    // written.
    std::uint64_t write_zone(
        std::uint32_t index,
        std::uint64_t relative,
        std::span<const std::uint8_t> bytes,
        const std::shared_ptr<void>& lease = {},
        const index_update* update = nullptr,
        stripe_verification verification = default_stripe_verification,
        bool fua = false
    );
    // Each zone is read from a snapshot taken under L4 shared and its lock, with its band pinned, then the
    // member I/O runs with no lock held, and a read that raced a reset or remap is redone (6.2, S1-15). With
    // `held`, the caller holds L4 (shared or exclusive) and the snapshot takes only the zone locks.
    byte_buffer read_locked(std::uint64_t lba, std::uint32_t blocks, bool held = false) const;
    struct read_plan;
    void read_segment(
        std::uint32_t index,
        std::uint64_t start,
        std::span<std::uint8_t> out,
        bool held,
        read_plan* plan = nullptr
    ) const;
    void enable_logged_reads(std::size_t point_bytes);
    using scan_address = std::pair<std::uint64_t, std::uint64_t>; // shard LBA and generation
    void scan_budget(std::size_t extra) const;
    // The sequencer supplies the current physical reader for one short visit.
    using scan_visit = std::function<bool(const stripe_array&)>;
    fragment_stats::result read_scan(
        const std::string& id,
        std::span<const scan_address> addresses,
        page_probe& probe,
        const std::atomic<bool>& cancelled,
        const std::function<bool(const scan_visit&)>& visit
    ) const;
    std::function<void()> prepare_shard_hint(
        const std::string& id,
        std::uint64_t generation,
        std::uint64_t lba,
        std::size_t bytes,
        const stripe_array* logged_view = nullptr,
        page_probe* probe = nullptr
    ) const;
    // The member part of a zone read: bytes [offset, offset + out.size()) of sealed stripes, from the cache or
    // the members in one parallel batch together with the stripes [ahead, ahead_end) read ahead; a stripe
    // whose shard fails its CRC or cannot be read is decoded with read_stripe. `sums` holds the members' CRCs
    // of every stripe from offset's to ahead_end. For a point hint, each
    // entry gives bytes covered in one shard from offset, zero to skip.
    // No lock held.
    void read_sealed(
        const zone_mapping& zone,
        std::uint64_t offset,
        std::span<std::uint8_t> out,
        std::size_t ahead,
        std::size_t ahead_end,
        std::size_t mirror_start,
        std::span<const std::uint32_t> sums,
        std::span<const std::size_t> hint = {},
        const scan_refill* refill = nullptr,
        bool fill = false
    ) const;
    stripe_zone_report volume_zone_report(const std::vector<std::uint32_t>& extents, std::size_t zone) const;
    void manage_zone_op(std::uint32_t index, zone_op kind, const std::shared_ptr<void>& lease = {});
    // manage_zone_op once; false, with nothing done, when the zone waits for its remap.
    void reset_mapping(std::uint32_t index);
    bool try_manage_zone_op(std::uint32_t index, zone_op kind, const std::shared_ptr<void>& lease);
    const std::vector<std::uint32_t>& volume(const std::string& id) const;
    std::vector<std::uint32_t> allocate(std::uint32_t count) const;
    void publish_volumes(std::map<std::string, std::vector<std::uint32_t>> volumes);
    std::uint64_t tail_record_size() const;
    std::uint64_t tail_region_size() const;
    byte_buffer encode_tail(
        std::uint32_t index,
        std::uint64_t generation,
        std::uint64_t version,
        std::span<const std::uint8_t> tail
    ) const;
    std::uint64_t tail_offset(std::uint32_t index, std::uint64_t version, std::uint32_t slot) const;
    std::uint32_t tail_limit() const;
    std::uint32_t active_tails_ = 0; // L8, includes outstanding FIFO reservations.
    bool reserve_tail(zone_runtime& zone);
    void release_tail(zone_runtime& zone);
    void validate_tail_slots() const;
    void prepare_tail_slots();

    // The tail record a checkpoint references for a zone: its identity, length and CRC (RFC 0004).
    struct tail_reference
    {
        std::uint64_t generation = 0, version = 0;
        std::uint32_t length = 0, checksum = 0, stripe = 0;
        std::uint32_t slot = no_band;
    };

    byte_buffer recover_tail(
        std::uint32_t index,
        const tail_reference& tail,
        bool require_all = false,
        scrub_report* report = nullptr
    ) const;
    // Scrub of tails (4.7.4, N2): the referenced slot of every zone on every member, then the zone's
    // committed journal patches applied to it must reproduce the committed tail.
    void scrub_tails(scrub_report* report = nullptr) const;
    byte_buffer encode_rebuild(const stripe_rebuild& job) const;
    stripe_rebuild decode_rebuild(decoder& decoder) const;
    byte_buffer encode_maintenance() const;
    void decode_maintenance(decoder& decoder);
    void repair_tail_member(std::uint32_t index, std::uint32_t member);
    bool pending_target(std::uint32_t zone, std::uint32_t member) const;
};
} // namespace tau::shora
