#pragma once
#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/array/translated_volume.hpp>
#include <tau/shora/device/member_phase.hpp>
#include <tau/shora/io/engine.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <deque>
#include <list>
#include <set>
#include <thread>
#include <unordered_map>

// Internal to src/array; not a public header.
namespace tau::shora
{
inline bool possible_journal_suffix(
    const byte_buffer& bytes,
    const journal_format::journal_descriptor& descriptor,
    std::uint64_t next
)
{
    // RFC 0023 4.2. Unused space can contain an older epoch's
    // payload. For an invalid header require two independent matches
    // so corruption of one identity field cannot mask the last write.
    decoder d{bytes};
    (void)d.u64();
    (void)d.u64();
    bool same = true;
    for (auto byte : descriptor.incarnation)
    {
        same &= byte == d.u8();
    }
    const auto epoch = d.u64();
    const auto lsn = d.u64();
    const auto matches = same + (epoch == descriptor.epoch) + (lsn == next);
    return matches == 3 || (matches == 2 && !journal_format::decode_header(bytes));
}

// Ordinary logical request size.
inline constexpr std::size_t max_io = 1_MiB;

// A ticket may finish an earlier partial stripe and retain a new tail.
// Use the same upper bound for grouping and for actual admission (7.3).
struct write_ticket_budget
{
    std::uint64_t run;
    std::uint32_t slots;
    std::uint64_t held;
};

inline write_ticket_budget ticket_budget(
    std::size_t bytes,
    std::uint64_t stripe,
    std::uint64_t unit,
    std::size_t members
)
{
    const auto run = (bytes + stripe - 1) / stripe * unit;
    const auto pieces = std::max<std::uint64_t>(1, (run + member_transfer - 1) / member_transfer);
    return {run, static_cast<std::uint32_t>(pieces), run * members + stripe};
}

// Native checkpoint format (RFC 0023 3.1, 3.3). Feature bits replace what v6 and v7 meant by their
// version numbers.
inline constexpr std::uint32_t native_format_version = 8;
inline constexpr std::uint32_t native_format_version_v9 = 9;
inline constexpr std::uint32_t feature_compact_tails = 1U << 0;
inline constexpr std::uint32_t feature_rotate = 1U << 1;
inline constexpr unsigned failing_shift = 16; // One bit per roster slot in the native checkpoint.
// Journal region bounds (3.2): 1 MiB aligned, default clamp(free / 4, 4 MiB, 1 GiB).
inline constexpr std::uint64_t journal_alignment = 1_MiB;
inline constexpr std::uint64_t journal_min_bytes = 4_MiB;
inline constexpr std::uint64_t journal_max_bytes = 1_GiB;
// Logical open/active cap when the device reports no limit (3.3).
inline constexpr std::uint32_t unlimited_logical_cap = 128;
inline constexpr std::size_t index_root_reserve = 8_KiB;

// Disposable storage for the not-yet-captured part of a tail (RFC 0040).
// The allocator lives longer than every patch. Each patch moves from a zone
// into at most one journal capture. Its slots are never reused during readback.
struct stripe_array::stripe_spool
{
    explicit stripe_spool(std::shared_ptr<storage_device> device);

    struct patch
    {
        explicit patch(stripe_spool& spool)
            : owner(spool)
        {
        }

        patch(const patch&) = delete;
        patch(patch&&) = delete;
        patch& operator=(const patch&) = delete;
        patch& operator=(patch&&) = delete;
        ~patch();

        stripe_spool& owner;
        std::vector<std::size_t> slots;
        std::size_t length = 0;  // under gate_ until capture
        std::size_t written = 0; // under io_
    };

    enum class result
    {
        staged,
        pressure,
        full,
        offline
    };

    result reserve(std::shared_ptr<patch>& target, std::size_t length);
    void write(patch& p, std::span<const std::uint8_t> bytes);
    byte_buffer load(const patch& source, std::span<const std::uint8_t> expected);
    void sample(stripe_concurrency_stats& stats) const;

private:
    // Leaf lock for the allocator only. Neither an adapter call nor a wait
    // for io_ under this lock or a zone lock (RFC 0023 R1).
    mutable std::mutex gate_;
    std::mutex io_; // storage_device need not support concurrent writes
    std::shared_ptr<storage_device> device_;
    std::shared_ptr<void> writer_;
    std::uint64_t capacity_ = 0, used_ = 0, peak_ = 0;
    // Intrusive free list, grown on demand up to the actual high-water mark.
    std::vector<std::size_t> next_;
    std::size_t free_ = SIZE_MAX;
    std::atomic<std::uint64_t> staged_{}, reads_{}, writes_{}, busy_{};
    std::atomic<bool> error_{}, corrupt_{};
};

// An installer retains immutable bytes and the corresponding reservation
// until after it releases L4/L5. A subsequent seal or capture may race it.
struct stripe_array::stage_transfer
{
    std::shared_ptr<stripe_spool::patch> target;
    std::shared_ptr<const byte_buffer> tail;
    std::size_t offset = 0;

    void send()
    {
        if (target)
        {
            target->owner.write(*target, std::span(*tail).subspan(offset));
            target.reset();
            tail.reset();
        }
    }
};

// Runtime state of one logical zone (RFC 0023 5.1). Requests mutate `current` in place: admission
// validates before anything changes, and a failure after that poisons the array, so no rollback copy
// of the table exists (S1-7b).
//
// Locking (S1-11): `current`, `busy`, `journal_tail`, `pending_sums` and `tail_crc` change only under
// `lock` (L5) with L4 held; captures and checkpoints, which hold L4 exclusively, also change the
// committed snapshot, `referenced`, `tail_changed` and `dirty`. Readers of `current` take `lock`.
struct stripe_array::zone_runtime
{
    // Moved only when the table is rebuilt (drained, L4 exclusive); a copy does not compile.
    zone_runtime() = default;
    zone_runtime(const zone_runtime&) = delete;
    zone_runtime& operator=(const zone_runtime&) = delete;
    zone_runtime(zone_runtime&&) = default;
    zone_runtime& operator=(zone_runtime&&) = default;
    ~zone_runtime() = default;

    std::unique_ptr<ranked_mutex> lock = std::make_unique<ranked_mutex>(lock_rank::zone);
    std::unique_ptr<std::condition_variable_any> idle = std::make_unique<std::condition_variable_any>();
    zone_mapping current; // completed state
    // What the last capture (journal transaction or checkpoint) records for this zone (4.4); the next
    // zone_delta starts from it. A capture whose commit fails poisons the array, so it is the durable
    // snapshot whenever anything can still commit.
    std::uint64_t committed_generation = 0;
    std::uint32_t committed_sealed = 0, committed_tail = 0, committed_band = no_band;
    zone_state committed_state = zone_state::empty;
    // The tail record the durable checkpoint references (4.7.3). Tails reach their slots only at
    // checkpoints (S1-7d): until the next one, a changed tail lives in RAM and in the journal.
    tail_reference referenced;
    // V9 charges a partial tail from admission until its last sealing
    // ticket installs. Closing or finishing a zone preserves that charge.
    bool tail_reserved = false;
    // The tail or generation changed since the durable checkpoint. Otherwise the current tail is the
    // referenced record's.
    bool tail_changed = false;
    bool dirty = false;
    // A reset, a finish, an open or close draining the zone's writes, a first-band check or a remap is in
    // progress (5.4); admission waits on `idle` until it clears. Writes hold tickets instead (S1-12a).
    bool busy = false;
    // The members' pointers do not match the zone's band (stripes submitted but not committed before a crash,
    // or a moved pointer): its next stripes need a remap first (5.4, S1-13). Set at assembly or by a write's
    // band check, cleared when the remap installs. Writes and zone operations wait for it outside their
    // operation; reads never do. While the remap job copies the zone, it holds the zone busy too. L5.
    bool needs_remap = false;
    // The job could not copy the zone (an unreadable source stripe, a failed spare write): its writes and its
    // open and close fail with `remap_error` until a reset, a finish or a reassembly. Nothing durable changed.
    bool remap_failed = false;
    errc remap_error = errc::io;
    // A reset or finish wants the mark dropped while the job holds the zone: the job abandons its copy. L5.
    bool remap_cancel = false;
    // The writes in flight, in admission order (5.1): the FIFO they are installed in. L5.
    write_ticket* first = nullptr;
    write_ticket* last = nullptr;
    // The band whose member write pointers admission last checked (ensure_band), or no_band: until the
    // band changes or a job runs, writes to it trust their own submitted pointer (7.2). L5.
    std::uint32_t ready_band = no_band;
    std::uint64_t ready_epoch = 0, finished_epoch = 0;
    // The band and generation whose physical finish reclaim last found complete on every member: it skips
    // them until either changes or a job runs (S1-12b: a zone switch no longer reports every full zone).
    std::uint32_t finished_band = no_band;
    std::uint64_t finished_generation = 0;
    // The lowest completion number among the bytes of the tail every admitted write leaves, UINT64_MAX
    // when none is known (5.1, S1-12b). A batch that seals them takes it as its tag. L5.
    std::uint64_t tail_oldest = UINT64_MAX;
    // What the next zone_delta carries (4.4), filled at completion: the tail bytes added since the
    // capture, or the whole tail once stripes sealed or the generation changed, and the shard CRCs of
    // the stripes sealed since then. A capture swaps them out.
    byte_buffer journal_tail;
    std::shared_ptr<stripe_spool::patch> staged_patch; // replaces journal_tail while staged
    std::vector<std::uint32_t> pending_sums;
    std::uint64_t charged_bytes = 0; // this zone's contribution to pending journal bytes
    std::uint32_t tail_crc = 0;      // crc32c(current.tail()), kept at completion so a capture never hashes

    // The lowest completion number held by a batch of the FIFO, staged or in flight, UINT64_MAX when none
    // (4.4, finding N1): derived on demand, never stored, so it cannot go stale. L5.
    std::uint64_t oldest_unrepresented() const;
    // The FIFO's staged batch, never submitted, which is always its last entry; null when there is none.
    write_ticket* staged_batch() const;

    // The patch can already contain the entire prefix, even if the last
    // capture predates a seal. Only a seal in this ticket starts a new patch.
    void completed_tail(std::size_t prefix)
    {
        if (staged_patch)
        {
            // FUA, a full scratch device or an adapter failure. Rebuild the
            // entire pending delta from the read view, not just this write.
            staged_patch.reset();
            const auto bytes = std::span(current.tail()).subspan(tail_replaced() ? 0 : committed_tail);
            journal_tail.assign(bytes.begin(), bytes.end());
        }
        else if (!prefix)
        {
            journal_tail = current.tail();
        }
        else
        {
            journal_tail.insert(
                journal_tail.end(),
                current.tail().begin() + static_cast<std::ptrdiff_t>(prefix),
                current.tail().end()
            );
        }
    }

    // True when the next zone_delta replaces the tail (4.3): stripes sealed or a new generation.
    bool tail_replaced() const
    {
        return current.generation != committed_generation || current.sealed != committed_sealed;
    }

    void commit()
    {
        committed_generation = current.generation;
        committed_sealed = static_cast<std::uint32_t>(current.sealed);
        committed_tail = static_cast<std::uint32_t>(current.tail().size());
        committed_band = current.band;
        committed_state = current.state;
        dirty = false;
        charged_bytes = 0;
        journal_tail.clear();
        staged_patch.reset();
        pending_sums.clear();
    }

    // After the tail or the generation changed. T2: a non-empty tail takes the version after the
    // referenced one, the slot the durable checkpoint does not reference, however many checkpoint
    // attempts fail before one is durable. T1: an emptied tail keeps its version.
    void change_tail()
    {
        tail_changed = true;
        if (!current.tail().empty())
        {
            current.tail_version = checked_add(referenced.version, 1);
        }
    }

    // A durable checkpoint now references the current tail; its slot was written with it.
    void checkpointed(bool release_buffers = false)
    {
        commit();
        if (release_buffers)
        {
            byte_buffer().swap(journal_tail);
            std::vector<std::uint32_t>().swap(pending_sums);
        }
        if (tail_changed)
        {
            referenced = {
                .generation = current.generation,
                .version = current.tail_version,
                .length = static_cast<std::uint32_t>(current.tail().size()),
                .checksum = crc32c(current.tail()),
                .stripe = static_cast<std::uint32_t>(current.sealed),
                .slot = current.tail_slot,
            };
            tail_changed = false;
        }
    }
};

// A write or append in flight (RFC 0023 5.1, 5.2, S1-12a), or a batch of staged writes (S1-12b). It is
// admitted under its zone's lock in zone order, which is also the order its member writes are submitted in
// (one per member, at most zone_write_depth 1 per band on every backend), and installed in that order once
// its writes completed, by whichever thread finds it at the head of the zone's FIFO. The submitting thread
// owns it: its member writes complete on that thread (7.1), which then checks them, and finishes and frees
// it once installed.
//
// A batch holds the stripes of requests that completed when they were staged: it has no owner request.
// While it is `staged` it belongs to its zone, always as the FIFO's last entry, and later staged requests
// append to it; whoever closes it submits it and owns it from then on (5.2 step 3). One without stripes
// is installed as soon as it heads the FIFO.
struct stripe_array::write_ticket
{
    enum class phase : std::uint8_t
    {
        staged,    // a batch accepting staged requests; no member write submitted
        writing,   // member writes in flight
        written,   // ready to install once it heads the FIFO
        installed, // completed; left the FIFO
        failed     // left the FIFO without completing
    };

    write_ticket(stripe_array& a, volume_request* o)
        : array(a)
        , owner(o)
    {
    }

    stripe_array& array;
    volume_request* owner; // null for a batch
    std::uint32_t zone = 0;
    std::uint64_t relative = 0, base = 0;         // the zone-relative LBA written; the owner's LBA of the zone
    std::size_t first = 0;                        // the first stripe it seals
    std::vector<std::vector<std::uint32_t>> sums; // per stripe it seals, one CRC per member
    byte_buffer tail;                             // the zone's tail after it
    zone_state state_after = zone_state::empty;
    const index_update* update = nullptr; // borrowed until the ticket finishes
    stripe_verification verification = default_stripe_verification;
    bool fua = false, finish = false;
    bool defer_close = false;
    bool batch = false;
    // A batch: the lowest completion number of a request whose bytes it holds, the tail bytes it sealed
    // included (5.2 step 3); FLUSH forces every batch tagged at or below its target (4.4).
    std::uint64_t tag = UINT64_MAX;
    std::chrono::steady_clock::time_point staged_at{}; // a batch: when it was opened (the staging timer)
    std::uint64_t budget = 0;                          // bytes of writeback_bytes it holds
    std::uint32_t slots = 1;                           // member write slots of queue_depth it holds (pieces per member)
    std::uint64_t offset = 0;                          // member byte offset of its first stripe
    std::uint32_t band = no_band;
    band_pin pin;                      // empty until it writes stripes
    std::vector<io::buffer> runs;      // per member: the shards it writes, sector-aligned (7.3)
    std::vector<io::request> requests; // `pieces` per member, member by member
    std::size_t pieces = 1;
    std::uint32_t outstanding = 0; // member writes not yet delivered; the owner's thread only
    status failure{};
    // Changed under L5; the owner also reads it without the lock. Atomic, so the owner observes an
    // installation by another thread, with the completion number and failure written before it.
    std::atomic<phase> state{phase::writing};
    std::uint64_t completion = 0;     // its completion number, once installed
    write_ticket* next = nullptr;     // the zone's FIFO, L5
    write_ticket* next_own = nullptr; // the owner's list, its thread only

    // A member write completed: runs on the owner's thread, in a reap (7.1).
    static void written(io::request& r) noexcept
    {
        auto& t = *static_cast<write_ticket*>(r.context);
        r.done = nullptr; // marks it delivered
        --t.outstanding;
        if (!r.result && t.failure)
        {
            t.failure = r.result;
            // The owner ahead of us may be waiting for this submitter.
            // Report the member failure before waiting for FIFO order.
            t.array.poison();
        }
    }
};

inline std::uint64_t stripe_array::zone_runtime::oldest_unrepresented() const
{
    auto oldest = UINT64_MAX;
    for (const auto* t = first; t != nullptr; t = t->next)
    {
        oldest = t->batch ? std::min(oldest, t->tag) : oldest;
    }
    return oldest;
}

inline stripe_array::write_ticket* stripe_array::zone_runtime::staged_batch() const
{
    return last != nullptr && last->state == write_ticket::phase::staged ? last : nullptr;
}

struct stripe_array::read_view
{
    zone_mapping zone;       // the installed fields, without tail bytes
    std::uint64_t valid = 0; // completed bytes: installed, then staged and in flight
    std::uint64_t from = 0;  // the zone offset of `bytes`
    byte_buffer bytes;       // completed bytes beyond the installed stripes, within the range asked for
};

// The index keys a ticket's installation stages, copied so that they outlive the ticket.
struct stripe_array::prefetch_set
{
    std::vector<paged_index::index_change> checksums;
    std::string index;
    std::vector<paged_index::index_change> changes;
};

// Everything the lock split adds beside zones, bands and indexes (RFC 0023 6.1, S1-11).
struct stripe_array::concurrency
{
    ranked_mutex jobs{lock_rank::array_jobs};          // L3d: administration and jobs, across I/O
    ranked_mutex commit{lock_rank::array_commit};      // L3e: the one commit or checkpoint in flight
    ranked_shared_mutex state{lock_rank::array_state}; // L4: zone table shape, captures (state_lock_)

    // At most one physical CLOSE can be handed to a later ticket. Under L5
    // use try_lock only. The closing owner holds this mutex across member I/O.
    std::mutex retention;
    std::atomic<std::uint32_t> retained{no_band};

    // Unranked leaf. Never take an array lock, allocate or issue I/O under it.
    struct repair_queue
    {
        struct location
        {
            std::uint32_t zone = no_band, band = no_band;
            std::uint64_t generation = 0;
            bool operator==(const location&) const = default;
        };

        struct finding
        {
            location source;
            std::size_t stripe = 0;
            std::chrono::steady_clock::time_point seen{};
            bool rejected = false;
        };

        struct member
        {
            member_repair_stats stats;
            std::array<finding, read_failure_limit> recent{};
            void reject(location source);
        };

        struct entry
        {
            location source;
            std::uint32_t members = 0;
        };

        std::mutex mutex;
        std::array<entry, repair_queue_limit> queue{};
        std::size_t size = 0;
        std::array<member, 10> slots{};
        std::atomic<bool> pending{false};
        std::atomic<std::uint32_t> failing{0};
        std::uint32_t certified = 0; // L4, last checkpoint
        bool cleanup = false;        // L3d, reclaim after publication or abandonment

        enum class outcome
        {
            repaired,
            dropped,
            unrepairable
        };
        void retire(outcome result);
        void discard();
    } repairs;

    // A logged read view outlives no worker turn. Its owner keeps the
    // roster and leases fixed and receives findings under the queue lock.
    repair_queue* repair_target = nullptr;

    // L8 (journal_pending) and what it guards.
    ranked_mutex pending{lock_rank::journal_pending};
    // Large index contexts admitted but not yet installed. Concurrent writes to the same index
    // need room for the largest root only. A membership change may rebuild the index objects.
    std::multimap<std::string, std::size_t> reserved_roots;
    // Signals every change below: durability, admission, operations, commit requests, stop.
    std::condition_variable_any changed;
    // Completion numbers (4.4): every in-place mutation and every staged request completes one. A commit
    // advances `durable` to what its capture covers: the cut, below the oldest completion a batch still
    // holds (S1-12b).
    std::uint64_t completed = 0, durable = 0;
    // Captures (journal transactions and checkpoints): the number of the last one taken and of the last
    // one durable, and in threaded mode the capture a FLUSH waits for (4.4: one taken after its drain).
    std::uint64_t rounds = 0, rounds_durable = 0;
    // Threaded mode: requests for such a capture and how many the commit thread took up, and the highest
    // completion they wait for: a request already covered needs no capture (a job's checkpoint may have
    // made it durable, and a capture then could find the array unable to write).
    std::uint64_t round_requested = 0, round_served = 0, round_target = 0;
    std::uint64_t staged = 0; // writeback_bytes held by staged batches (5.2)
    // Changes since the last capture that one would record: a spontaneous commit with none would capture
    // nothing, while staged completions keep `completed` ahead of `durable` (S1-12b).
    std::uint64_t changes = 0;
    // v9. A batch enters before its first completion and leaves only
    // after installation or reset. L4 shared + L5 + L8 for mutations.
    std::set<std::uint32_t> batch_zones;
    // Invalidate band hints in O(1) in drained band-changing sections.
    std::uint64_t band_epoch = 0;
    bool job_reconciled = false; // L3d, cleared by enrollment or a new job
    // First installed patch arms a deadline for the whole capture. Newer
    // bytes and a foreground seal may advance it but never postpone it.
    using time_point = std::chrono::steady_clock::time_point;
    time_point patch_due = time_point::max(); // min() denotes space pressure

    void count_patch_drain(time_point now)
    {
        stats.stripe_pressure_drains += patch_due == time_point::min();
        stats.stripe_timed_drains += patch_due != time_point::min() && now >= patch_due;
    }

    std::chrono::steady_clock::time_point stale_check{}; // threaded: the staging timer's next check
    std::uint64_t member_writes = 0;                     // issued by tickets and batches not yet ended
    std::uint64_t journal_bytes = 0;                     // pending journal state, for commit_soft_bytes
    std::chrono::steady_clock::time_point dirty_since{}; // oldest uncommitted completion
    std::vector<std::uint32_t> dirty_zones;              // zones changed since the last capture
    // Per member slot: data written to its volatile cache, by completed writes, since the last barrier
    // (J1). Marked when the writes have completed, taken by the barrier before it flushes.
    std::vector<bool> data_dirty;
    std::uint32_t open_zones = 0, active_zones = 0; // logical counts that admission checks
    std::size_t operations = 0;                     // foreground requests in progress, tickets included
    bool admission_closed = false;                  // a job or administration is draining them
    // Requests waiting for admission while it was closed: the next job closes it only once they are in
    // (drain fairness, S1-12a).
    std::size_t waiting = 0;
    std::uint32_t tickets = 0;  // member write slots of the writes in flight (array_options::queue_depth)
    std::uint64_t buffered = 0; // the memory they hold (array_options::writeback_bytes)
    bool committing = false;    // a captured transaction is being committed
    bool threaded = false;      // a commit thread runs the commits (7.4)
    bool stop = false;          // the commit thread must exit
    stripe_concurrency_stats stats;
    std::thread committer;

    // L8. Single producer under jobs. The consumer never takes jobs, commit,
    // state or zone locks, so allocation can wait for it with L4 exclusive.
    struct reset_job
    {
        std::uint64_t ticket = 0;
        std::vector<std::uint32_t> bands;
        std::chrono::steady_clock::time_point queued;
    };

    std::deque<reset_job> resets;
    std::condition_variable_any reset_changed;
    std::unique_ptr<io::engine> reset_io; // stable until a drained membership change
    std::thread resetter;
    std::exception_ptr reset_error;
    bool reset_stop = false;
    unsigned publications = 0;
    unsigned reset_waiters = 0;
    std::uint64_t conserve_until = 0; // reset group number, L8

    // A new reset group yields to publication. Neither path waits for
    // previously issued I/O from the other. May nest on checkpoint fallback.
    struct publication
    {
        explicit publication(stripe_array& array)
            : active(array.options_.schedule_reclamation ? array.sync_.get() : nullptr)
        {
            if (active)
            {
                const std::scoped_lock lock(active->pending);
                ++active->publications;
            }
        }

        publication(const publication&) = delete;
        publication(publication&&) = delete;
        publication& operator=(const publication&) = delete;
        publication& operator=(publication&&) = delete;

        ~publication()
        {
            if (active)
            {
                const std::scoped_lock lock(active->pending);
                --active->publications;
                active->reset_changed.notify_all();
            }
        }

        concurrency* active;
    };

    io::buffer_pool runs{64_MiB}; // the tickets' member write buffers (7.3)

    // The recovery remap job (5.4, S1-13). L3d: the zone it copies (busy, needs_remap) or no_band, the band it
    // copies from, its spare (scratch-owned until installed, so never durably owned before), the stripes
    // copied or verified, and the members it writes; any change of those restarts the zone.
    struct remap_scan
    {
        std::uint32_t zone = no_band, band = no_band, spare = no_band;
        std::uint64_t generation = 0;
        std::size_t stripes = 0, cursor = 0;
        bool verifying = false;
        std::vector<std::shared_ptr<zoned_device>> devices;
    } remap;

    // L8: zones with needs_remap that have not failed, the zone a waiting request boosted (UINT32_MAX for
    // none), the number of remaps ended (requests waiting for one watch it), and for the commit thread when to
    // try the job next and whether something re-armed it meanwhile (a mark, a boost, a section that ended).
    std::uint32_t remaps = 0, remap_boost = UINT32_MAX;
    std::uint64_t remap_epoch = 0;
    std::chrono::steady_clock::time_point remap_check{};
    bool remap_rearm = false;
    bool remap_blocked = false; // the last attempt found the array unable to write
};

// Reserve before submitting any data. A refused write or failed index edit releases its reservation
// as well. The usual small context is entirely covered by the directory entry's fixed budget.
struct stripe_array::root_reservation
{
    root_reservation(stripe_array& array, const std::string& id, std::size_t context);
    ~root_reservation();
    root_reservation(const root_reservation&) = delete;
    root_reservation& operator=(const root_reservation&) = delete;
    root_reservation(root_reservation&&) = delete;
    root_reservation& operator=(root_reservation&&) = delete;

    concurrency& sync;
    std::optional<decltype(concurrency::reserved_roots)::iterator> entry;
};

// The commit thread retries the remap job this soon when it could do nothing (L3d held by a job, its zone
// busy for a moment).
inline constexpr std::chrono::milliseconds remap_retry{5};

// A foreground request (S1-11): enters only while no job drains, and is counted until it ends, so a
// job or administration change never runs beside a request in progress (J5a). A write ticket enters
// the same way and leaves when it finishes (S1-12a).
class stripe_array::operation
{
public:
    explicit operation(const stripe_array& array)
        : sync_(*array.sync_)
    {
        enter(array);
    }

    // A FLUSH can be forcing an older batch after admission has
    // closed. Waiting for admission here would deadlock a draining
    // job. Like submit_batch, register under L4 so the job's final
    // quiet() check either waits for us or precedes our table lookup.
    struct observe_batch
    {
    };

    operation(const stripe_array& array, observe_batch)
        : sync_(*array.sync_)
    {
        const std::shared_lock state(sync_.state);
        array.require_live();
        const std::scoped_lock lock(sync_.pending);
        ++sync_.operations;
    }

    operation(const operation&) = delete;
    operation& operator=(const operation&) = delete;
    operation(operation&&) = delete;
    operation& operator=(operation&&) = delete;

    ~operation()
    {
        leave(sync_);
    }

    // While admission is closed, the caller's own tickets keep progressing, so a job draining them
    // never waits for a thread that waits for it.
    static void enter(const stripe_array& array)
    {
        auto& s = *array.sync_;
        std::unique_lock lock(s.pending);
        if (s.admission_closed && !array.poisoned_)
        {
            ++s.waiting;
            try
            {
                while (s.admission_closed && !array.poisoned_)
                {
                    lock.unlock();
                    if (!array.owns_tickets() || !const_cast<stripe_array&>(array).progress(true))
                    {
                        lock.lock();
                        if (!s.admission_closed || array.poisoned_)
                        {
                            break;
                        }
                        s.changed.wait(lock);
                        if (array.options_.test_hook)
                        {
                            lock.unlock();
                            array.test_point("admission.woken");
                        }
                    }
                    if (!lock.owns_lock())
                    {
                        lock.lock();
                    }
                }
            }
            catch (...)
            {
                if (!lock.owns_lock())
                {
                    lock.lock();
                }
                --s.waiting;
                s.changed.notify_all();
                throw;
            }
            --s.waiting;
            s.changed.notify_all();
        }
        ++s.operations;
    }

    static void leave(concurrency& s) noexcept
    {
        {
            const std::scoped_lock lock(s.pending);
            --s.operations;
        }
        s.changed.notify_all();
    }

private:
    concurrency& sync_;
};

// Administration and jobs (S1-11): L3d, then admission closes and the requests in progress drain, then
// the commit lock (L3e) and L4 exclusive, all held across the job's I/O until S1-17 (6.2). Requests
// waiting for admission resume when it ends.
class stripe_array::exclusive_section
{
public:
    // What happens to the staged batches (S1-12b): written, so every checkpoint covers every completed
    // request and a job never runs beside a batch it could move (J5a, N4); kept by sections that publish
    // nothing; or written unless the rebuild or maintenance job is paused, which then issues no write.
    enum class staged_batches : std::uint8_t
    {
        write,
        keep,
        unless_paused,
        batch_release // write staged batches, allow earlier quarantined resets to progress
    };

    // `bands`: the job may change members or move bands (replacement, rebuild, maintenance, repair).
    explicit exclusive_section(
        const stripe_array& array,
        bool bands = false,
        staged_batches staged = staged_batches::write
    )
        : sync_(*array.sync_)
        , jobs_(sync_.jobs, std::defer_lock)
    {
        auto& self = const_cast<stripe_array&>(array);
        // The caller's own writes complete before it waits for L3d: the job holding it may be draining
        // them (nobody waits for a thread that waits for them).
        while (array.owns_tickets() && self.progress(true))
        {
        }
        jobs_.lock();
        if (staged != staged_batches::batch_release && self.options_.deferred_reset_limit)
        {
            self.drain_resets();
        }
        {
            std::unique_lock lock(sync_.pending);
            // Fairness: requests that waited while the previous job held admission closed enter first,
            // so back-to-back jobs never starve them (S1-12a).
            sync_.changed.wait(lock, [&] { return sync_.waiting == 0 || array.poisoned_; });
            sync_.admission_closed = true;
        }
        try
        {
            // Staged batches are written too: admission is closed and no request is in progress, so none
            // is staged meanwhile, and the batches this thread submits are its own to complete.
            const bool paused =
                (array.rebuild_ && array.rebuild_->paused) || (array.maintenance_ && array.maintenance_->paused);
            const bool write = staged == staged_batches::write || staged == staged_batches::batch_release
                               || (staged == staged_batches::unless_paused && !paused);
            for (;;)
            {
                drain(self);
                array.test_point("jobs.drained");
                if (write)
                {
                    self.submit_staged(UINT64_MAX, nullptr);
                    while (self.progress(true))
                    {
                    }
                }
                // No request remains to adopt a pending close. Finish it before
                // changing membership, ownership or admitting a new lease.
                if (!array.poisoned_)
                {
                    self.close_retained_band();
                }
                commit_ = std::unique_lock(sync_.commit);
                state = std::unique_lock(sync_.state);
                // A FLUSH or a request under write-back pressure submits batches outside any operation,
                // and may have done so since the drain (J5a): with L4 exclusive nobody submits any more, so
                // whatever is left is checked here, and drained again (S1-12b review).
                if (array.poisoned_ || quiet(array, write))
                {
                    break;
                }
                state.unlock();
                commit_.unlock();
            }
        }
        catch (...)
        {
            reopen();
            throw;
        }
        // Such a job may leave a member's write pointer behind a zone's (a replacement member, a moved
        // band): the next write to each zone checks its band again (7.2).
        if (bands && array.format_version_ == native_format_version_v9)
        {
            ++sync_.band_epoch;
            return;
        }
        for (std::uint32_t i = 0; bands && i < array.zone_count_; ++i)
        {
            array.zones_[i].ready_band = no_band;
            array.zones_[i].finished_band = no_band;
        }
    }

    bool admitted = true;

    // Opportunistic work must never drain a request, wait for an issuer
    // or get ahead of foreground callers waiting on the previous section.
    exclusive_section(const stripe_array& array, std::try_to_lock_t)
        : sync_(*array.sync_)
        , jobs_(sync_.jobs, std::try_to_lock)
        , commit_(sync_.commit, std::defer_lock)
        , state(sync_.state, std::defer_lock)
    {
        admitted = false;
        if (!jobs_ || !commit_.try_lock() || !state.try_lock())
        {
            return;
        }
        const std::unique_lock lock(sync_.pending, std::try_to_lock);
        if (!lock || sync_.operations || sync_.waiting || sync_.staged || sync_.remaps || sync_.admission_closed
            || sync_.stats.resets_queued != sync_.stats.resets_done || sync_.stop)
        {
            state.unlock();
            return;
        }
        sync_.admission_closed = true;
        admitted = true;
    }

    exclusive_section(const exclusive_section&) = delete;
    exclusive_section& operator=(const exclusive_section&) = delete;
    exclusive_section(exclusive_section&&) = delete;
    exclusive_section& operator=(exclusive_section&&) = delete;

    ~exclusive_section()
    {
        if (admitted)
        {
            reopen();
        }
    }

private:
    void reopen() noexcept
    {
        {
            const std::scoped_lock lock(sync_.pending);
            sync_.admission_closed = false;
            sync_.remap_rearm = sync_.remap_rearm || sync_.remaps != 0; // the job may run again (S1-13)
        }
        sync_.changed.notify_all();
    }

    // Waits until no request is in progress; the caller's own tickets keep progressing meanwhile.
    void drain(stripe_array& array)
    {
        std::unique_lock lock(sync_.pending);
        while (sync_.operations != 0 && !array.poisoned_)
        {
            lock.unlock();
            if (!array.owns_tickets() || !array.progress(true))
            {
                lock.lock();
                if (sync_.operations != 0 && !array.poisoned_)
                {
                    sync_.changed.wait(lock);
                }
            }
            if (!lock.owns_lock())
            {
                lock.lock();
            }
        }
    }

    // L4 exclusive: no request or batch is in flight, and with `write` nothing is staged either.
    static bool quiet(const stripe_array& array, bool write)
    {
        if (array.format_version_ == native_format_version_v9)
        {
            // Every queued regular ticket and every submitted batch holds
            // an operation. Only never-submitted batches can remain.
            const std::scoped_lock lock(array.sync_->pending);
            return array.sync_->operations == 0 && (!write || array.sync_->batch_zones.empty());
        }
        for (std::uint32_t i = 0; i < array.zone_count_; ++i)
        {
            const auto& r = array.zones_[i];
            const std::scoped_lock lock(*r.lock);
            if (r.first != nullptr && (write || r.first != r.staged_batch()))
            {
                return false;
            }
        }
        const std::scoped_lock lock(array.sync_->pending);
        return array.sync_->operations == 0;
    }

    concurrency& sync_;
    std::unique_lock<ranked_mutex> jobs_;
    std::unique_lock<ranked_mutex> commit_;

public:
    std::unique_lock<ranked_shared_mutex> state; // L4, exclusive
};

inline bool same_geometry(const physical_geometry& a, const physical_geometry& b)
{
    return a.block_size == b.block_size && a.zone_blocks == b.zone_blocks && a.capacity_blocks == b.capacity_blocks
           && a.max_open == b.max_open && a.max_active == b.max_active;
}

// A paired refill owns no caller buffer or index. A logged checkpoint
// can discard its private read view as soon as the demand returns.
struct stripe_array::scan_refill
{
    std::optional<operation> admission;
    band_pin pin;
    zone_mapping zone;
    std::uint64_t offset = 0, charged = 0;
    std::size_t first = 0, stop = 0, far = 0;
    std::vector<std::uint32_t> sums;
    bool cancelled = false; // under read_state::mutex

    bool overlaps(const zone_mapping& where, std::size_t begin, std::size_t end, std::size_t stripe) const
    {
        return !cancelled && zone.logical == where.logical && zone.band == where.band
               && zone.generation == where.generation
               && ((begin < stop * stripe && end > offset)
                   || (far && begin < (far + stop - first) * stripe && end > far * stripe));
    }
};

// The read path's shared state (RFC 0023 8, S1-15). Its mutex is an unranked leaf, like io::buffer_pool's:
// never held across I/O, nothing is taken under it, and it may be taken under any array lock.
//
// The stripe cache keeps verified shards of sealed stripes, keyed by (zone, generation, band, stripe,
// shard), with the shard CRC they verified against. Logged file windows have a separate LRU and budget.
// a sealed stripe's bytes never change within a generation (zones are append-only), so a hit needs the
// generation, the band and the expected CRC of the read's own snapshot to match. A reset changes the
// generation; a remap, a maintenance relocation or an ensure_band move changes the band (install_band);
// rebuild and replacement (attach) and J5c's recover() clear everything; staged batches and tails are
// never cached (reads copy them from RAM under L5), so staging and the batches that install them change
// nothing cached; finish changes no sealed stripe. Reset and install also free the ordinary entries
// for that zone. Fragmented scans retire stale keys with their windows.
//
// A cached shard was verified when it was read: media damage after that is not seen until the entry is
// evicted (a demand read drops stream read-ahead it consumes to its end) or scrub, which reads through
// read_stripe, finds it. `held` counts shard bytes only; each entry adds about 150 bytes of list and hash
// nodes beyond its bound (under 15% at the smallest stripe unit, 1 KiB).
struct stripe_array::read_state
{
    struct key
    {
        std::uint32_t zone = 0, band = 0, shard = 0;
        std::uint64_t generation = 0, stripe = 0;
        bool operator==(const key&) const = default;
    };

    struct key_hash
    {
        std::size_t operator()(const key& k) const noexcept
        {
            auto h = (std::uint64_t{k.zone} << 32 | k.band) * 0x9E3779B97F4A7C15ULL;
            h ^= (k.generation * 0xC2B2AE3D27D4EB4FULL) + (k.stripe << 8 | k.shard);
            return static_cast<std::size_t>(h ^ (h >> 29));
        }
    };

    enum class admission
    {
        demand,
        once,
        scan,
        fragment,
        low
    };

    struct entry
    {
        key k;
        std::uint32_t crc = 0;
        byte_buffer bytes;
        admission policy = admission::demand;
        bool point = false; // A logged point request selected this shard.
    };

    // A sequential stream (8): `next` is the array byte where its next read starts, `ahead` how far its
    // read-ahead reached, `window` its current window. For eligible sealed fragments
    // [first, next) tracks contiguous demand. `issued` is the actual demand end for
    // rewind, which may precede `next` when filling a gap.
    struct stream
    {
        std::uint64_t next = UINT64_MAX, ahead = 0, window = 0, used = 0, first = UINT64_MAX, issued = 0;
        // Large mirror reads track the last 32 positions behind the
        // leading stripe (bit zero), including late arrivals.
        std::uint64_t step = 0;
        std::uint32_t run = 0, recent = 0;
        // Two consecutive logical spans served in parallel. Keep their
        // boundary fixed until both have passed the refill cursor.
        std::uint64_t span = 0, pair_end = 0;
    };

    struct mirror_run
    {
        std::uint64_t stripes = 0;
        bool paired = false, pipeline = false;
    };

    explicit read_state(stripe_array& array);

    // A demand read: copies bytes [offset, offset + out.size()) of the cached shard into `out` when it is there
    // with `crc`. A prefetched shard read to its end is dropped (read-ahead is used once); one read in part is
    // demoted to the LRU end. Keep shared mirror scan edges recent for
    // the adjacent demand. Full-checkpoint hints with opt-in reuse move
    // to the LRU end on every demand.
    bool lookup(const key& k, std::uint32_t crc, std::size_t offset, std::span<std::uint8_t> out, bool retain = false);
    // Read-ahead: true when the shard is cached with `crc`; changes nothing.
    bool contains(const key& k, std::uint32_t crc) const;
    // Allocates outside the lock, so a bad_alloc leaves the cache unchanged.
    void insert(
        const key& k,
        std::uint32_t crc,
        std::span<const std::uint8_t> bytes,
        admission policy = admission::demand,
        bool point = false,
        const scan_refill* refill = nullptr
    );
    void forget(std::uint32_t zone);
    void clear();
    std::vector<stream>::iterator track_scan(std::uint64_t start, std::uint64_t end, std::uint64_t bound);
    std::uint64_t refill_scan(
        stream& s,
        std::uint64_t bound,
        std::uint64_t stripe,
        std::uint64_t share,
        mirror_run& mirror
    );
    // Records a read of array bytes [start, end) and returns the array bytes to read ahead, below `bound`
    // (the zone's sealed end); empty when none. They are charged to `inflight`, or dropped over its budget.
    // Divide half the cache among tracked streams. RAID10 counts only recent sequential streams
    // so old partition probes cannot indefinitely prevent a two-member refill.
    std::pair<std::uint64_t, std::uint64_t> advance(
        std::uint64_t start,
        std::uint64_t end,
        std::uint64_t bound,
        std::uint64_t stripe,
        bool mirrored,
        bool join_fragments,
        mirror_run& mirror
    );
    // The read-ahead [from, to) of the stream now at `next` was discarded (a retry or an error): it is read
    // again next time.
    void rewind(std::uint64_t next, std::uint64_t from, std::uint64_t to);
    stripe_read_stats stats() const;

    mutable std::mutex mutex;

    // Each issuer submits and reaps on the same thread. The two slots
    // let the next batch reach the queues before the first one retires.
    struct issuer
    {
        std::unique_ptr<scan_refill> job;
        std::thread thread;
    };

    stripe_array& owner;
    std::array<issuer, 2> issuers;
    std::condition_variable changed;
    std::atomic<unsigned> pending{}, running{};
    std::atomic<std::uint64_t> member_bytes{}, refills{}, overlapping{};
    bool stopping = false;
    bool charge(std::uint64_t bytes);
    bool queue(std::unique_ptr<scan_refill> job);
    void issue(issuer& slot);
    void join(const zone_mapping& zone, std::size_t first, std::size_t stop);
    void shutdown();

    // One leader per cold shard. Slot keys are written under mutex.
    // Odd = busy. Even = free. Each leader wakes only its own followers.
    struct flight
    {
        key k{};
        std::atomic<std::uint64_t> sequence{};
    };

    struct fill;

    // A 64 KiB interval can span 128 minimum-size shards.
    std::array<flight, 128> warming{};
    // Bound sessions keep unlocked fills off the installer's queues.
    std::unique_ptr<io::engine> logged_fills;
    std::size_t point_bytes = 0;
    std::list<entry> lru; // most recent first
    std::unordered_map<key, std::list<entry>::iterator, key_hash> index;
    std::size_t held = 0, limit = 0;
    // Share keys but never spend demand capacity on a file window.
    std::list<entry> fragments;
    std::size_t extra = 0, fragment_held = 0;
    void retire_fragments(std::unique_lock<std::mutex>& lock);
    std::uint64_t fragment_windows = 0, fragment_peak_bytes = 0;
    std::vector<stream> streams;
    // End of the last request if it was a full scan request. Expect a
    // checksum suffix until two follow each other. Only a caching hint.
    std::uint64_t scan_end = UINT64_MAX;
    std::atomic<bool> split_scan = true;
    std::uint64_t window_limit = 0, inflight_limit = 0, tick = 0;
    std::atomic<std::uint64_t> inflight{0}; // read buffers in flight, bytes
    // Per member slot: reads in flight, and the device byte where its last read ended (RAID10 choice).
    std::unique_ptr<std::atomic<std::uint32_t>[]> member_reads;
    std::unique_ptr<std::atomic<std::uint64_t>[]> last_end;
    // Consecutive shard reads per copy (at most ten members). Approximate
    // under concurrent issue, like last_end. Never controls admission.
    std::array<std::atomic<unsigned>, 10> mirror_runs{};
    io::buffer_pool buffers;
    mutable std::atomic<std::uint64_t> member_requests{0}, hits{0}, prefetched{0}, dropped{0}, degraded{0}, retries{0},
        guarded{0};
};
} // namespace tau::shora
