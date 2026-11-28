#pragma once
#include <tau/shora/meta/checkpoint_store.hpp>
#include <tau/shora/meta/paged_index.hpp>
#include <tau/shora/device/zoned_device.hpp>

namespace tau::shora {
enum class StripeVerification { on_commit, on_read };
struct NativeZoneReport {
    std::uint64_t generation = 0;
    std::uint64_t start = 0, length = 0, capacity = 0, wp = 0;
    ZoneState state = ZoneState::empty;
};
struct NativeGroupInfo {
    RaidConfig config;
    std::vector<std::string> members;
};
struct NativeReplacement {
    std::shared_ptr<Device> metadata;
    std::shared_ptr<ZonedDevice> data;
};
struct NativeRebuild {
    std::uint64_t epoch = 0;
    std::map<std::uint32_t, std::string> targets;
    Bytes done;
    std::uint32_t zone = 0, member = 0;
    std::uint64_t copied_bytes = 0; // Progress hint; never substitutes for readback.
    bool paused = false;
};
enum class NativeMaintenanceKind : std::uint8_t { scrub, rebalance };
struct NativeMaintenance {
    NativeMaintenanceKind kind = NativeMaintenanceKind::scrub;
    std::uint64_t epoch = 0;
    std::uint32_t zone = 0; // Earlier logical zones completed durably.
    bool paused = false;
};
// Physical full stripes plus replicated HDD partial tails. RFCs 0003/0004.
class NativeArray {
public:
    NativeArray(Store store, std::vector<std::shared_ptr<ZonedDevice>> devices,
                std::uint32_t logical_zones, std::uint32_t stripe_unit = 4096, bool paged_checksums = false, bool rotate = false);
    NativeArray(Store store, std::vector<std::shared_ptr<ZonedDevice>> devices);
    std::vector<NativeZoneReport> report_zones() const;
    Bytes read(std::uint64_t lba, std::uint32_t blocks) const;
    void write(std::uint64_t lba, std::span<const std::uint8_t> bytes);
    std::uint64_t append(std::uint32_t zone, std::span<const std::uint8_t> bytes);
    void manage(std::uint32_t zone, ZoneOp operation);
    void flush() const;
    void scrub() const;
    void repair_zone(std::uint32_t zone);
    void begin_maintenance(NativeMaintenanceKind kind);
    bool step_maintenance(std::size_t max_bytes = 1024 * 1024);
    void pause_maintenance(bool paused);
    void cancel_maintenance();
    std::optional<NativeMaintenance> maintenance_status() const;
    void create_volume(const std::string& id, std::uint32_t zones);
    // Atomically claim an otherwise empty group (used by pool bootstrap).
    void initialize_volumes(const std::map<std::string, std::uint32_t>& volumes);
    void grow_pool(std::uint32_t zones);
    void grow_volume(const std::string& id, std::uint32_t zones);
    NativeZoneReport report_volume_zone(const std::string& id, std::uint64_t zone) const;
    std::vector<NativeZoneReport> report_volume(const std::string& id) const;
    std::vector<std::string> volume_ids() const;
    // Exclusive in-process view. Mutations of its zones require this capability;
    // releasing it permits another view to recover the volume's current state.
    std::shared_ptr<void> acquire_volume(const std::string& id);
    Bytes read_volume(const std::string& id, std::uint64_t lba, std::uint32_t blocks) const;
    struct IndexUpdate {
        std::string id;
        std::span<const PagedIndex::Change> changes;
        Bytes context;
    };
    void write_volume(const std::string& id, std::uint64_t lba, std::span<const std::uint8_t> bytes,
                      const std::shared_ptr<void>& lease = {}, const IndexUpdate* update = nullptr,
                      StripeVerification verification = StripeVerification::on_commit);
    std::uint64_t append_volume(const std::string& id, std::uint32_t zone, std::span<const std::uint8_t> bytes, const std::shared_ptr<void>& lease = {});
    void manage_volume(const std::string& id, std::uint32_t zone, ZoneOp operation, const std::shared_ptr<void>& lease = {});
    // CMR index arenas share the native checkpoint and its writer lease.
    void create_index(const std::string& owner, const std::string& id, std::uint64_t limit,
                      std::uint32_t pages, const std::shared_ptr<void>& lease);
    bool prepare_index_step();
    bool has_index(const std::string& id) const;
    bool index_writable(const std::string& id) const;
    std::optional<PagedIndex::Value> index_get(const std::string& id, std::uint64_t key) const;
    Bytes index_context(const std::string& id) const;
    PagedIndex::Stats index_stats(const std::string& id) const;
    void set_index_cache_pages(const std::string& id, std::size_t pages);
    std::optional<PagedIndex::Stats> checksum_stats() const;
    std::uint64_t index_limit(const std::string& id) const;
    void index_apply(const std::string& owner, const std::string& id, std::span<const PagedIndex::Change> changes,
                     std::optional<Bytes> context, const std::shared_ptr<void>& lease);
    bool writable() const;
    void begin_replacement(const std::map<std::uint32_t, NativeReplacement>& replacements);
    // One stripe-work quantum, including incremental verification. Zoned data
    // I/O <= (members + 2) * max_bytes; tails/checkpoints have separate bounds.
    bool step_rebuild(std::size_t max_bytes = 1024 * 1024);
    void pause_rebuild(bool paused);
    std::optional<NativeRebuild> rebuild_status() const;
    bool redundancy_restored() const;
    std::uint64_t checkpoint_sequence() const;
    std::uint32_t block_size() const { return geometry_.block_size; }
    NativeGroupInfo group_info() const;
    // Prepared reads are valid while the owning export holds its volume lease
    // and excludes mutations until the batch completes.
    std::function<Bytes()> prepare_stripe_read(const std::string& volume, std::uint64_t lba, std::uint32_t sectors) const;
    // Opt in for mounted exports. Scrub, rebuild and commit verification always read media.
    void enable_fragment_cache();
    std::uint64_t stripe_bytes() const;
    static std::size_t indexed_write_limit(std::uint64_t stripe_bytes);
    std::size_t stripe_io_limit() const;
    std::size_t stripe_write_limit(StripeVerification verification = StripeVerification::on_commit) const;
    const std::string& identity() const { return store_.incarnation(); }
private:
    friend class NativePool;
    friend class BlockVolume;
    std::function<Bytes()> record_read(const std::string& volume, std::uint64_t lba, std::uint32_t sectors, bool verify_shard = false) const;
    static constexpr std::uint32_t no_band = UINT32_MAX;
    struct ZoneMapping {
        std::uint32_t logical = 0; // Stable checksum key namespace, including remapped copies.
        std::size_t sealed = 0; // Version 5 stores a count, never an in-memory checksum vector.
        std::uint64_t generation = 0;
        ZoneState state = ZoneState::empty;
        std::uint32_t band = no_band;
        std::vector<std::vector<std::uint32_t>> checksums;
        Bytes tail;
        std::uint64_t tail_version = 0;
    };
    struct FragmentCache;
    std::shared_ptr<FragmentCache> fragment_cache_;
    std::uint32_t read_member(const ZoneMapping& zone, std::size_t stripe, std::uint32_t logical) const;
    Store store_;
    std::vector<std::shared_ptr<ZonedDevice>> devices_;
    std::vector<std::shared_ptr<ZonedDevice>> all_devices_;
    std::map<std::string, std::shared_ptr<void>> leases_;
    std::optional<NativeRebuild> rebuild_;
    // Verified scan progress is deliberately volatile: reopening rechecks media.
    struct RebuildScan {
        enum class Phase { prefix, sources, copy, verify };
        std::uint32_t zone = 0, band = no_band, member = 0;
        std::uint64_t generation = 0;
        std::size_t stripes = 0, cursor = 0, prefix = 0;
        Phase phase = Phase::prefix;
    };
    std::optional<RebuildScan> rebuild_scan_;
    std::optional<NativeMaintenance> maintenance_;
    // Scratch is never authoritative before the atomic mapping publication.
    // Restart discards this cursor and rechecks/recopies the unfinished zone.
    struct MaintenanceScan {
        std::uint32_t zone = 0, band = no_band, scratch = no_band;
        std::uint64_t generation = 0;
        std::size_t stripes = 0, cursor = 0;
        bool verifying = false;
        std::string last_scrubbed_index{};
        PagedIndex::ScrubCursor index_cursor{};
    };
    std::optional<MaintenanceScan> maintenance_scan_;
    PhysicalGeometry geometry_;
    std::uint32_t physical_zones_ = 0, unit_ = 0;
    std::vector<ZoneMapping> zones_;
    std::map<std::string, std::vector<std::uint32_t>> volumes_;
    struct Index {
        std::string owner;
        std::uint64_t offset = 0;
        std::uint32_t pages = 0;
        Bytes root;
        std::unique_ptr<PagedIndex> tree;
    };
    std::map<std::string, Index> indexes_;
    bool paged_checksums_ = false, compact_tails_ = false, rotate_ = false;
    std::uint32_t physical_slot(std::size_t stripe, std::uint32_t logical) const;
    std::vector<Bytes> physical_shards(std::size_t stripe, std::span<const std::uint8_t> bytes) const;
    static constexpr const char* checksum_index = "native/checksums";
    std::size_t stripe_count(const ZoneMapping& zone) const;
    std::uint64_t checksum_limit() const;
    bool checksum_ready() const;
    void create_checksum_index();
    std::vector<std::uint32_t> stripe_checksums(const ZoneMapping& zone, std::size_t stripe) const;
    void persist_checksums(std::uint32_t zone, std::size_t first,
                           const std::vector<std::vector<std::uint32_t>>& sums, const std::function<void()>& finish = {});
    PagedIndex::Publisher index_publisher(const std::string& id, std::function<void()> commit = {});
    const Index& index(const std::string& id) const;
    std::map<std::string, std::weak_ptr<void>> volume_leases_;
    mutable std::mutex mutex_;
    bool poisoned_ = false;
    std::uint64_t capacity_blocks() const;
    std::uint64_t zone_blocks() const;
    std::uint64_t valid_bytes(const ZoneMapping& zone) const;
    std::uint64_t write_pointer(const ZoneMapping& zone) const;
    bool can_write() const;
    void attach(std::vector<std::shared_ptr<ZonedDevice>> devices);
    Bytes encode(const std::vector<ZoneMapping>& zones) const;
    void decode();
    void validate(const std::vector<ZoneMapping>& zones) const;
    void publish(std::vector<ZoneMapping> zones, const Store::DependentWrites* data = nullptr);
    void read_stripe_range(const ZoneMapping& zone, std::size_t stripe, std::size_t offset,
                           std::span<std::uint8_t> output) const;
    Bytes read_stripe(const ZoneMapping& zone, std::size_t stripe, bool require_all = false,
                      std::uint32_t exclude = UINT32_MAX) const;
    void write_stripe(std::uint32_t band, std::size_t stripe, const std::vector<Bytes>& shards,
                      StripeVerification verification = StripeVerification::on_commit);
    bool reclaim(bool one_operation = false, std::uint32_t keep_open = no_band);
    void ensure_band(std::uint32_t zone, bool force = false);
    void authorize_zone(std::uint32_t zone, const std::shared_ptr<void>& lease) const;
    void write_locked(std::uint64_t lba, std::span<const std::uint8_t> bytes, const std::shared_ptr<void>& lease = {},
                      const IndexUpdate* update = nullptr,
                      StripeVerification verification = StripeVerification::on_commit);
    Bytes read_locked(std::uint64_t lba, std::uint32_t blocks) const;
    NativeZoneReport volume_zone_report(const std::vector<std::uint32_t>& extents, std::size_t zone) const;
    void manage_locked(std::uint32_t zone, ZoneOp operation, const std::shared_ptr<void>& lease = {});
    const std::vector<std::uint32_t>& volume(const std::string& id) const;
    std::vector<std::uint32_t> allocate(std::uint32_t count) const;
    void publish_volumes(std::map<std::string, std::vector<std::uint32_t>> volumes);
    std::uint64_t tail_record_size() const;
    std::uint64_t tail_region_size() const;
    Bytes encode_tail(std::uint32_t index, const ZoneMapping& z) const;
    std::uint64_t tail_offset(std::uint32_t index, const ZoneMapping& z) const;
    void persist_tail(std::uint32_t zone, const ZoneMapping& mapping);
    Bytes recover_tail(std::uint32_t zone, const ZoneMapping& mapping, std::uint32_t length,
                       std::uint32_t checksum, bool require_all = false) const;
    Bytes encode_rebuild(const NativeRebuild& job) const;
    NativeRebuild decode_rebuild(Decoder& decoder) const;
    Bytes encode_maintenance() const;
    void decode_maintenance(Decoder& decoder);
    void repair_tail_member(std::uint32_t zone, std::uint32_t member);
    bool pending_target(std::uint32_t zone, std::uint32_t member) const;
};
}
