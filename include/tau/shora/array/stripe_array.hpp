#pragma once
#include <tau/shora/device/zoned_device.hpp>
#include <tau/shora/meta/checkpoint_store.hpp>
#include <tau/shora/meta/paged_index.hpp>

namespace tau::shora
{
enum class stripe_verification
{
    on_commit,
    on_read
};

struct stripe_zone_report
{
    std::uint64_t generation = 0;
    std::uint64_t start = 0, length = 0, capacity = 0, wp = 0;
    zone_state state = zone_state::empty;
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
};

// Physical full stripes plus replicated HDD partial tails. RFCs 0003/0004.
class stripe_array
{
public:
    stripe_array(
        checkpoint_store store,
        std::vector<std::shared_ptr<zoned_device>> devices,
        std::uint32_t logical_zones,
        std::uint32_t stripe_unit = 4096,
        bool rotate = false
    );
    stripe_array(checkpoint_store store, std::vector<std::shared_ptr<zoned_device>> devices);
    std::vector<stripe_zone_report> report_zones() const;
    byte_buffer read(std::uint64_t lba, std::uint32_t blocks) const;
    void write(std::uint64_t lba, std::span<const std::uint8_t> bytes);
    std::uint64_t append(std::uint32_t zone, std::span<const std::uint8_t> bytes);
    void manage(std::uint32_t zone, zone_op operation);
    void flush() const;
    void scrub() const;
    void repair_zone(std::uint32_t zone);
    void begin_maintenance(stripe_maintenance_kind kind);
    bool step_maintenance(std::size_t max_bytes = 1024 * 1024);
    void pause_maintenance(bool paused);
    void cancel_maintenance();
    std::optional<stripe_maintenance> maintenance_status() const;
    void create_volume(const std::string& id, std::uint32_t zones);
    // Atomically claim an otherwise empty group (used by pool bootstrap).
    void initialize_volumes(const std::map<std::string, std::uint32_t>& volumes);
    void grow_pool(std::uint32_t zones);
    void grow_volume(const std::string& id, std::uint32_t zones);
    stripe_zone_report report_volume_zone(const std::string& id, std::uint64_t zone) const;
    std::vector<stripe_zone_report> report_volume(const std::string& id) const;
    std::vector<std::string> volume_ids() const;
    // Exclusive in-process view. Mutations of its zones require this capability;
    // releasing it permits another view to recover the volume's current state.
    std::shared_ptr<void> acquire_volume(const std::string& id);
    byte_buffer read_volume(const std::string& id, std::uint64_t lba, std::uint32_t blocks) const;

    struct index_update
    {
        std::string id;
        std::span<const paged_index::index_change> changes;
        byte_buffer context;
    };

    void write_volume(
        const std::string& id,
        std::uint64_t lba,
        std::span<const std::uint8_t> bytes,
        const std::shared_ptr<void>& lease = {},
        const index_update* update = nullptr,
        stripe_verification verification = stripe_verification::on_commit
    );
    std::uint64_t append_volume(
        const std::string& id,
        std::uint32_t zone,
        std::span<const std::uint8_t> bytes,
        const std::shared_ptr<void>& lease = {}
    );
    void manage_volume(
        const std::string& id,
        std::uint32_t zone,
        zone_op operation,
        const std::shared_ptr<void>& lease = {}
    );
    // CMR index arenas share the native checkpoint and its writer lease.
    void create_index(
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
    byte_buffer index_context(const std::string& id) const;
    paged_index::statistics index_stats(const std::string& id) const;
    void set_index_cache_pages(const std::string& id, std::size_t pages);
    std::optional<paged_index::statistics> checksum_stats() const;
    std::uint64_t index_limit(const std::string& id) const;
    void index_apply(
        const std::string& owner,
        const std::string& id,
        std::span<const paged_index::index_change> changes,
        std::optional<byte_buffer> context,
        const std::shared_ptr<void>& lease
    );
    bool writable() const;
    void begin_replacement(const std::map<std::uint32_t, stripe_replacement>& replacements);
    // One stripe-work quantum, including incremental verification. Zoned data
    // I/O <= (members + 2) * max_bytes; tails/checkpoints have separate bounds.
    bool step_rebuild(std::size_t max_bytes = 1024 * 1024);
    void pause_rebuild(bool paused);
    std::optional<stripe_rebuild> rebuild_status() const;
    bool redundancy_restored() const;
    std::uint64_t checkpoint_sequence() const;

    std::uint32_t block_size() const
    {
        return geometry_.block_size;
    }

    stripe_group_info group_info() const;
    // Prepared reads are valid while the owning export holds its volume lease
    // and excludes mutations until the batch completes.
    std::function<byte_buffer()> prepare_stripe_read(
        const std::string& volume,
        std::uint64_t lba,
        std::uint32_t sectors
    ) const;
    // Opt in for mounted exports. Scrub, rebuild and commit verification always read media.
    void enable_fragment_cache();
    std::uint64_t stripe_bytes() const;
    static std::size_t indexed_write_limit(std::uint64_t stripe_bytes);
    std::size_t stripe_io_limit() const;
    std::size_t stripe_write_limit(stripe_verification verification = stripe_verification::on_commit) const;

    const std::string& identity() const
    {
        return store_.incarnation();
    }

private:
    friend class storage_pool;
    friend class block_volume;
    std::function<byte_buffer()> record_read(
        const std::string& volume,
        std::uint64_t lba,
        std::uint32_t sectors,
        bool verify_shard = false
    ) const;
    static constexpr std::uint32_t no_band = UINT32_MAX;

    struct zone_mapping
    {
        std::uint32_t logical = 0; // Stable checksum key namespace, including remapped copies.
        std::size_t sealed = 0;    // Version 5 stores a count, never an in-memory checksum vector.
        std::uint64_t generation = 0;
        zone_state state = zone_state::empty;
        std::uint32_t band = no_band;
        byte_buffer tail;
        std::uint64_t tail_version = 0;
    };
    struct fragment_cache;
    std::shared_ptr<fragment_cache> fragment_cache_;
    std::uint32_t read_member(const zone_mapping& zone, std::size_t stripe, std::uint32_t logical) const;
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

    // Scratch is never authoritative before the atomic mapping publication.
    // Restart discards this cursor and rechecks/recopies the unfinished zone.
    struct maintenance_scan
    {
        std::uint32_t zone = 0, band = no_band, scratch = no_band;
        std::uint64_t generation = 0;
        std::size_t stripes = 0, cursor = 0;
        bool verifying = false;
        std::string last_scrubbed_index{};
        paged_index::scrub_cursor index_cursor{};
    };

    std::optional<maintenance_scan> maintenance_scan_;
    physical_geometry geometry_;
    std::uint32_t physical_zones_ = 0, unit_ = 0;
    std::vector<zone_mapping> zones_;
    std::map<std::string, std::vector<std::uint32_t>> volumes_;

    struct index_state
    {
        std::string owner;
        std::uint64_t offset = 0;
        std::uint32_t pages = 0;
        byte_buffer root;
        std::unique_ptr<paged_index> tree;
    };

    std::map<std::string, index_state> indexes_;
    bool compact_tails_ = false, rotate_ = false;
    std::uint32_t physical_slot(std::size_t stripe, std::uint32_t logical) const;
    std::vector<byte_buffer> physical_shards(std::size_t stripe, std::span<const std::uint8_t> bytes) const;
    static constexpr const char* checksum_index = "native/checksums";
    std::size_t stripe_count(const zone_mapping& zone) const;
    std::uint64_t checksum_limit() const;
    std::uint32_t checksum_slots() const;
    std::uint64_t checksum_key(std::uint32_t zone, std::size_t stripe, std::uint32_t slot) const;
    bool checksum_ready() const;
    void create_checksum_index();
    std::vector<std::uint32_t> stripe_checksums(const zone_mapping& zone, std::size_t stripe) const;
    void persist_checksums(
        std::uint32_t zone,
        std::size_t first,
        const std::vector<std::vector<std::uint32_t>>& sums,
        const std::function<void()>& finish = {}
    );
    paged_index::root_publisher index_publisher(const std::string& id, std::function<void()> commit = {});
    const index_state& index(const std::string& id) const;
    std::map<std::string, std::weak_ptr<void>> volume_leases_;
    mutable std::mutex mutex_;
    bool poisoned_ = false;
    std::uint64_t capacity_blocks() const;
    std::uint64_t zone_blocks() const;
    std::uint64_t valid_bytes(const zone_mapping& zone) const;
    std::uint64_t write_pointer(const zone_mapping& zone) const;
    bool can_write() const;
    void attach(std::vector<std::shared_ptr<zoned_device>> devices);
    byte_buffer encode(const std::vector<zone_mapping>& zones) const;
    void decode();
    void validate(const std::vector<zone_mapping>& zones) const;
    void publish(std::vector<zone_mapping> zones, const checkpoint_store::dependent_writes* data = nullptr);
    void read_stripe_range(
        const zone_mapping& zone,
        std::size_t stripe,
        std::size_t offset,
        std::span<std::uint8_t> output
    ) const;
    byte_buffer read_stripe(
        const zone_mapping& zone,
        std::size_t stripe,
        bool require_all = false,
        std::uint32_t exclude = UINT32_MAX
    ) const;
    void write_stripe(
        std::uint32_t band,
        std::size_t stripe,
        const std::vector<byte_buffer>& shards,
        stripe_verification verification = stripe_verification::on_commit
    );
    bool reclaim(bool one_operation = false, std::uint32_t keep_open = no_band);
    void ensure_band(std::uint32_t zone, bool force = false);
    void authorize_zone(std::uint32_t zone, const std::shared_ptr<void>& lease) const;
    void write_locked(
        std::uint64_t lba,
        std::span<const std::uint8_t> bytes,
        const std::shared_ptr<void>& lease = {},
        const index_update* update = nullptr,
        stripe_verification verification = stripe_verification::on_commit
    );
    byte_buffer read_locked(std::uint64_t lba, std::uint32_t blocks) const;
    stripe_zone_report volume_zone_report(const std::vector<std::uint32_t>& extents, std::size_t zone) const;
    void manage_locked(std::uint32_t zone, zone_op operation, const std::shared_ptr<void>& lease = {});
    const std::vector<std::uint32_t>& volume(const std::string& id) const;
    std::vector<std::uint32_t> allocate(std::uint32_t count) const;
    void publish_volumes(std::map<std::string, std::vector<std::uint32_t>> volumes);
    std::uint64_t tail_record_size() const;
    std::uint64_t tail_region_size() const;
    byte_buffer encode_tail(std::uint32_t index, const zone_mapping& z) const;
    std::uint64_t tail_offset(std::uint32_t index, const zone_mapping& z) const;
    void persist_tail(std::uint32_t zone, const zone_mapping& mapping);
    byte_buffer recover_tail(
        std::uint32_t zone,
        const zone_mapping& mapping,
        std::uint32_t length,
        std::uint32_t checksum,
        bool require_all = false
    ) const;
    byte_buffer encode_rebuild(const stripe_rebuild& job) const;
    stripe_rebuild decode_rebuild(decoder& decoder) const;
    byte_buffer encode_maintenance() const;
    void decode_maintenance(decoder& decoder);
    void repair_tail_member(std::uint32_t zone, std::uint32_t member);
    bool pending_target(std::uint32_t zone, std::uint32_t member) const;
};
} // namespace tau::shora
