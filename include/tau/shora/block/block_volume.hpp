#pragma once
#include <tau/shora/raid/stripe_array.hpp>
#include <tau/shora/cache/record_cache.hpp>
#include <memory>

namespace tau::shora {
class NativePool;
struct BlockGcStatus { std::uint32_t victim; std::uint64_t cursor; std::uint32_t live; };
struct BlockGcStep {
    std::uint32_t scanned = 0, copied = 0, finished = 0;
    bool active = false, reclaimed = false;
};
struct BlockRecoveryStats { bool checkpointed = false; std::uint64_t records_read = 0; };
// Bounded conventional translation over an exclusively leased native volume.
// Native zones hold the payload. In v4 the durable COW map also owns its record headers.
class BlockVolume {
public:
    static constexpr std::uint32_t block_size = 4096;
    // A 4Kn record has a 4 KiB header and 4 KiB payload. 128 records fit
    // into a single 1 MiB native transaction even on this largest geometry.
    static constexpr unsigned max_joined_blocks = 128;
    static constexpr unsigned max_scattered_blocks = 32;
    static constexpr std::uint64_t max_blocks = 1024 * 1024;
    BlockVolume(std::shared_ptr<NativeArray> array, std::string id, std::uint64_t blocks, bool paged = false, bool checkpointed = false, bool packed = false);
    BlockVolume(std::shared_ptr<NativeArray> array, std::string id);
    BlockVolume(std::shared_ptr<NativePool> pool, std::string id, std::uint64_t blocks, bool paged = false, bool checkpointed = false, bool packed = false);
    BlockVolume(std::shared_ptr<NativePool> pool, std::string id);
    static bool has_header(std::span<const std::uint8_t> sector, const std::string& volume);
    std::uint64_t blocks() const { return blocks_; }
    unsigned io_limit_blocks() const { return io_limit_; }
    unsigned join_limit_blocks() const { return join_limit_; }
    std::optional<PagedIndex::Stats> map_stats() const;
    void set_map_cache_pages(std::size_t pages);
    BlockRecoveryStats recovery_stats() const;
    Bytes read(std::uint64_t lba, std::uint32_t count) const;
    // The caller keeps this volume alive through completion. A concurrent
    // remap or a bad record is retried through the locked reconstruction path.
    std::function<Bytes()> prepare_read(std::uint64_t lba) const;
    void write(std::uint64_t lba, std::span<const std::uint8_t> bytes);
    void discard(std::uint64_t lba, std::uint32_t count);
    // False defers the entire logical request; no user record was appended.
    // It may settle one full zone or start reclamation. Drive step_gc and retry.
    bool try_write(std::uint64_t lba, std::span<const std::uint8_t> bytes);
    // Join ready writes on one checkpoint-owning array. Large runs must be contiguous.
    // False leaves the original requests available for individual submission.
    bool try_join_write(std::uint64_t lba, std::span<const std::uint8_t> bytes,
                        std::span<const std::uint64_t> addresses = {});
    bool try_discard(std::uint64_t lba, std::uint32_t count);
    bool start_gc();
    std::optional<BlockGcStatus> gc_status() const;
    BlockGcStep step_gc(std::uint32_t max_scan = 256, std::uint32_t max_copy = 1);
    void cancel_gc();
    void flush() const;
    void scrub() const;
    // Each attachment starts cold. Detach needs no draining: HDD is authoritative.
    void set_cache(std::shared_ptr<RecordCache> cache);
    bool writable() const;
    std::optional<NativeRebuild> rebuild_status() const;
    bool step_rebuild(std::size_t max_bytes = 1024 * 1024);
    void pause_rebuild(bool paused);
    std::optional<NativeMaintenance> maintenance_status() const;
    bool step_maintenance(std::size_t max_bytes = 1024 * 1024);
    void pause_maintenance(bool paused);
    // Copies current records durably before resetting one victim zone.
    bool gc();
private:
    struct Entry {
        std::uint64_t sequence = 0;
        std::uint32_t zone = 0, slot = 0;
        bool discarded = false;
        std::uint32_t checksum = 0;
    };
    struct Record { std::uint64_t sequence = 0, lba = 0; bool discarded = false; Bytes data; };
    std::shared_ptr<NativeArray> array_;
    std::shared_ptr<NativePool> pool_;
    std::string id_;
    std::shared_ptr<RecordCache> cache_;
    std::string cache_owner_, cache_attachment_;
    std::optional<Bytes> cached(std::uint64_t lba, const Entry& entry) const;
    void cache_copy(std::uint64_t lba, const Entry& entry, std::span<const std::uint8_t> data) const;
    std::shared_ptr<void> lease_;
    std::vector<NativeZoneReport> zones_;
    std::vector<std::uint32_t> used_, live_;
    struct Gc { std::uint32_t victim; std::uint64_t cursor = 0; };
    std::optional<Gc> gc_;
    std::uint64_t reclaimed_ = 0;
    std::vector<Entry> map_;
    std::uint64_t blocks_ = 0;
    bool packed_ = false;
    unsigned io_limit_ = 32, join_limit_ = max_joined_blocks;
    bool paged_ = false;
    bool checkpointed_ = false;
    std::uint64_t recovered_records_ = 0;
    // At most one native append can precede a failed map publication. Reads
    // after degraded recovery retain that bounded suffix without HDD writes.
    std::map<std::uint64_t,Entry> recovery_overlay_;
    Entry map_entry(std::uint64_t lba) const;
    static PagedIndex::Value map_value(const Entry& entry);
    static Entry map_decode(const PagedIndex::Value& value);
    void map_apply(std::span<const PagedIndex::Change> changes, std::uint64_t sequence,
                   const std::vector<std::uint32_t>* used = nullptr, const std::vector<std::uint32_t>* live = nullptr);
    Bytes map_checkpoint(std::uint64_t sequence, const std::vector<std::uint32_t>& used, const std::vector<std::uint32_t>& live) const;
    bool map_writable() const;
    Bytes map_context() const;
    void create_map(std::uint64_t blocks);
    std::uint32_t sector_ = 0, record_sectors_ = 0, slots_ = 0;
    std::uint64_t sequence_ = 0;
    bool poisoned_ = false;
    mutable std::mutex mutex_;
    void initialize(std::optional<std::uint64_t> blocks);
    std::vector<NativeZoneReport> native_report() const;
    Bytes native_read(std::uint64_t lba, std::uint32_t blocks) const;
    std::uint64_t native_append(std::uint32_t zone, std::span<const std::uint8_t> data);
    void native_manage(std::uint32_t zone, ZoneOp op);
    bool native_writable() const;
    void geometry();
    void bounds(std::uint64_t lba, std::uint32_t count) const;
    void can_modify() const;
    Bytes header(std::uint64_t blocks) const;
    Bytes encode_record(const Record& record) const;
    Record decode_record(std::span<const std::uint8_t> bytes, std::optional<std::uint32_t> expected = {}) const;
    Record decode_mapped(std::span<const std::uint8_t> bytes, std::uint64_t lba, const Entry& entry) const;
    Record read_record(std::uint64_t lba, const Entry& entry) const;
    void recover();
    Bytes recovery_checkpoint(std::uint64_t sequence, const std::vector<std::uint32_t>& used,
                              const std::vector<std::uint32_t>& live) const;
    void recover_checkpointed(std::span<const std::uint8_t> context);
    bool settle_one();
    bool finish_zone(std::uint32_t zone);
    std::uint64_t foreground_space() const;
    std::uint32_t destination(std::uint32_t exclude, bool reserve) const;
    void append_records(std::uint32_t zone, std::uint64_t lba,
                        std::span<const std::uint8_t> bytes, std::uint32_t count, bool discarded,
                        std::span<const std::uint64_t> addresses = {});
    bool try_mutate(std::uint64_t lba, std::span<const std::uint8_t> bytes, std::uint32_t count, bool discarded);
    bool start_gc_locked();
    BlockGcStep step_gc_locked(std::uint32_t max_scan, std::uint32_t max_copy);
};
}
