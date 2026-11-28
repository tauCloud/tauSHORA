#pragma once
#include <tau/shora/block/block_volume.hpp>
#include <set>

namespace tau::shora {
struct PoolGroup {
    std::string id;
    RaidConfig config;
    std::uint32_t block_size = 0, zones = 0;
    std::uint64_t zone_blocks = 0, capacity_blocks = 0;
};
struct PoolExtent {
    std::uint32_t group = 0, zone = 0;
    std::uint64_t generation = 0, native_generation = 0;
};
struct PoolVolume {
    std::string uuid;
    std::vector<PoolExtent> extents;
};
struct PoolMove {
    std::string volume;
    std::uint32_t zone = 0;
    PoolExtent destination;
    std::uint64_t source_generation = 0, blocks = 0;
    ZoneState state = ZoneState::empty;
    bool paused = false;
};
struct PoolBalancePlan {
    std::uint64_t sequence = 0, blocks = 0;
    std::string volume;
    std::uint32_t zone = 0, source = 0, target = 0;
};
struct PoolBalance {
    std::uint64_t epoch = 0, completed = 0;
    bool paused = false;
    std::vector<std::string> volumes;
};
// A bounded, HDD-authoritative multi-group directory. The first group protects
// the catalog; each group independently protects its own native data zones.
class NativePool {
public:
    static std::unique_ptr<NativePool> create(std::shared_ptr<NativeArray> anchor, const std::string& name);
    explicit NativePool(std::vector<std::shared_ptr<NativeArray>> groups);
    std::string id() const;
    std::string name() const;
    std::vector<PoolGroup> groups() const;
    std::map<std::string, PoolVolume> volumes() const;
    std::optional<PoolMove> move_status() const;
    std::uint32_t directory_version() const;
    std::optional<PoolBalance> balance_status() const;
    std::optional<PoolBalancePlan> balance_plan() const;
    using VolumeLeases = std::map<std::string,std::shared_ptr<void>>;
    bool begin_balance(std::uint64_t sequence, const VolumeLeases& leases = {}, bool paused = false);
    bool step_balance(std::size_t max_bytes = 1024 * 1024, const VolumeLeases& leases = {});
    void pause_balance(std::uint64_t epoch, bool paused);
    void cancel_balance(std::uint64_t epoch);
    std::uint64_t sequence() const;
    bool group_available(std::uint32_t group) const;
    bool group_writable(std::uint32_t group) const;
    NativeGroupInfo group_members(std::uint32_t group) const;
    std::optional<NativeRebuild> group_rebuild_status(std::uint32_t group) const;
    void begin_group_replacement(std::uint64_t sequence, std::uint32_t group,
        const std::map<std::uint32_t,std::string>& expected_members,
        const std::map<std::uint32_t,NativeReplacement>& replacements);
    bool step_group_rebuild(std::uint32_t group, std::size_t max_bytes = 128 * 1024);
    void pause_group_rebuild(std::uint32_t group, std::uint64_t epoch, bool paused);
    bool zone_writable(const std::string& name, std::uint32_t zone) const;
    // Protect a translated append plus its mapping publication from a roster
    // transition. Take this guard BEFORE a BlockVolume's own mutex.
    std::unique_lock<std::mutex> lock_block_transaction() const;

    std::uint32_t block_size(const std::string& name) const;
    std::uint64_t anchor_stripe_bytes() const;
    bool volume_writable(const std::string& name) const;
    // Stable views (translation) also require no in-flight move of this volume.
    std::shared_ptr<void> acquire_volume(const std::string& name, bool stable = false);
    void add_group(std::shared_ptr<NativeArray> group);
    void create_volume(const std::string& name, std::uint32_t zones, const std::string& policy_group = "");
    void grow_volume(const std::string& name, std::uint32_t zones, const std::shared_ptr<void>& lease = {});
    std::vector<NativeZoneReport> report_volume(const std::string& name) const;
    Bytes read(const std::string& name, std::uint64_t lba, std::uint32_t blocks) const;
    void write(const std::string& name, std::uint64_t lba, std::span<const std::uint8_t> data, const std::shared_ptr<void>& lease = {});
    void write_indexed(const std::string& name, std::uint64_t lba, std::span<const std::uint8_t> data,
                       std::span<const PagedIndex::Change> changes, Bytes context, const std::shared_ptr<void>& lease);
    std::uint64_t append(const std::string& name, std::uint32_t zone, std::span<const std::uint8_t> data, const std::shared_ptr<void>& lease = {});
    void manage(const std::string& name, std::uint32_t zone, ZoneOp op, const std::shared_ptr<void>& lease = {});
    void create_index(const std::string& name, std::uint64_t limit, std::uint32_t pages, const std::shared_ptr<void>& lease);
    bool has_index(const std::string& name) const;
    bool index_writable(const std::string& name) const;
    std::uint64_t index_limit(const std::string& name) const;
    std::optional<PagedIndex::Value> index_get(const std::string& name, std::uint64_t key) const;
    Bytes index_context(const std::string& name) const;
    PagedIndex::Stats index_stats(const std::string& name) const;
    void set_index_cache_pages(const std::string& name, std::size_t pages);
    void index_apply(const std::string& name, std::span<const PagedIndex::Change> changes, std::optional<Bytes> context, const std::shared_ptr<void>& lease);
    void flush() const;
    void scrub() const;
    void begin_move(const std::string& name, std::uint32_t zone, const std::string& target_group,
                    const std::shared_ptr<void>& lease = {}, bool paused = false);
    bool step_move(std::size_t max_bytes = 128 * 1024);
    void pause_move(bool paused);
    void cancel_move();
private:
    friend class BlockVolume;
    std::function<Bytes()> record_read(const std::string& volume, std::uint64_t lba, std::uint32_t sectors) const;
    NativePool() = default;
    struct State {
        std::uint32_t version = 1;
        std::string id, name;
        std::uint64_t sequence = 0;
        std::vector<PoolGroup> groups;
        std::map<std::string, PoolVolume> volumes;
        std::optional<PoolMove> move;
        std::optional<PoolBalance> balance;
    } state_;
    struct Attached {
        std::shared_ptr<NativeArray> array;
        std::string volume;
        std::shared_ptr<void> lease;
    };
    std::vector<Attached> attached_;
    std::unique_ptr<BlockVolume> catalog_;
    mutable std::mutex mutex_;
    mutable std::mutex block_transaction_mutex_;
    std::map<std::string, std::weak_ptr<void>> volume_leases_;
    std::map<std::string, bool> stable_views_;
    bool poisoned_ = false;
    struct Scan { std::uint64_t cursor = 0; bool verifying = false, initialized = false; } scan_;
    static constexpr std::uint32_t bank_blocks = 8, catalog_blocks = 1 + 2 * bank_blocks;
    static bool compatible(const PoolGroup& a, const PoolGroup& b);
    static PoolGroup describe(const std::shared_ptr<NativeArray>& array, const std::string& id, const std::string& volume);
    static Bytes encode(const State& state);
    static State decode(std::span<const std::uint8_t> data);
    static void validate(const State& state);
    std::string index_name(const std::string& name) const;
    void commit(State next);
    void can_modify() const;
    const PoolVolume& volume(const std::string& name) const;
    Attached& attached(std::uint32_t group);
    const Attached& attached(std::uint32_t group) const;
    NativeZoneReport report(const PoolExtent& extent) const;
    std::vector<PoolExtent> allocate(const PoolGroup& policy, std::uint32_t count);
    std::set<std::pair<std::uint32_t, std::uint32_t>> used() const;
    void prepare(PoolExtent& extent);
    void mutable_zone(const std::string& name, std::uint32_t zone) const;
    void authorize_volume(const std::string& name, const std::shared_ptr<void>& lease) const;
    void write_locked(const std::string& name, std::uint64_t lba, std::span<const std::uint8_t> data,
                      const NativeArray::IndexUpdate* update = nullptr);
    void begin_move_locked(const std::string& name, std::uint32_t zone, const std::string& target,
                           const std::shared_ptr<void>& lease, bool paused);
    bool step_move_locked(std::size_t max_bytes);
    std::vector<std::string> movable_volumes() const;
    std::optional<PoolBalancePlan> balance_plan_locked(const std::vector<std::string>& scope) const;
    void balance_writable() const;
};
}
