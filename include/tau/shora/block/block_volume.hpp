#pragma once
#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/array/translated_volume.hpp>
#include <tau/shora/cache/record_cache.hpp>

#include <memory>

namespace tau::shora
{
class storage_pool;

struct block_gc_status
{
    std::uint32_t victim;
    std::uint64_t cursor;
    std::uint32_t live;
};

struct block_gc_step
{
    std::uint32_t scanned = 0, copied = 0, finished = 0;
    bool active = false, reclaimed = false;
};

struct block_recovery_stats
{
    bool checkpointed = false;
    // Recovery reads the durable map only; it never replays native records (S1-8b).
    std::uint64_t records_read = 0;
    // Record slots past the durable map's summary that recovery accounted as dead space, finish
    // padding included. Nonzero only after a crash left a data group ahead of the map.
    std::uint64_t dead_records = 0;
};

// Bounded conventional translation over an exclusively leased native volume.
// Native zones hold the payload. In v4 the durable COW map also owns its record headers.
//
// Durability (RFC 0023 2.3, docs/durability.md): a write or discard completes without a commit.
// flush() makes every completed one durable; after power loss each 4 KiB block holds its value at
// the last completed flush, a later completed value or an in-flight one. A FUA request is a request
// followed by flush(). Destruction issues no I/O; the owner of the shared array or pool closes it.
// GC never resets a segment the durable map references (B1). After a crash, records the durable map
// never published are dead space. The volume's mutex_ is lock rank L2 for a user volume and L3c for
// the pool catalog (RFC 0023 6.1).
class block_volume
{
public:
    static constexpr std::uint32_t block_size = translated_block_size;
    // A 4Kn record has a 4 KiB header and 4 KiB payload. 128 records fit
    // into a single 1 MiB native transaction even on this largest geometry.
    static constexpr unsigned max_joined_blocks = 128;
    static constexpr unsigned max_scattered_blocks = 32;
    block_volume(
        std::shared_ptr<stripe_array> array,
        std::string id,
        std::uint64_t blocks,
        bool packed = false,
        std::uint32_t map_reserve_mib = 0
    );
    block_volume(std::shared_ptr<stripe_array> array, std::string id);
    block_volume(std::shared_ptr<storage_pool> pool, std::string id, std::uint64_t blocks, bool packed = false);
    block_volume(std::shared_ptr<storage_pool> pool, std::string id);

    std::uint64_t blocks() const
    {
        return blocks_;
    }

    unsigned io_limit_blocks() const
    {
        return io_limit_;
    }

    unsigned join_limit_blocks() const
    {
        return join_limit_;
    }

    std::optional<paged_index::statistics> map_stats() const;
    void set_map_cache_pages(std::size_t pages);
    block_recovery_stats recovery_stats() const;
    byte_buffer read(std::uint64_t lba, std::uint32_t count) const;
    // The caller keeps this volume alive through completion. A concurrent
    // remap or a bad record is retried through the locked reconstruction path.
    std::function<byte_buffer()> prepare_read(std::uint64_t lba) const;
    void write(std::uint64_t lba, std::span<const std::uint8_t> bytes);
    void discard(std::uint64_t lba, std::uint32_t count);
    // False defers the entire logical request; no user record was appended.
    // It may settle one full zone or start reclamation. Drive step_gc and retry.
    bool try_write(std::uint64_t lba, std::span<const std::uint8_t> bytes);
    // Join ready writes on one checkpoint-owning array. Large runs must be contiguous.
    // False leaves the original requests available for individual submission.
    bool try_join_write(
        std::uint64_t lba,
        std::span<const std::uint8_t> bytes,
        std::span<const std::uint64_t> addresses = {}
    );
    bool try_discard(std::uint64_t lba, std::uint32_t count);
    bool start_gc();
    std::optional<block_gc_status> gc_status() const;
    block_gc_step step_gc(std::uint32_t max_scan = 256, std::uint32_t max_copy = 1);
    void cancel_gc();
    void flush() const;
    void scrub() const;
    enum class cache_admission
    {
        all,
        random // Skip contiguous transfers >= 128 KiB and forward stream continuations.
    };
    // Each attachment starts cold. Detach needs no draining: HDD is authoritative.
    void set_cache(std::shared_ptr<record_cache> cache, cache_admission policy = cache_admission::all);
    bool writable() const;
    std::optional<stripe_rebuild> rebuild_status() const;
    bool step_rebuild(std::size_t max_bytes = 1_MiB);
    void pause_rebuild(bool paused);
    std::optional<stripe_maintenance> maintenance_status() const;
    bool step_maintenance(std::size_t max_bytes = 1_MiB);
    void pause_maintenance(bool paused);
    // Copies current records durably before resetting one victim zone.
    bool gc();

private:
    struct block_map_entry
    {
        std::uint64_t sequence = 0;
        std::uint32_t zone = 0, slot = 0;
        bool discarded = false;
        std::uint32_t checksum = 0;
        bool operator==(const block_map_entry&) const = default;
    };

    struct version_record
    {
        std::uint64_t sequence = 0, lba = 0;
        bool discarded = false;
        byte_buffer data;
    };

    std::shared_ptr<stripe_array> array_;
    std::shared_ptr<storage_pool> pool_;
    std::string id_;
    std::shared_ptr<record_cache> cache_;
    std::string cache_owner_, cache_attachment_;
    cache_admission admission_ = cache_admission::all;
    mutable std::optional<std::uint64_t> next_read_;
    std::optional<std::uint64_t> next_write_;
    byte_buffer read_locked(std::uint64_t lba, std::uint32_t count, bool use_cache) const;
    bool admit_record(std::optional<std::uint64_t>& next, std::uint64_t lba, std::uint32_t count) const;
    std::optional<byte_buffer> cached(std::uint64_t lba, const block_map_entry& entry) const;
    void cache_copy(std::uint64_t lba, const block_map_entry& entry, std::span<const std::uint8_t> data) const;
    std::shared_ptr<void> lease_;
    std::vector<stripe_zone_report> zones_;
    std::vector<std::uint32_t> used_, live_;

    struct gc_progress
    {
        std::uint32_t victim;
        std::uint64_t cursor = 0;
    };

    std::optional<gc_progress> gc_;
    std::uint64_t reclaimed_ = 0;
    std::uint64_t dead_records_ = 0;
    std::uint64_t blocks_ = 0;
    bool packed_ = false;
    unsigned io_limit_ = 32, join_limit_ = max_joined_blocks;
    block_map_entry map_entry(std::uint64_t lba) const;
    static paged_index::index_payload map_value(const block_map_entry& entry);
    static block_map_entry map_decode(const paged_index::index_payload& value);
    void map_apply(
        std::span<const paged_index::index_change> changes,
        std::uint64_t sequence,
        const std::vector<std::uint32_t>* used = nullptr,
        const std::vector<std::uint32_t>* live = nullptr
    );
    byte_buffer map_checkpoint(
        std::uint64_t sequence,
        const std::vector<std::uint32_t>& used,
        const std::vector<std::uint32_t>& live
    ) const;
    bool map_writable() const;
    byte_buffer map_context() const;
    void create_map(std::uint64_t blocks, std::uint32_t reserve_mib);
    std::uint32_t sector_ = 0, record_sectors_ = 0, slots_ = 0;
    std::uint64_t sequence_ = 0;
    bool poisoned_ = false;
    mutable std::mutex mutex_;
    void initialize(std::optional<std::uint64_t> count, std::uint32_t reserve_mib = 0);
    std::vector<stripe_zone_report> native_report() const;
    byte_buffer native_read(std::uint64_t lba, std::uint32_t blocks) const;
    std::uint64_t native_append(std::uint32_t zone, std::span<const std::uint8_t> bytes);
    void native_manage(std::uint32_t zone, zone_op op);
    bool native_writable() const;
    void geometry();
    void bounds(std::uint64_t lba, std::uint32_t count) const;
    void can_modify() const;
    byte_buffer header(std::uint64_t blocks) const;
    byte_buffer encode_record(const version_record& record) const;
    version_record decode_record(std::span<const std::uint8_t> bytes, std::optional<std::uint32_t> expected = {}) const;
    version_record decode_mapped(
        std::span<const std::uint8_t> bytes,
        std::uint64_t lba,
        const block_map_entry& entry
    ) const;
    version_record read_record(std::uint64_t lba, const block_map_entry& entry) const;
    void recover();
    byte_buffer recovery_checkpoint(
        std::uint64_t sequence,
        const std::vector<std::uint32_t>& used,
        const std::vector<std::uint32_t>& live
    ) const;
    void recover_checkpointed(std::span<const std::uint8_t> context);
    bool settle_one();
    bool finish_zone(std::uint32_t zone);
    std::uint64_t foreground_space() const;
    std::uint32_t destination(std::uint32_t exclude, bool reserve) const;
    void append_records(
        std::uint32_t zone,
        std::uint64_t lba,
        std::span<const std::uint8_t> data,
        std::uint32_t count,
        bool discarded,
        bool populate,
        std::span<const std::uint64_t> addresses = {}
    );
    bool try_mutate(std::uint64_t lba, std::span<const std::uint8_t> data, std::uint32_t count, bool discarded);
    bool start_gc_locked();
    block_gc_step step_gc_locked(std::uint32_t max_scan, std::uint32_t max_copy);
};
} // namespace tau::shora
