#pragma once
#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/array/translated_volume.hpp>
#include <tau/shora/device/member_phase.hpp>

#include <algorithm>
#include <bit>
#include <condition_variable>
#include <set>
#include <thread>

// Internal to src/array; not a public header.
namespace tau::shora
{
// Largest single member transfer and per-member copy budget.
inline constexpr std::size_t max_io = 1_MiB;
inline constexpr std::size_t member_transfer = 2_MiB;

// Native checkpoint format (RFC 0023 3.1, 3.3). Feature bits replace what v6 and v7 meant by their
// version numbers.
inline constexpr std::uint32_t native_format_version = 8;
inline constexpr std::uint32_t feature_compact_tails = 1U << 0;
inline constexpr std::uint32_t feature_rotate = 1U << 1;
// Journal region bounds (3.2): 1 MiB aligned, default clamp(free / 4, 4 MiB, 1 GiB).
inline constexpr std::uint64_t journal_alignment = 1_MiB;
inline constexpr std::uint64_t journal_min_bytes = 4_MiB;
inline constexpr std::uint64_t journal_max_bytes = 1_GiB;
// Logical open/active cap when the device reports no limit (3.3).
inline constexpr std::uint32_t unlimited_logical_cap = 128;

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
    // The tail or generation changed since the durable checkpoint. Otherwise the current tail is the
    // referenced record's.
    bool tail_changed = false;
    bool dirty = false;
    // A write's stripes, a reset, a finish or a remap is in progress (5.4); admission waits on `idle`
    // until it clears. Until the ticket pipeline (S1-12a) a write holds it across its member writes.
    bool busy = false;
    // What the next zone_delta carries (4.4), filled at completion: the tail bytes added since the
    // capture, or the whole tail once stripes sealed or the generation changed, and the shard CRCs of
    // the stripes sealed since then. A capture swaps them out.
    byte_buffer journal_tail;
    std::vector<std::uint32_t> pending_sums;
    std::uint32_t tail_crc = 0; // crc32c(current.tail), kept at completion so a capture never hashes

    // The tail changed by a completion that started from `before` (the zone's state at admission):
    // keeps journal_tail, tail_crc and tail_changed. A replaced tail is journaled whole.
    void completed_tail(std::size_t before_length, bool replaced, std::uint32_t crc)
    {
        if (replaced)
        {
            journal_tail = current.tail;
        }
        else
        {
            journal_tail.insert(
                journal_tail.end(),
                current.tail.begin() + static_cast<std::ptrdiff_t>(before_length),
                current.tail.end()
            );
        }
        tail_crc = crc;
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
        committed_tail = static_cast<std::uint32_t>(current.tail.size());
        committed_band = current.band;
        committed_state = current.state;
        dirty = false;
        journal_tail.clear();
        pending_sums.clear();
    }

    // After the tail or the generation changed. T2: a non-empty tail takes the version after the
    // referenced one, the slot the durable checkpoint does not reference, however many checkpoint
    // attempts fail before one is durable. T1: an emptied tail keeps its version.
    void change_tail()
    {
        tail_changed = true;
        if (!current.tail.empty())
        {
            current.tail_version = checked_add(referenced.version, 1);
        }
    }

    // A durable checkpoint now references the current tail; its slot was written with it.
    void checkpointed()
    {
        commit();
        if (tail_changed)
        {
            referenced = {
                .generation = current.generation,
                .version = current.tail_version,
                .length = static_cast<std::uint32_t>(current.tail.size()),
                .checksum = crc32c(current.tail),
            };
            tail_changed = false;
        }
    }
};

// Everything the lock split adds beside zones, bands and indexes (RFC 0023 6.1, S1-11).
struct stripe_array::concurrency
{
    ranked_mutex jobs{lock_rank::array_jobs};          // L3d: administration and jobs, across I/O
    ranked_mutex commit{lock_rank::array_commit};      // L3e: the one commit or checkpoint in flight
    ranked_shared_mutex state{lock_rank::array_state}; // L4: zone table shape, captures (state_lock_)

    // L8 (journal_pending) and what it guards.
    ranked_mutex pending{lock_rank::journal_pending};
    // Signals every change below: durability, admission, operations, commit requests, stop.
    std::condition_variable_any changed;
    // Completion numbers (4.4): every in-place mutation completes one. Without staging (before S1-12b)
    // every completed request is represented in the state a capture takes, so a commit advances
    // `durable` to the `completed` it captured.
    std::uint64_t completed = 0, durable = 0;
    std::uint64_t requested = 0;     // threaded mode: the highest completion a FLUSH or FUA waits for
    std::uint64_t journal_bytes = 0; // pending journal state, for commit_soft_bytes
    std::chrono::steady_clock::time_point dirty_since{}; // oldest uncommitted completion
    std::vector<std::uint32_t> dirty_zones;              // zones changed since the last capture
    // Per member slot: data written to its volatile cache, by completed writes, since the last barrier
    // (J1). Marked when the writes have completed, taken by the barrier before it flushes.
    std::vector<bool> data_dirty;
    std::uint32_t open_zones = 0, active_zones = 0; // logical counts that admission checks
    std::size_t operations = 0;                     // foreground requests in progress
    bool admission_closed = false;                  // a job or administration is draining them
    bool committing = false;                        // a captured transaction is being committed
    bool threaded = false;                          // a commit thread runs the commits (7.4)
    bool stop = false;                              // the commit thread must exit
    stripe_concurrency_stats stats;
    std::thread committer;
};

// A foreground request (S1-11): enters only while no job drains, and is counted until it ends, so a
// job or administration change never runs beside a request in progress (J5a).
class stripe_array::operation
{
public:
    explicit operation(const stripe_array& array)
        : sync_(*array.sync_)
    {
        std::unique_lock lock(sync_.pending);
        sync_.changed.wait(lock, [&] { return !sync_.admission_closed || array.poisoned_; });
        ++sync_.operations;
    }

    operation(const operation&) = delete;
    operation& operator=(const operation&) = delete;
    operation(operation&&) = delete;
    operation& operator=(operation&&) = delete;

    ~operation()
    {
        {
            const std::scoped_lock lock(sync_.pending);
            --sync_.operations;
        }
        sync_.changed.notify_all();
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
    explicit exclusive_section(const stripe_array& array)
        : sync_(*array.sync_)
        , jobs_(sync_.jobs)
    {
        {
            std::unique_lock lock(sync_.pending);
            sync_.admission_closed = true;
            sync_.changed.wait(lock, [&] { return sync_.operations == 0; });
        }
        commit_ = std::unique_lock(sync_.commit);
        state = std::unique_lock(sync_.state);
    }

    exclusive_section(const exclusive_section&) = delete;
    exclusive_section& operator=(const exclusive_section&) = delete;
    exclusive_section(exclusive_section&&) = delete;
    exclusive_section& operator=(exclusive_section&&) = delete;

    ~exclusive_section()
    {
        {
            const std::scoped_lock lock(sync_.pending);
            sync_.admission_closed = false;
        }
        sync_.changed.notify_all();
    }

private:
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

// Cache only verified, sealed shards used for partial reads. Each set owns its
// lock so two workers fetching the same shard share one physical read.
struct stripe_array::fragment_cache
{
    struct stripe_slot
    {
        std::mutex mutex;
        std::shared_ptr<zoned_device> device;
        std::uint64_t address = 0, generation = 0;
        std::uint32_t zone = 0, checksum = 0;
        byte_buffer shard;
    };

    explicit fragment_cache(std::size_t unit)
        : slots(std::min<std::size_t>(4096, (32U << 20) / unit))
    {
    }

    std::vector<stripe_slot> slots;

    byte_buffer read(
        const std::shared_ptr<zoned_device>& device,
        std::uint32_t member,
        std::uint32_t zone,
        std::uint64_t generation,
        std::uint64_t address,
        std::size_t unit,
        std::uint32_t checksum,
        std::size_t offset,
        std::size_t length
    )
    {
        auto& slot = slots[(address / unit + 997ULL * member) % slots.size()];
        std::scoped_lock lock(slot.mutex);
        if (slot.device != device || slot.address != address || slot.zone != zone || slot.generation != generation
            || slot.checksum != checksum)
        {
            auto shard = device->read(address, unit);
            require(shard.size() == unit && crc32c(shard) == checksum, errc::corrupt, "invalid native data shard");
            slot.shard = std::move(shard);
            slot.device = device;
            slot.address = address;
            slot.zone = zone;
            slot.generation = generation;
            slot.checksum = checksum;
        }
        return {slot.shard.begin() + offset, slot.shard.begin() + offset + length};
    }
};
} // namespace tau::shora
