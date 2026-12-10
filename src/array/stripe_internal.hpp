#pragma once
#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/array/translated_volume.hpp>
#include <tau/shora/device/member_phase.hpp>

#include <algorithm>
#include <bit>
#include <set>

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
// of the table exists (S1-7b). The zone lock and the write-back fields arrive with the increments that
// use them (S1-11, S1-12b).
struct stripe_array::zone_runtime
{
    // Moved only when the table is rebuilt; a copy does not compile.
    zone_runtime() = default;
    zone_runtime(const zone_runtime&) = delete;
    zone_runtime& operator=(const zone_runtime&) = delete;
    zone_runtime(zone_runtime&&) = default;
    zone_runtime& operator=(zone_runtime&&) = default;
    ~zone_runtime() = default;

    zone_mapping current; // completed state
    // What the last durable commit (journal transaction or checkpoint) records for this zone (4.4);
    // the next zone_delta starts from it.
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
    // A reset or finish is committing synchronously (5.4); admission waits for it to clear. Under the
    // array mutex (until S1-11) no request ever observes it set.
    bool busy = false;

    void commit()
    {
        committed_generation = current.generation;
        committed_sealed = static_cast<std::uint32_t>(current.sealed);
        committed_tail = static_cast<std::uint32_t>(current.tail.size());
        committed_band = current.band;
        committed_state = current.state;
        dirty = false;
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
