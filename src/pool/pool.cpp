#include <tau/shora/pool/pool.hpp>
#include <tau/shora/device/file_device.hpp>
#include <algorithm>
#include <utility>

namespace tau::shora {
namespace {
struct Binding { std::string pool, group, data, catalog; };
std::string prefix(const std::string& pool, const std::string& group) { return "tau-pool/" + pool + '/' + group + '/'; }
Binding binding(const NativeArray& array) {
    Binding b;
    for (const auto& id : array.volume_ids()) {
        require(id.starts_with("tau-pool/"), Errc::invalid, "group has an unrelated native volume");
        auto first = id.find('/', 9), second = first == std::string::npos ? first : id.find('/', first + 1);
        require(first != std::string::npos && second != std::string::npos, Errc::corrupt, "invalid pool binding");
        auto pool = id.substr(9, first - 9), group = id.substr(first + 1, second - first - 1), role = id.substr(second + 1);
        require(!pool.empty() && !group.empty() && pool.size() <= 40 && group.size() <= 40 &&
                (b.pool.empty() || (b.pool == pool && b.group == group)), Errc::corrupt, "conflicting pool bindings");
        b.pool = pool; b.group = group;
        if (role == "data") { require(b.data.empty(), Errc::corrupt, "duplicate group data binding"); b.data = id; }
        else { require(role == "catalog" && b.catalog.empty(), Errc::corrupt, "unknown group binding role"); b.catalog = id; }
    }
    return b;
}
void disjoint(const std::vector<std::shared_ptr<NativeArray>>& arrays) {
    std::set<std::string> members;
    for (const auto& array : arrays) {
        require(bool(array), Errc::invalid, "null pool group");
        for (const auto& id : array->group_info().members)
            require(members.insert(id).second, Errc::invalid, "pool groups share a member identity");
    }
}
void pristine(const NativeArray& array) {
    require(array.writable() && array.volume_ids().empty() && !array.rebuild_status() && !array.maintenance_status(),
            Errc::invalid, "new pool group must be writable, unowned and idle");
    for (const auto& z : array.report_zones())
        require(z.state == ZoneState::empty && z.wp == z.start, Errc::invalid, "new pool group contains data");
}
void extent(Encoder& e, const PoolExtent& x) { e.u32(x.group); e.u32(x.zone); e.u64(x.generation); e.u64(x.native_generation); }
PoolExtent extent(Decoder& d) { return {d.u32(), d.u32(), d.u64(), d.u64()}; }
}
bool NativePool::compatible(const PoolGroup& a, const PoolGroup& b) {
    return a.config.layout == b.config.layout && a.config.members == b.config.members && a.block_size == b.block_size &&
        a.zone_blocks == b.zone_blocks && a.capacity_blocks == b.capacity_blocks;
}
PoolGroup NativePool::describe(const std::shared_ptr<NativeArray>& array, const std::string& id, const std::string& data) {
    auto zones = array->report_volume(data); require(!zones.empty(), Errc::corrupt, "pool group has no data zones");
    return {id, array->group_info().config, array->block_size(), static_cast<std::uint32_t>(zones.size()), zones[0].length, zones[0].capacity};
}
Bytes NativePool::encode(const State& s) {
    validate(s); Encoder e; e.string("tauSHORA-native-pool"); e.u32(s.version); e.string(s.id); e.string(s.name); e.u64(s.sequence);
    e.u32(static_cast<std::uint32_t>(s.groups.size()));
    for (const auto& g : s.groups) {
        e.string(g.id); e.u8(static_cast<std::uint8_t>(g.config.layout)); e.u32(g.config.members);
        e.u32(g.block_size); e.u32(g.zones); e.u64(g.zone_blocks); e.u64(g.capacity_blocks);
    }
    e.u32(static_cast<std::uint32_t>(s.volumes.size()));
    for (const auto& [name, v] : s.volumes) {
        e.string(name); e.string(v.uuid); e.u32(static_cast<std::uint32_t>(v.extents.size()));
        for (const auto& x : v.extents) extent(e, x);
    }
    e.u8(s.move.has_value());
    if (s.move) {
        const auto& m = *s.move; e.string(m.volume); e.u32(m.zone); extent(e, m.destination);
        e.u64(m.source_generation); e.u64(m.blocks); e.u8(static_cast<std::uint8_t>(m.state)); e.u8(m.paused);
    }
    if (s.version>=2) {
        e.u8(s.balance.has_value());
        if (s.balance) {
            const auto& b=*s.balance; e.u64(b.epoch); e.u64(b.completed); e.u8(b.paused);
            std::uint64_t mask=0; unsigned index=0;
            for (const auto& [name,v]:s.volumes) {
                (void)v; if (std::binary_search(b.volumes.begin(),b.volumes.end(),name)) mask|=std::uint64_t(1)<<index;
                ++index;
            }
            e.u64(mask);
        }
    }
    auto bytes = frame(e.bytes); require(bytes.size() <= bank_blocks * BlockVolume::block_size, Errc::no_space, "bounded pool directory is full");
    bytes.resize(bank_blocks * BlockVolume::block_size); return bytes;
}
NativePool::State NativePool::decode(std::span<const std::uint8_t> bytes) {
    auto payload = unframe(bytes); Decoder d{payload};
    require(d.string() == "tauSHORA-native-pool", Errc::unsupported, "unknown pool directory format");
    State s; s.version=d.u32(); require(s.version==1 || s.version==2,Errc::unsupported,"unknown pool directory version");
    s.id = d.string(); s.name = d.string(); s.sequence = d.u64(); auto count = d.u32();
    require(count && count <= 16, Errc::corrupt, "invalid pool group count");
    for (std::uint32_t i = 0; i < count; ++i) {
        PoolGroup g; g.id = d.string(); g.config.layout = static_cast<Layout>(d.u8()); g.config.members = d.u32();
        g.block_size = d.u32(); g.zones = d.u32(); g.zone_blocks = d.u64(); g.capacity_blocks = d.u64(); s.groups.push_back(g);
    }
    count = d.u32(); require(count <= 64, Errc::corrupt, "invalid pool volume count");
    for (std::uint32_t i = 0; i < count; ++i) {
        auto name = d.string(); PoolVolume v; v.uuid = d.string(); auto zones = d.u32();
        require(zones && zones <= 1024, Errc::corrupt, "invalid pool volume extent count");
        for (std::uint32_t j = 0; j < zones; ++j) v.extents.push_back(extent(d));
        require(s.volumes.emplace(name, std::move(v)).second, Errc::corrupt, "duplicate pool volume");
    }
    auto present = d.u8(); require(present <= 1, Errc::corrupt, "invalid pool move flag");
    if (present) {
        PoolMove m; m.volume = d.string(); m.zone = d.u32(); m.destination = extent(d);
        m.source_generation = d.u64(); m.blocks = d.u64(); m.state = static_cast<ZoneState>(d.u8());
        auto paused = d.u8(); require(paused <= 1, Errc::corrupt, "invalid pool move pause"); m.paused = paused; s.move = m;
    }
    if (s.version>=2) {
        auto active=d.u8(); require(active<=1,Errc::corrupt,"invalid pool balance flag");
        if (active) {
            PoolBalance b; b.epoch=d.u64(); b.completed=d.u64(); auto paused=d.u8();
            require(paused<=1,Errc::corrupt,"invalid pool balance pause"); b.paused=paused;
            auto mask=d.u64(); require(mask && (s.volumes.size()==64 || !(mask>>s.volumes.size())),Errc::corrupt,"invalid balance scope bitmap");
            unsigned index=0;
            for (const auto& [name,v]:s.volumes) { (void)v; if (mask&(std::uint64_t(1)<<index)) b.volumes.push_back(name); ++index; }
            s.balance=std::move(b);
        }
    }
    d.end(); validate(s); return s;
}
void NativePool::validate(const State& s) {
    require((s.version==1 || s.version==2) && (s.version>=2 || !s.balance),Errc::corrupt,"invalid pool directory version/state");
    require(!s.id.empty() && s.id.size() <= 40 && !s.name.empty() && s.name.size() <= 128 && s.sequence &&
            !s.groups.empty() && s.groups.size() <= 16 && s.volumes.size() <= 64, Errc::corrupt, "invalid pool directory header");
    std::set<std::string> ids;
    for (const auto& g : s.groups) {
        g.config.validate(); require(!g.id.empty() && g.id.size() <= 40 && ids.insert(g.id).second &&
            (g.block_size == 512 || g.block_size == 4096) && g.zones && g.zones <= 1024 && g.capacity_blocks &&
            g.zone_blocks >= g.capacity_blocks && g.zone_blocks <= UINT32_MAX, Errc::corrupt, "invalid pool group geometry/identity");
    }
    ids.clear(); std::set<std::pair<std::uint32_t, std::uint32_t>> used;
    std::size_t total = 0;
    auto check_extent = [&](const PoolExtent& x) {
        require(x.group < s.groups.size() && x.zone < s.groups[x.group].zones && used.emplace(x.group, x.zone).second,
                Errc::corrupt, "pool zone ownership conflict");
    };
    for (const auto& [name, v] : s.volumes) {
        require(!name.empty() && name.size() <= 128 && !v.uuid.empty() && v.uuid.size() <= 40 && ids.insert(v.uuid).second &&
                !v.extents.empty(), Errc::corrupt, "invalid pool volume identity");
        for (const auto& x : v.extents) {
            check_extent(x);
            require(compatible(s.groups[v.extents[0].group], s.groups[x.group]), Errc::corrupt, "pool volume changes protection/geometry");
        }
        total += v.extents.size();
    }
    require(total <= 1024, Errc::no_space, "bounded pool extent map is full");
    if (s.move) {
        const auto& m = *s.move; auto it = s.volumes.find(m.volume);
        require(it != s.volumes.end() && m.zone < it->second.extents.size(), Errc::corrupt, "pool move source is missing");
        check_extent(m.destination); const auto& source = it->second.extents[m.zone];
        require(source.group != m.destination.group && compatible(s.groups[source.group], s.groups[m.destination.group]) &&
                m.blocks <= s.groups[source.group].capacity_blocks && m.state <= ZoneState::full &&
                (m.state != ZoneState::empty || !m.blocks) &&
                (m.state != ZoneState::full || m.blocks == s.groups[source.group].capacity_blocks) &&
                m.destination.generation == m.source_generation && !m.destination.native_generation,
                Errc::corrupt, "invalid pool move geometry/state");
    }
    if (s.balance) {
        const auto& b=*s.balance;
        // Potential is at most 1024; each strict rational decrease is at least
        // 1/(1024*1024), so even the loosest possible campaign has this bound.
        require(b.epoch && b.epoch<=s.sequence && b.completed<=(std::uint64_t(1)<<30) && !b.volumes.empty() && b.volumes.size()<=64 &&
                std::is_sorted(b.volumes.begin(),b.volumes.end()) &&
                std::adjacent_find(b.volumes.begin(),b.volumes.end())==b.volumes.end(),Errc::corrupt,"invalid balance identity/scope");
        for (const auto& name:b.volumes) require(s.volumes.contains(name),Errc::corrupt,"balance scope volume is missing");
        require(!s.move || (s.move->paused==b.paused && std::binary_search(b.volumes.begin(),b.volumes.end(),s.move->volume)),
                Errc::corrupt,"balance migration disagrees with campaign");
    }
}
std::unique_ptr<NativePool> NativePool::create(std::shared_ptr<NativeArray> anchor, const std::string& name) {
    require(anchor && !name.empty() && name.size() <= 128, Errc::invalid, "invalid pool anchor/name");
    auto b = binding(*anchor); auto total = anchor->report_zones().size();
    require(total >= 6, Errc::no_space, "pool anchor needs four catalog zones and two data zones");
    require(anchor->block_size() <= BlockVolume::block_size && BlockVolume::block_size % anchor->block_size() == 0 &&
        anchor->report_zones()[0].capacity / (1 + BlockVolume::block_size / anchor->block_size()) >= catalog_blocks,
        Errc::no_space, "anchor zones cannot hold the protected pool catalog and its GC reserve");
    if (b.pool.empty()) {
        pristine(*anchor); b.pool = random_uuid(); b.group = random_uuid(); b.catalog = prefix(b.pool, b.group) + "catalog";
        b.data = prefix(b.pool, b.group) + "data";
        anchor->initialize_volumes({{b.catalog,4},{b.data,static_cast<std::uint32_t>(total-4)}});
    }
    require(!b.catalog.empty(), Errc::invalid, "group is already bound as a data-only pool group");
    if (b.data.empty()) { b.data = prefix(b.pool, b.group) + "data"; anchor->create_volume(b.data, static_cast<std::uint32_t>(total - 4)); }
    auto pool = std::unique_ptr<NativePool>(new NativePool);
    bool empty = true;
    for (const auto& z : anchor->report_volume(b.catalog)) empty &= z.state == ZoneState::empty && z.wp == z.start;
    if (empty) pool->catalog_ = std::make_unique<BlockVolume>(anchor, b.catalog, catalog_blocks);
    else pool->catalog_ = std::make_unique<BlockVolume>(anchor, b.catalog);
    require(pool->catalog_->blocks() == catalog_blocks, Errc::corrupt, "pool catalog allocation mismatch");
    auto root = pool->catalog_->read(0, 1);
    if (!std::all_of(root.begin(), root.end(), [](auto x) { return x == 0; })) {
        pool.reset(); auto existing = std::make_unique<NativePool>(std::vector{anchor});
        require(existing->name() == name, Errc::invalid, "existing pool has a different name"); return existing;
    }
    pool->state_.id = b.pool; pool->state_.name = name; pool->state_.groups.push_back(describe(anchor, b.group, b.data));
    pool->attached_.push_back({anchor, b.data, anchor->acquire_volume(b.data)});
    pool->commit(pool->state_); return pool;
}
NativePool::NativePool(std::vector<std::shared_ptr<NativeArray>> arrays) {
    disjoint(arrays); std::vector<Binding> bindings; std::size_t anchor = arrays.size();
    for (std::size_t i = 0; i < arrays.size(); ++i) {
        auto b = binding(*arrays[i]); require(!b.data.empty(), Errc::invalid, "group has no pool data binding");
        if (!b.catalog.empty()) { require(anchor == arrays.size(), Errc::invalid, "multiple pool catalog anchors"); anchor = i; }
        bindings.push_back(b);
    }
    require(anchor < arrays.size(), Errc::unavailable, "pool catalog anchor is unavailable");
    catalog_ = std::make_unique<BlockVolume>(arrays[anchor], bindings[anchor].catalog);
    require(catalog_->blocks() == catalog_blocks, Errc::corrupt, "pool catalog allocation mismatch");
    auto pointer = unframe(catalog_->read(0, 1)); Decoder d{pointer};
    require(d.string() == "tauSHORA-pool-root" && d.u32() == 1, Errc::unsupported, "uninitialized or unknown pool root");
    auto id = d.string(); auto sequence = d.u64(); auto bank = d.u8(); auto checksum = d.u32(); d.end();
    require(sequence && bank == sequence % 2, Errc::corrupt, "invalid pool root bank");
    auto bytes = catalog_->read(1 + bank * bank_blocks, bank_blocks);
    require(crc32c(bytes) == checksum, Errc::corrupt, "pool directory bank checksum mismatch"); state_ = decode(bytes);
    require(state_.id == id && id == bindings[anchor].pool && sequence == state_.sequence &&
            state_.groups[0].id == bindings[anchor].group, Errc::corrupt, "pool root identity mismatch");
    attached_.resize(state_.groups.size());
    for (std::size_t i = 0; i < arrays.size(); ++i) {
        const auto& b = bindings[i]; require(b.pool == id, Errc::invalid, "foreign pool group");
        auto found = std::find_if(state_.groups.begin(), state_.groups.end(), [&](const auto& g) { return g.id == b.group; });
        require(found != state_.groups.end(), Errc::invalid, "group is not committed in this pool directory");
        auto n = static_cast<std::size_t>(found - state_.groups.begin()); auto actual = describe(arrays[i], b.group, b.data);
        require(!attached_[n].array && compatible(*found, actual) && found->zones == actual.zones,
                Errc::corrupt, "pool group identity/geometry conflict");
        attached_[n] = {arrays[i], b.data, arrays[i]->acquire_volume(b.data)};
    }
}
void NativePool::can_modify() const { require(!poisoned_ && catalog_->writable(), Errc::read_only, "pool catalog is read-only or needs recovery"); }
void NativePool::commit(State next) {
    can_modify(); next.sequence = checked_add(state_.sequence, 1); auto bytes = encode(next); auto bank = next.sequence % 2;
    Encoder e; e.string("tauSHORA-pool-root"); e.u32(1); e.string(next.id); e.u64(next.sequence); e.u8(static_cast<std::uint8_t>(bank)); e.u32(crc32c(bytes));
    auto root = frame(e.bytes); root.resize(BlockVolume::block_size);
    try {
        catalog_->write(1 + bank * bank_blocks, bytes); catalog_->flush();
        require(catalog_->read(1 + bank * bank_blocks, bank_blocks) == bytes, Errc::corrupt, "pool directory readback failed");
        catalog_->write(0, root); catalog_->flush(); state_ = std::move(next);
    } catch (...) { poisoned_ = true; throw; }
}
std::string NativePool::id() const { std::lock_guard lock(mutex_); return state_.id; }
std::string NativePool::name() const { std::lock_guard lock(mutex_); return state_.name; }
std::vector<PoolGroup> NativePool::groups() const { std::lock_guard lock(mutex_); return state_.groups; }
std::map<std::string, PoolVolume> NativePool::volumes() const { std::lock_guard lock(mutex_); return state_.volumes; }
std::optional<PoolMove> NativePool::move_status() const { std::lock_guard lock(mutex_); return state_.move; }
std::uint64_t NativePool::sequence() const { std::lock_guard lock(mutex_); return state_.sequence; }
bool NativePool::group_available(std::uint32_t group) const { std::lock_guard lock(mutex_); return group < attached_.size() && bool(attached_[group].array); }
bool NativePool::group_writable(std::uint32_t group) const { std::lock_guard lock(mutex_); return !poisoned_ && group < attached_.size() && attached_[group].array && attached_[group].array->writable(); }
const PoolVolume& NativePool::volume(const std::string& name) const {
    auto it = state_.volumes.find(name); require(it != state_.volumes.end(), Errc::invalid, "unknown pool volume"); return it->second;
}
const NativePool::Attached& NativePool::attached(std::uint32_t n) const {
    require(n < attached_.size() && attached_[n].array, Errc::unavailable, "pool data group is unavailable"); return attached_[n];
}
NativePool::Attached& NativePool::attached(std::uint32_t n) { return const_cast<Attached&>(std::as_const(*this).attached(n)); }
NativeZoneReport NativePool::report(const PoolExtent& x) const {
    const auto& a = attached(x.group); auto r = a.array->report_volume_zone(a.volume, x.zone);
    require(r.generation >= x.native_generation, Errc::corrupt, "pool extent generation regressed");
    r.generation = checked_add(x.generation, r.generation - x.native_generation); return r;
}
std::set<std::pair<std::uint32_t, std::uint32_t>> NativePool::used() const {
    std::set<std::pair<std::uint32_t, std::uint32_t>> result;
    for (const auto& [name, v] : state_.volumes) { (void)name; for (const auto& x : v.extents) result.emplace(x.group, x.zone); }
    if (state_.move) result.emplace(state_.move->destination.group, state_.move->destination.zone);
    return result;
}
void NativePool::prepare(PoolExtent& x) {
    auto& a = attached(x.group); a.array->manage_volume(a.volume, x.zone, ZoneOp::reset, a.lease);
    x.native_generation = a.array->report_volume_zone(a.volume, x.zone).generation;
}
void NativePool::add_group(std::shared_ptr<NativeArray> group) {
    std::lock_guard lock(mutex_); can_modify(); require(bool(group),Errc::invalid,"null pool group");
    std::vector<std::shared_ptr<NativeArray>> arrays{group}; for (const auto& a : attached_) if (a.array) arrays.push_back(a.array); disjoint(arrays);
    auto b = binding(*group);
    auto reattach=b.pool==state_.id && std::any_of(state_.groups.begin(),state_.groups.end(),[&](const auto& g) { return g.id==b.group; });
    require(reattach || !state_.balance,Errc::resource,"finish or cancel balance before changing pool groups");
    require(reattach || state_.groups.size()<16,Errc::no_space,"pool group limit");
    if (b.pool.empty()) { pristine(*group); b.pool = state_.id; b.group = random_uuid(); b.data = prefix(b.pool, b.group) + "data";
        group->initialize_volumes({{b.data,static_cast<std::uint32_t>(group->report_zones().size())}}); }
    require(b.pool == state_.id && b.catalog.empty() && !b.data.empty(), Errc::invalid, "candidate belongs to another pool or is a catalog anchor");
    auto known = std::find_if(state_.groups.begin(), state_.groups.end(), [&](const auto& g) { return g.id == b.group; });
    if (known != state_.groups.end()) {
        auto n = static_cast<std::size_t>(known - state_.groups.begin()); auto actual = describe(group, b.group, b.data);
        require(!attached_[n].array && compatible(*known, actual) && known->zones == actual.zones, Errc::invalid, "group already attached or changed geometry");
        attached_[n] = {group, b.data, group->acquire_volume(b.data)}; return;
    }
    auto lease = group->acquire_volume(b.data);
    for (const auto& z : group->report_volume(b.data)) require(z.state == ZoneState::empty && z.wp == z.start, Errc::invalid, "candidate group contains data");
    auto next = state_; next.groups.push_back(describe(group, b.group, b.data));
    Attached added{std::move(group), b.data, std::move(lease)}; attached_.reserve(next.groups.size());
    commit(std::move(next)); attached_.push_back(std::move(added));
}
std::vector<PoolExtent> NativePool::allocate(const PoolGroup& policy, std::uint32_t count) {
    require(count && count <= 1024, Errc::invalid, "invalid pool allocation count"); auto occupied = used();
    std::vector<std::vector<std::uint32_t>> free(state_.groups.size()); std::vector<std::size_t> assigned(state_.groups.size()); std::size_t total = 0;
    for (std::uint32_t i = 0; i < state_.groups.size(); ++i) if (attached_[i].array && attached_[i].array->writable() && compatible(policy, state_.groups[i])) {
        for (std::uint32_t z = 0; z < state_.groups[i].zones; ++z) if (!occupied.contains({i,z})) free[i].push_back(z); else ++assigned[i];
        total += free[i].size();
    }
    require(total > count, Errc::no_space, "pool allocation must retain a compatible migration reserve");
    std::vector<PoolExtent> result;
    while (result.size() < count) {
        auto chosen = free.size();
        for (std::size_t i = 0; i < free.size(); ++i) if (!free[i].empty() && (chosen == free.size() || assigned[i] < assigned[chosen])) chosen = i;
        auto z = free[chosen].front(); free[chosen].erase(free[chosen].begin()); ++assigned[chosen];
        result.push_back({static_cast<std::uint32_t>(chosen), z, 0, 0});
    }
    return result;
}
void NativePool::create_volume(const std::string& name, std::uint32_t count, const std::string& policy_id) {
    std::lock_guard lock(mutex_); can_modify();
    require(!state_.balance,Errc::resource,"finish or cancel balance before allocating volumes");
    require(!name.empty() && name.size() <= 128 && !state_.volumes.contains(name), Errc::invalid, "invalid or duplicate pool volume");
    auto policy = policy_id.empty() ? state_.groups.begin() : std::find_if(state_.groups.begin(), state_.groups.end(), [&](const auto& g) { return g.id == policy_id; });
    require(policy != state_.groups.end(), Errc::invalid, "unknown pool protection policy group");
    auto xs = allocate(*policy, count); auto next = state_; next.volumes.emplace(name, PoolVolume{random_uuid(), xs});
    next.sequence = checked_add(state_.sequence, 1); (void)encode(next);
    try { for (auto& x : next.volumes.at(name).extents) prepare(x); commit(std::move(next)); }
    catch (...) { poisoned_ = true; throw; }
}
std::uint32_t NativePool::block_size(const std::string& name) const {
    std::lock_guard lock(mutex_); return state_.groups[volume(name).extents.front().group].block_size;
}
std::uint64_t NativePool::anchor_stripe_bytes() const {
    std::lock_guard lock(mutex_);
    return attached(0).array->stripe_bytes();
}
bool NativePool::volume_writable(const std::string& name) const {
    std::lock_guard lock(mutex_); const auto& v = volume(name);
    if (poisoned_ || !catalog_->writable()) return false;
    for (const auto& x : v.extents) if (!attached_[x.group].array || !attached_[x.group].array->writable()) return false;
    return true;
}
std::shared_ptr<void> NativePool::acquire_volume(const std::string& name, bool stable) {
    std::lock_guard lock(mutex_); (void)volume(name);
    require(!stable || !state_.balance || !std::binary_search(state_.balance->volumes.begin(),state_.balance->volumes.end(),name),
            Errc::resource,"finish or cancel balance before opening a stable view of its scope");
    require(!stable || !state_.move || state_.move->volume != name, Errc::resource, "finish pool migration before opening a stable volume view");
    auto& owner = volume_leases_[name]; require(owner.expired(), Errc::resource, "pool volume already has an active view");
    auto token = std::make_shared<int>(0); owner = token; stable_views_[name]=stable; return token;
}
void NativePool::authorize_volume(const std::string& name, const std::shared_ptr<void>& lease) const {
    (void)volume(name); auto found = volume_leases_.find(name);
    if (found != volume_leases_.end()) if (auto active = found->second.lock()) {
        require(active == lease && !active.owner_before(lease) && !lease.owner_before(active),
                Errc::resource, "mutation requires the owning pool volume lease"); return;
    }
    require(!lease, Errc::invalid, "pool volume lease does not own this volume");
}
void NativePool::grow_volume(const std::string& name, std::uint32_t count, const std::shared_ptr<void>& lease) {
    std::lock_guard lock(mutex_); can_modify(); const auto& v = volume(name);
    require(!state_.balance,Errc::resource,"finish or cancel balance before growing volumes");
    authorize_volume(name,lease);
    require(!lease || !stable_views_.at(name),Errc::resource,"cannot grow a stable pool volume view");
    if (v.extents.size() >= 4) {
        require(!attached(0).array->has_index(index_name(name)), Errc::unsupported, "cannot grow a translated backing volume");
        const auto& first = v.extents.front();
        const auto& group = attached(first.group);
        auto sector = group.array->read_volume(group.volume, checked_mul(first.zone, state_.groups[first.group].zone_blocks), 1);
        require(!BlockVolume::has_header(sector, name), Errc::unsupported, "cannot grow a translated backing volume");
    }
    auto xs = allocate(state_.groups[v.extents[0].group], count);
    auto next = state_; auto& extents = next.volumes.at(name).extents; extents.insert(extents.end(), xs.begin(), xs.end());
    next.sequence = checked_add(state_.sequence, 1); (void)encode(next);
    try { for (std::size_t i = v.extents.size(); i < extents.size(); ++i) prepare(extents[i]); commit(std::move(next)); }
    catch (...) { poisoned_ = true; throw; }
}
std::vector<NativeZoneReport> NativePool::report_volume(const std::string& name) const {
    std::lock_guard lock(mutex_); std::vector<NativeZoneReport> result;
    for (const auto& x : volume(name).extents) { auto r = report(x); auto offset = r.wp - r.start;
        r.start = checked_mul(result.size(), r.length); r.wp = r.start + offset; result.push_back(r); }
    return result;
}
std::function<Bytes()> NativePool::record_read(const std::string& name, std::uint64_t lba, std::uint32_t sectors) const {
    std::lock_guard lock(mutex_);
    const auto& v = volume(name);
    const auto length = state_.groups[v.extents.front().group].zone_blocks;
    const auto& extent = v.extents.at(lba / length);
    const auto& group = attached(extent.group);
    return group.array->record_read(group.volume, extent.zone * length + lba % length, sectors);
}
Bytes NativePool::read(const std::string& name, std::uint64_t lba, std::uint32_t blocks) const {
    std::lock_guard lock(mutex_); const auto& v = volume(name); const auto& g = state_.groups[v.extents[0].group];
    auto limit = checked_mul(v.extents.size(), g.zone_blocks);
    require(lba <= limit && blocks <= limit - lba && checked_mul(blocks, g.block_size) <= 1024 * 1024, Errc::bounds, "pool read exceeds volume or I/O limit");
    if (blocks && blocks <= g.zone_blocks - lba % g.zone_blocks) {
        const auto& x = v.extents[lba / g.zone_blocks];
        const auto& a = attached(x.group);
        return a.array->read_volume(a.volume, x.zone * g.zone_blocks + lba % g.zone_blocks, blocks);
    }
    Bytes result;
    result.reserve(std::size_t(blocks) * g.block_size);
    while (blocks) {
        const auto& x = v.extents[lba / g.zone_blocks]; const auto& a = attached(x.group);
        auto n = static_cast<std::uint32_t>(std::min<std::uint64_t>(blocks, g.zone_blocks - lba % g.zone_blocks));
        auto bytes = a.array->read_volume(a.volume, x.zone * g.zone_blocks + lba % g.zone_blocks, n);
        result.insert(result.end(), bytes.begin(), bytes.end()); lba += n; blocks -= n;
    }
    return result;
}
void NativePool::mutable_zone(const std::string& name, std::uint32_t zone) const {
    // The catalog's exclusive writer ownership also fences data-only writers.
    can_modify();
    require(!state_.move || state_.move->volume != name || state_.move->zone != zone, Errc::resource, "pool zone is frozen for migration");
}
void NativePool::write_locked(const std::string& name, std::uint64_t lba, std::span<const std::uint8_t> bytes,
                              const NativeArray::IndexUpdate* update) {
    const auto& v = volume(name); const auto& g = state_.groups[v.extents[0].group]; auto index = lba / g.zone_blocks;
    const auto limit = update && index < v.extents.size() && v.extents[index].group == 0
        ? NativeArray::indexed_write_limit(attached(0).array->stripe_bytes()) : 1024 * 1024;
    require(index < v.extents.size() && !bytes.empty() && bytes.size() % g.block_size == 0 && bytes.size() <= limit &&
            bytes.size() / g.block_size <= g.capacity_blocks - std::min(g.capacity_blocks, lba % g.zone_blocks), Errc::bounds, "pool write exceeds one zone");
    mutable_zone(name, static_cast<std::uint32_t>(index)); const auto& x = v.extents[index]; auto& a = attached(x.group);
    a.array->write_volume(a.volume, x.zone * g.zone_blocks + lba % g.zone_blocks, bytes, a.lease,
                          x.group == 0 ? update : nullptr);
    if (update && x.group != 0) {
        // The anchor cannot atomically commit another group's write pointer.
        // Recovery can replay the single durable suffix between these two commits.
        const auto& anchor = attached(0);
        anchor.array->index_apply(anchor.volume, update->id, update->changes, update->context, anchor.lease);
    }
}
void NativePool::write(const std::string& name, std::uint64_t lba, std::span<const std::uint8_t> bytes, const std::shared_ptr<void>& lease) {
    std::lock_guard lock(mutex_); authorize_volume(name, lease); write_locked(name, lba, bytes);
}
void NativePool::write_indexed(const std::string& name, std::uint64_t lba, std::span<const std::uint8_t> bytes,
                               std::span<const PagedIndex::Change> changes, Bytes context, const std::shared_ptr<void>& lease) {
    std::lock_guard lock(mutex_);
    authorize_volume(name, lease);
    NativeArray::IndexUpdate update{index_name(name), changes, std::move(context)};
    write_locked(name, lba, bytes, &update);
}
std::uint64_t NativePool::append(const std::string& name, std::uint32_t zone, std::span<const std::uint8_t> bytes, const std::shared_ptr<void>& lease) {
    std::lock_guard lock(mutex_); authorize_volume(name, lease); const auto& v = volume(name); require(zone < v.extents.size(), Errc::bounds, "pool append zone out of bounds");
    auto r = report(v.extents[zone]); require(r.state != ZoneState::full, Errc::invalid, "cannot append to a full pool zone");
    auto lba = checked_add(checked_mul(zone, r.length), r.wp - r.start); write_locked(name, lba, bytes); return lba;
}
void NativePool::manage(const std::string& name, std::uint32_t zone, ZoneOp op, const std::shared_ptr<void>& lease) {
    std::lock_guard lock(mutex_); authorize_volume(name, lease); const auto& v = volume(name); require(zone < v.extents.size(), Errc::bounds, "pool zone out of bounds");
    mutable_zone(name, zone); const auto& x = v.extents[zone];
    if (op == ZoneOp::reset) (void)checked_add(report(x).generation, 1);
    auto& a = attached(x.group); a.array->manage_volume(a.volume, x.zone, op, a.lease);
}
void NativePool::flush() const { std::lock_guard lock(mutex_); require(!poisoned_, Errc::io, "pool needs recovery"); for (const auto& a : attached_) if (a.array) a.array->flush(); }
void NativePool::scrub() const { std::lock_guard lock(mutex_); for (std::uint32_t i = 0; i < attached_.size(); ++i) attached(i).array->scrub(); catalog_->scrub(); }
void NativePool::begin_move(const std::string& name, std::uint32_t zone, const std::string& target, const std::shared_ptr<void>& lease, bool paused) {
    std::lock_guard lock(mutex_); require(!state_.balance,Errc::resource,"balance owns pool migration");
    begin_move_locked(name,zone,target,lease,paused);
}
void NativePool::begin_move_locked(const std::string& name, std::uint32_t zone, const std::string& target, const std::shared_ptr<void>& lease, bool paused) {
    authorize_volume(name, lease); can_modify(); require(!state_.move, Errc::resource, "pool migration already active");
    require(!lease || !stable_views_.at(name),Errc::resource,"cannot move a stable pool volume view");
    for (const auto& a : attached_) if (a.array) require(!a.array->rebuild_status(),Errc::resource,"finish member replacement before migration");
    const auto& v = volume(name); require(zone < v.extents.size(), Errc::bounds, "pool migration zone out of bounds"); const auto& source = v.extents[zone];
    auto it = std::find_if(state_.groups.begin(), state_.groups.end(), [&](const auto& g) { return g.id == target; });
    require(it != state_.groups.end() && compatible(state_.groups[source.group], *it), Errc::invalid, "migration changes geometry/protection");
    auto group = static_cast<std::uint32_t>(it - state_.groups.begin()); require(group != source.group, Errc::invalid, "migration target is the source group");
    require(attached(group).array->writable(), Errc::read_only, "migration destination is read-only"); auto occupied = used(); std::uint32_t spare = 0;
    while (spare < it->zones && occupied.contains({group,spare})) ++spare;
    require(spare < it->zones, Errc::no_space, "target group has no free migration zone"); auto r = report(source);
    auto next = state_; next.move = PoolMove{name, zone, {group,spare, r.generation, 0}, r.generation, r.wp-r.start, r.state, paused};
    commit(std::move(next)); scan_ = {};
}
bool NativePool::step_move(std::size_t max_bytes) {
    std::lock_guard lock(mutex_); require(!state_.balance,Errc::resource,"balance owns pool migration"); return step_move_locked(max_bytes);
}
bool NativePool::step_move_locked(std::size_t max_bytes) {
    can_modify(); require(state_.move.has_value(), Errc::invalid, "no pool migration");
    auto m = *state_.move; if (m.paused) return false;
    const auto& x = volume(m.volume).extents[m.zone]; const auto& g = state_.groups[x.group];
    require(max_bytes >= g.block_size && max_bytes <= 1024 * 1024, Errc::bounds, "invalid pool copy budget");
    const auto& src = attached(x.group); auto& dst = attached(m.destination.group); auto r = report(x);
    require(r.generation == m.source_generation && r.wp-r.start == m.blocks && r.state == m.state, Errc::corrupt, "frozen pool migration source changed");
    try {
        if (!scan_.initialized) { prepare(m.destination); scan_.initialized = true; return false; }
        auto n = static_cast<std::uint32_t>(std::min<std::uint64_t>(m.blocks - scan_.cursor, max_bytes / g.block_size));
        if (n) {
            auto bytes = src.array->read_volume(src.volume, x.zone * g.zone_blocks + scan_.cursor, n);
            if (!scan_.verifying) dst.array->append_volume(dst.volume, m.destination.zone, bytes, dst.lease);
            else require(dst.array->read_volume(dst.volume, m.destination.zone * g.zone_blocks + scan_.cursor, n) == bytes,
                         Errc::corrupt, "pool migration readback mismatch");
            scan_.cursor += n;
        }
        if (scan_.cursor < m.blocks) return false;
        if (!scan_.verifying) { scan_.cursor = 0; scan_.verifying = true; return false; }
        if (m.state == ZoneState::full) dst.array->manage_volume(dst.volume, m.destination.zone, ZoneOp::finish, dst.lease);
        else if (m.state == ZoneState::closed) dst.array->manage_volume(dst.volume, m.destination.zone, ZoneOp::close, dst.lease);
        else if (m.state == ZoneState::explicit_open) dst.array->manage_volume(dst.volume, m.destination.zone, ZoneOp::open, dst.lease);
        m.destination.native_generation = dst.array->report_volume_zone(dst.volume, m.destination.zone).generation;
        auto next = state_; next.volumes.at(m.volume).extents[m.zone] = m.destination; next.move.reset();
        if (next.balance) next.balance->completed=checked_add(next.balance->completed,1);
        commit(std::move(next)); scan_ = {}; return true;
    } catch (...) { poisoned_ = true; throw; }
}
void NativePool::pause_move(bool paused) { std::lock_guard lock(mutex_); require(!state_.balance,Errc::resource,"balance owns pool migration"); require(state_.move.has_value(), Errc::invalid, "no pool migration"); auto next = state_; next.move->paused = paused; commit(std::move(next)); }
void NativePool::cancel_move() { std::lock_guard lock(mutex_); require(!state_.balance,Errc::resource,"balance owns pool migration"); require(state_.move.has_value(), Errc::invalid, "no pool migration"); auto next = state_; next.move.reset(); commit(std::move(next)); scan_ = {}; }
}
