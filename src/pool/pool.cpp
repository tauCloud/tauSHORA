#include <tau/shora/array/translated_volume.hpp>
#include <tau/shora/device/file_device.hpp>
#include <tau/shora/pool/pool.hpp>

#include <algorithm>
#include <utility>

namespace tau::shora
{
namespace
{
// Open and close are volatile (RFC 0023 2.2): a reassembly returns an open zone as closed, or as empty
// when it holds no data.
zone_state durable_state(zone_state state, std::uint64_t blocks)
{
    if (state != zone_state::implicit_open && state != zone_state::explicit_open)
    {
        return state;
    }
    return blocks ? zone_state::closed : zone_state::empty;
}

struct pool_binding
{
    std::string pool, group, data, catalog;
};

std::string prefix(const std::string& pool, const std::string& group)
{
    return "tau-pool/" + pool + '/' + group + '/';
}

pool_binding binding(const stripe_array& array)
{
    pool_binding b;
    for (const auto& id : array.volume_ids())
    {
        require(id.starts_with("tau-pool/"), errc::invalid, "group has an unrelated native volume");
        auto first = id.find('/', 9);
        auto second = first == std::string::npos ? first : id.find('/', first + 1);
        require(first != std::string::npos && second != std::string::npos, errc::corrupt, "invalid pool binding");
        auto pool = id.substr(9, first - 9);
        auto group = id.substr(first + 1, second - first - 1);
        auto role = id.substr(second + 1);
        require(
            !pool.empty() && !group.empty() && pool.size() <= 40 && group.size() <= 40
                && (b.pool.empty() || (b.pool == pool && b.group == group)),
            errc::corrupt,
            "conflicting pool bindings"
        );
        b.pool = pool;
        b.group = group;
        if (role == "data")
        {
            require(b.data.empty(), errc::corrupt, "duplicate group data binding");
            b.data = id;
        }
        else
        {
            require(role == "catalog" && b.catalog.empty(), errc::corrupt, "unknown group binding role");
            b.catalog = id;
        }
    }
    return b;
}

void disjoint(const std::vector<std::shared_ptr<stripe_array>>& arrays)
{
    std::set<std::string> members;
    for (const auto& array : arrays)
    {
        require(static_cast<bool>(array), errc::invalid, "null pool group");
        for (const auto& id : array->group_info().members)
        {
            require(members.insert(id).second, errc::invalid, "pool groups share a member identity");
        }
    }
}

void pristine(const stripe_array& array)
{
    require(
        array.writable() && array.volume_ids().empty() && !array.rebuild_status() && !array.maintenance_status(),
        errc::invalid,
        "new pool group must be writable, unowned and idle"
    );
    for (const auto& z : array.report_zones())
    {
        require(z.state == zone_state::empty && z.wp == z.start, errc::invalid, "new pool group contains data");
    }
}

void extent(encoder& e, const pool_extent& x)
{
    e.u32(x.group);
    e.u32(x.zone);
    e.u64(x.generation);
    e.u64(x.native_generation);
}

pool_extent extent(decoder& d)
{
    return {d.u32(), d.u32(), d.u64(), d.u64()};
}
} // namespace

bool storage_pool::compatible(const pool_group& a, const pool_group& b)
{
    return a.config.layout == b.config.layout && a.config.members == b.config.members && a.block_size == b.block_size
           && a.zone_blocks == b.zone_blocks && a.capacity_blocks == b.capacity_blocks;
}

pool_group storage_pool::describe(
    const std::shared_ptr<stripe_array>& array,
    const std::string& id,
    const std::string& data
)
{
    auto zones = array->report_volume(data);
    require(!zones.empty(), errc::corrupt, "pool group has no data zones");
    return {
        id,
        array->group_info().config,
        array->block_size(),
        static_cast<std::uint32_t>(zones.size()),
        zones[0].length,
        zones[0].capacity
    };
}

byte_buffer storage_pool::encode(const state_data& s)
{
    validate(s);
    encoder e;
    e.string("tauSHORA-native-pool");
    e.u32(s.version);
    e.string(s.id);
    e.string(s.name);
    e.u64(s.sequence);
    e.u32(static_cast<std::uint32_t>(s.groups.size()));
    for (const auto& g : s.groups)
    {
        e.string(g.id);
        e.u8(static_cast<std::uint8_t>(g.config.layout));
        e.u32(g.config.members);
        e.u32(g.block_size);
        e.u32(g.zones);
        e.u64(g.zone_blocks);
        e.u64(g.capacity_blocks);
    }
    e.u32(static_cast<std::uint32_t>(s.volumes.size()));
    for (const auto& [name, v] : s.volumes)
    {
        e.string(name);
        e.string(v.uuid);
        e.u32(static_cast<std::uint32_t>(v.extents.size()));
        for (const auto& x : v.extents)
        {
            extent(e, x);
        }
    }
    e.u8(s.move.has_value());
    if (s.move)
    {
        const auto& m = *s.move;
        e.string(m.volume);
        e.u32(m.zone);
        extent(e, m.destination);
        e.u64(m.source_generation);
        e.u64(m.blocks);
        e.u8(static_cast<std::uint8_t>(m.state));
        e.u8(m.paused);
    }
    // Persistent balance campaign.
    {
        e.u8(s.balance.has_value());
        if (s.balance)
        {
            const auto& b = *s.balance;
            e.u64(b.epoch);
            e.u64(b.completed);
            e.u8(b.paused);
            std::uint64_t mask = 0;
            unsigned index = 0;
            for (const auto& [name, v] : s.volumes)
            {
                (void)v;
                if (std::binary_search(b.volumes.begin(), b.volumes.end(), name))
                {
                    mask |= std::uint64_t{1} << index;
                }
                ++index;
            }
            e.u64(mask);
        }
    }
    auto bytes = frame(e.bytes);
    require(
        bytes.size() <= static_cast<std::size_t>(bank_blocks) * translated_block_size,
        errc::no_space,
        "bounded pool directory is full"
    );
    bytes.resize(static_cast<std::size_t>(bank_blocks) * translated_block_size);
    return bytes;
}

storage_pool::state_data storage_pool::decode(std::span<const std::uint8_t> bytes)
{
    auto payload = unframe(bytes);
    decoder d{payload};
    require(d.string() == "tauSHORA-native-pool", errc::unsupported, "unknown pool directory format");
    state_data s;
    s.version = d.u32();
    // Version 1 lacked the persistent balance state; it is no longer supported.
    require(s.version == 2, errc::unsupported, "unknown pool directory version");
    s.id = d.string();
    s.name = d.string();
    s.sequence = d.u64();
    auto count = d.u32();
    require(count && count <= 16, errc::corrupt, "invalid pool group count");
    for (std::uint32_t i = 0; i < count; ++i)
    {
        pool_group g;
        g.id = d.string();
        g.config.layout = static_cast<raid_layout>(d.u8());
        g.config.members = d.u32();
        g.block_size = d.u32();
        g.zones = d.u32();
        g.zone_blocks = d.u64();
        g.capacity_blocks = d.u64();
        s.groups.push_back(g);
    }
    count = d.u32();
    require(count <= 64, errc::corrupt, "invalid pool volume count");
    for (std::uint32_t i = 0; i < count; ++i)
    {
        auto name = d.string();
        pool_volume v;
        v.uuid = d.string();
        auto zones = d.u32();
        require(zones && zones <= 1024, errc::corrupt, "invalid pool volume extent count");
        for (std::uint32_t j = 0; j < zones; ++j)
        {
            v.extents.push_back(extent(d));
        }
        require(s.volumes.emplace(name, std::move(v)).second, errc::corrupt, "duplicate pool volume");
    }
    auto present = d.u8();
    require(present <= 1, errc::corrupt, "invalid pool move flag");
    if (present)
    {
        pool_move m;
        m.volume = d.string();
        m.zone = d.u32();
        m.destination = extent(d);
        m.source_generation = d.u64();
        m.blocks = d.u64();
        m.state = static_cast<zone_state>(d.u8());
        auto paused = d.u8();
        require(paused <= 1, errc::corrupt, "invalid pool move pause");
        m.paused = paused;
        s.move = m;
    }
    // Persistent balance campaign.
    {
        auto active = d.u8();
        require(active <= 1, errc::corrupt, "invalid pool balance flag");
        if (active)
        {
            pool_balance b;
            b.epoch = d.u64();
            b.completed = d.u64();
            auto paused = d.u8();
            require(paused <= 1, errc::corrupt, "invalid pool balance pause");
            b.paused = paused;
            auto mask = d.u64();
            require(
                mask && (s.volumes.size() == 64 || !(mask >> s.volumes.size())),
                errc::corrupt,
                "invalid balance scope bitmap"
            );
            unsigned index = 0;
            for (const auto& [name, v] : s.volumes)
            {
                (void)v;
                if (mask & (std::uint64_t{1} << index))
                {
                    b.volumes.push_back(name);
                }
                ++index;
            }
            s.balance = std::move(b);
        }
    }
    d.end();
    validate(s);
    return s;
}

void storage_pool::validate(const state_data& s)
{
    require(s.version == 2, errc::corrupt, "invalid pool directory version/state");
    require(
        !s.id.empty() && s.id.size() <= 40 && !s.name.empty() && s.name.size() <= 128 && s.sequence && !s.groups.empty()
            && s.groups.size() <= 16 && s.volumes.size() <= 64,
        errc::corrupt,
        "invalid pool directory header"
    );
    std::set<std::string> ids;
    for (const auto& g : s.groups)
    {
        g.config.validate();
        require(
            !g.id.empty() && g.id.size() <= 40 && ids.insert(g.id).second
                && (g.block_size == 512 || g.block_size == 4096) && g.zones && g.zones <= 1024 && g.capacity_blocks
                && g.zone_blocks >= g.capacity_blocks && g.zone_blocks <= UINT32_MAX,
            errc::corrupt,
            "invalid pool group geometry/identity"
        );
    }
    ids.clear();
    std::set<std::pair<std::uint32_t, std::uint32_t>> used;
    std::size_t total = 0;
    auto check_extent = [&](const pool_extent& x)
    {
        require(
            x.group < s.groups.size() && x.zone < s.groups[x.group].zones && used.emplace(x.group, x.zone).second,
            errc::corrupt,
            "pool zone ownership conflict"
        );
    };
    for (const auto& [name, v] : s.volumes)
    {
        require(
            !name.empty() && name.size() <= 128 && !v.uuid.empty() && v.uuid.size() <= 40 && ids.insert(v.uuid).second
                && !v.extents.empty(),
            errc::corrupt,
            "invalid pool volume identity"
        );
        for (const auto& x : v.extents)
        {
            check_extent(x);
            require(
                compatible(s.groups[v.extents[0].group], s.groups[x.group]),
                errc::corrupt,
                "pool volume changes protection/geometry"
            );
        }
        total += v.extents.size();
    }
    require(total <= 1024, errc::no_space, "bounded pool extent map is full");
    if (s.move)
    {
        const auto& m = *s.move;
        auto it = s.volumes.find(m.volume);
        require(
            it != s.volumes.end() && m.zone < it->second.extents.size(),
            errc::corrupt,
            "pool move source is missing"
        );
        check_extent(m.destination);
        const auto& source = it->second.extents[m.zone];
        require(
            source.group != m.destination.group && compatible(s.groups[source.group], s.groups[m.destination.group])
                && m.blocks <= s.groups[source.group].capacity_blocks && m.state <= zone_state::full
                && (m.state != zone_state::empty || !m.blocks)
                && (m.state != zone_state::full || m.blocks == s.groups[source.group].capacity_blocks)
                && m.destination.generation == m.source_generation && !m.destination.native_generation,
            errc::corrupt,
            "invalid pool move geometry/state"
        );
    }
    if (s.balance)
    {
        const auto& b = *s.balance;
        // Potential is at most 1024; each strict rational decrease is at least
        // 1/(1024*1024), so even the loosest possible campaign has this bound.
        require(
            b.epoch && b.epoch <= s.sequence && b.completed <= (std::uint64_t{1} << 30) && !b.volumes.empty()
                && b.volumes.size() <= 64 && std::is_sorted(b.volumes.begin(), b.volumes.end())
                && std::adjacent_find(b.volumes.begin(), b.volumes.end()) == b.volumes.end(),
            errc::corrupt,
            "invalid balance identity/scope"
        );
        for (const auto& name : b.volumes)
        {
            require(s.volumes.contains(name), errc::corrupt, "balance scope volume is missing");
        }
        require(
            !s.move
                || (s.move->paused == b.paused
                    && std::binary_search(b.volumes.begin(), b.volumes.end(), s.move->volume)),
            errc::corrupt,
            "balance migration disagrees with campaign"
        );
    }
}

std::unique_ptr<storage_pool> storage_pool::create(std::shared_ptr<stripe_array> anchor, const std::string& name)
{
    require(anchor && !name.empty() && name.size() <= 128, errc::invalid, "invalid pool anchor/name");
    auto b = binding(*anchor);
    auto total = anchor->report_zones().size();
    require(total >= 6, errc::no_space, "pool anchor needs four catalog zones and two data zones");
    require(
        anchor->block_size() <= translated_block_size && translated_block_size % anchor->block_size() == 0
            && anchor->report_zones()[0].capacity / (1 + translated_block_size / anchor->block_size())
                   >= catalog_blocks,
        errc::no_space,
        "anchor zones cannot hold the protected pool catalog and its GC reserve"
    );
    if (b.pool.empty())
    {
        pristine(*anchor);
        b.pool = random_uuid();
        b.group = random_uuid();
        b.catalog = prefix(b.pool, b.group) + "catalog";
        b.data = prefix(b.pool, b.group) + "data";
        anchor->initialize_volumes({{b.catalog, 4}, {b.data, static_cast<std::uint32_t>(total - 4)}});
    }
    require(!b.catalog.empty(), errc::invalid, "group is already bound as a data-only pool group");
    if (b.data.empty())
    {
        b.data = prefix(b.pool, b.group) + "data";
        anchor->create_volume(b.data, static_cast<std::uint32_t>(total - 4));
    }
    auto pool = std::unique_ptr<storage_pool>(new storage_pool);
    bool empty = true;
    for (const auto& z : anchor->report_volume(b.catalog))
    {
        empty &= z.state == zone_state::empty && z.wp == z.start;
    }
    if (empty)
    {
        pool->catalog_ = open_pool_catalog(anchor, b.catalog, catalog_blocks);
    }
    else
    {
        pool->catalog_ = open_pool_catalog(anchor, b.catalog, std::nullopt);
    }
    require(pool->catalog_->blocks() == catalog_blocks, errc::corrupt, "pool catalog allocation mismatch");
    auto root = pool->catalog_->read(0, 1);
    if (!std::all_of(root.begin(), root.end(), [](auto x) { return x == 0; }))
    {
        pool.reset();
        auto existing = std::make_unique<storage_pool>(std::vector{anchor});
        require(existing->name() == name, errc::invalid, "existing pool has a different name");
        return existing;
    }
    pool->state_.id = b.pool;
    pool->state_.name = name;
    pool->state_.groups.push_back(describe(anchor, b.group, b.data));
    pool->attached_.push_back({anchor, b.data, anchor->acquire_volume(b.data)});
    pool->commit(pool->state_);
    return pool;
}

storage_pool::storage_pool(std::vector<std::shared_ptr<stripe_array>> arrays)
{
    disjoint(arrays);
    std::vector<pool_binding> bindings;
    std::size_t anchor = arrays.size();
    for (std::size_t i = 0; i < arrays.size(); ++i)
    {
        auto b = binding(*arrays[i]);
        require(!b.data.empty(), errc::invalid, "group has no pool data binding");
        if (!b.catalog.empty())
        {
            require(anchor == arrays.size(), errc::invalid, "multiple pool catalog anchors");
            anchor = i;
        }
        bindings.push_back(b);
    }
    require(anchor < arrays.size(), errc::unavailable, "pool catalog anchor is unavailable");
    catalog_ = open_pool_catalog(arrays[anchor], bindings[anchor].catalog, std::nullopt);
    require(catalog_->blocks() == catalog_blocks, errc::corrupt, "pool catalog allocation mismatch");
    auto pointer = unframe(catalog_->read(0, 1));
    decoder d{pointer};
    require(
        d.string() == "tauSHORA-pool-root" && d.u32() == 1,
        errc::unsupported,
        "uninitialized or unknown pool root"
    );
    auto id = d.string();
    auto sequence = d.u64();
    auto bank = d.u8();
    auto checksum = d.u32();
    d.end();
    require(sequence && bank == sequence % 2, errc::corrupt, "invalid pool root bank");
    auto bytes = catalog_->read(1 + bank * bank_blocks, bank_blocks);
    require(crc32c(bytes) == checksum, errc::corrupt, "pool directory bank checksum mismatch");
    state_ = decode(bytes);
    require(
        state_.id == id && id == bindings[anchor].pool && sequence == state_.sequence
            && state_.groups[0].id == bindings[anchor].group,
        errc::corrupt,
        "pool root identity mismatch"
    );
    attached_.resize(state_.groups.size());
    for (std::size_t i = 0; i < arrays.size(); ++i)
    {
        const auto& b = bindings[i];
        require(b.pool == id, errc::invalid, "foreign pool group");
        auto found =
            std::find_if(state_.groups.begin(), state_.groups.end(), [&](const auto& g) { return g.id == b.group; });
        require(found != state_.groups.end(), errc::invalid, "group is not committed in this pool directory");
        auto n = static_cast<std::size_t>(found - state_.groups.begin());
        auto actual = describe(arrays[i], b.group, b.data);
        require(
            !attached_[n].array && compatible(*found, actual) && found->zones == actual.zones,
            errc::corrupt,
            "pool group identity/geometry conflict"
        );
        attached_[n] = {arrays[i], b.data, arrays[i]->acquire_volume(b.data)};
    }
}

void storage_pool::can_modify() const
{
    require(!poisoned_ && catalog_->writable(), errc::read_only, "pool catalog is read-only or needs recovery");
}

void storage_pool::commit(state_data next)
{
    can_modify();
    next.sequence = checked_add(state_.sequence, 1);
    auto bytes = encode(next);
    auto bank = next.sequence % 2;
    encoder e;
    e.string("tauSHORA-pool-root");
    e.u32(1);
    e.string(next.id);
    e.u64(next.sequence);
    e.u8(static_cast<std::uint8_t>(bank));
    e.u32(crc32c(bytes));
    auto root = frame(e.bytes);
    root.resize(translated_block_size);
    try
    {
        catalog_->write(1 + bank * bank_blocks, bytes);
        catalog_->flush();
        require(
            catalog_->read(1 + bank * bank_blocks, bank_blocks) == bytes,
            errc::corrupt,
            "pool directory readback failed"
        );
        catalog_->write(0, root);
        catalog_->flush();
        state_ = std::move(next);
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

std::string storage_pool::id() const
{
    std::scoped_lock lock(mutex_);
    return state_.id;
}

std::string storage_pool::name() const
{
    std::scoped_lock lock(mutex_);
    return state_.name;
}

std::vector<pool_group> storage_pool::groups() const
{
    std::scoped_lock lock(mutex_);
    return state_.groups;
}

std::map<std::string, pool_volume> storage_pool::volumes() const
{
    std::scoped_lock lock(mutex_);
    return state_.volumes;
}

std::optional<pool_move> storage_pool::move_status() const
{
    std::scoped_lock lock(mutex_);
    return state_.move;
}

std::uint64_t storage_pool::sequence() const
{
    std::scoped_lock lock(mutex_);
    return state_.sequence;
}

bool storage_pool::group_available(std::uint32_t group) const
{
    std::scoped_lock lock(mutex_);
    return group < attached_.size() && static_cast<bool>(attached_[group].array);
}

bool storage_pool::group_writable(std::uint32_t group) const
{
    std::scoped_lock lock(mutex_);
    return !poisoned_ && group < attached_.size() && attached_[group].array && attached_[group].array->writable();
}

const pool_volume& storage_pool::volume(const std::string& name) const
{
    auto it = state_.volumes.find(name);
    require(it != state_.volumes.end(), errc::invalid, "unknown pool volume");
    return it->second;
}

const storage_pool::attached_group& storage_pool::attached(std::uint32_t n) const
{
    require(n < attached_.size() && attached_[n].array, errc::unavailable, "pool data group is unavailable");
    return attached_[n];
}

storage_pool::attached_group& storage_pool::attached(std::uint32_t n)
{
    return const_cast<attached_group&>(std::as_const(*this).attached(n));
}

stripe_zone_report storage_pool::report(const pool_extent& x) const
{
    const auto& a = attached(x.group);
    auto r = a.array->report_volume_zone(a.volume, x.zone);
    require(r.generation >= x.native_generation, errc::corrupt, "pool extent generation regressed");
    r.generation = checked_add(x.generation, r.generation - x.native_generation);
    return r;
}

std::set<std::pair<std::uint32_t, std::uint32_t>> storage_pool::used() const
{
    std::set<std::pair<std::uint32_t, std::uint32_t>> result;
    for (const auto& [name, v] : state_.volumes)
    {
        (void)name;
        for (const auto& x : v.extents)
        {
            result.emplace(x.group, x.zone);
        }
    }
    if (state_.move)
    {
        result.emplace(state_.move->destination.group, state_.move->destination.zone);
    }
    return result;
}

void storage_pool::prepare(pool_extent& x)
{
    auto& a = attached(x.group);
    a.array->manage_volume(a.volume, x.zone, zone_op::reset, a.lease);
    x.native_generation = a.array->report_volume_zone(a.volume, x.zone).generation;
}

void storage_pool::add_group(std::shared_ptr<stripe_array> group)
{
    std::scoped_lock lock(mutex_);
    can_modify();
    require(static_cast<bool>(group), errc::invalid, "null pool group");
    std::vector<std::shared_ptr<stripe_array>> arrays{group};
    for (const auto& a : attached_)
    {
        if (a.array)
        {
            arrays.push_back(a.array);
        }
    }
    disjoint(arrays);
    auto b = binding(*group);
    auto reattach =
        b.pool == state_.id
        && std::any_of(state_.groups.begin(), state_.groups.end(), [&](const auto& g) { return g.id == b.group; });
    require(reattach || !state_.balance, errc::resource, "finish or cancel balance before changing pool groups");
    require(reattach || state_.groups.size() < 16, errc::no_space, "pool group limit");
    if (b.pool.empty())
    {
        pristine(*group);
        b.pool = state_.id;
        b.group = random_uuid();
        b.data = prefix(b.pool, b.group) + "data";
        group->initialize_volumes({{b.data, static_cast<std::uint32_t>(group->report_zones().size())}});
    }
    require(
        b.pool == state_.id && b.catalog.empty() && !b.data.empty(),
        errc::invalid,
        "candidate belongs to another pool or is a catalog anchor"
    );
    auto known =
        std::find_if(state_.groups.begin(), state_.groups.end(), [&](const auto& g) { return g.id == b.group; });
    if (known != state_.groups.end())
    {
        auto n = static_cast<std::size_t>(known - state_.groups.begin());
        auto actual = describe(group, b.group, b.data);
        require(
            !attached_[n].array && compatible(*known, actual) && known->zones == actual.zones,
            errc::invalid,
            "group already attached or changed geometry"
        );
        attached_[n] = {group, b.data, group->acquire_volume(b.data)};
        return;
    }
    auto lease = group->acquire_volume(b.data);
    for (const auto& z : group->report_volume(b.data))
    {
        require(z.state == zone_state::empty && z.wp == z.start, errc::invalid, "candidate group contains data");
    }
    auto next = state_;
    next.groups.push_back(describe(group, b.group, b.data));
    attached_group added{std::move(group), b.data, std::move(lease)};
    attached_.reserve(next.groups.size());
    commit(std::move(next));
    attached_.push_back(std::move(added));
}

std::vector<pool_extent> storage_pool::allocate(const pool_group& policy, std::uint32_t count)
{
    require(count && count <= 1024, errc::invalid, "invalid pool allocation count");
    auto occupied = used();
    std::vector<std::vector<std::uint32_t>> free(state_.groups.size());
    std::vector<std::size_t> assigned(state_.groups.size());
    std::size_t total = 0;
    for (std::uint32_t i = 0; i < state_.groups.size(); ++i)
    {
        if (attached_[i].array && attached_[i].array->writable() && compatible(policy, state_.groups[i]))
        {
            for (std::uint32_t z = 0; z < state_.groups[i].zones; ++z)
            {
                if (!occupied.contains({i, z}))
                {
                    free[i].push_back(z);
                }
                else
                {
                    ++assigned[i];
                }
            }
            total += free[i].size();
        }
    }
    require(total > count, errc::no_space, "pool allocation must retain a compatible migration reserve");
    std::vector<pool_extent> result;
    while (result.size() < count)
    {
        auto chosen = free.size();
        for (std::size_t i = 0; i < free.size(); ++i)
        {
            if (!free[i].empty() && (chosen == free.size() || assigned[i] < assigned[chosen]))
            {
                chosen = i;
            }
        }
        auto z = free[chosen].front();
        free[chosen].erase(free[chosen].begin());
        ++assigned[chosen];
        result.push_back({static_cast<std::uint32_t>(chosen), z, 0, 0});
    }
    return result;
}

void storage_pool::create_volume(const std::string& name, std::uint32_t count, const std::string& policy_id)
{
    std::scoped_lock lock(mutex_);
    can_modify();
    require(!state_.balance, errc::resource, "finish or cancel balance before allocating volumes");
    require(
        !name.empty() && name.size() <= 128 && !state_.volumes.contains(name),
        errc::invalid,
        "invalid or duplicate pool volume"
    );
    auto policy = policy_id.empty() ? state_.groups.begin()
                                    : std::find_if(
                                          state_.groups.begin(),
                                          state_.groups.end(),
                                          [&](const auto& g) { return g.id == policy_id; }
                                      );
    require(policy != state_.groups.end(), errc::invalid, "unknown pool protection policy group");
    auto xs = allocate(*policy, count);
    auto next = state_;
    next.volumes.emplace(name, pool_volume{random_uuid(), xs});
    next.sequence = checked_add(state_.sequence, 1);
    (void)encode(next);
    try
    {
        for (auto& x : next.volumes.at(name).extents)
        {
            prepare(x);
        }
        commit(std::move(next));
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

std::uint32_t storage_pool::block_size(const std::string& name) const
{
    std::scoped_lock lock(mutex_);
    return state_.groups[volume(name).extents.front().group].block_size;
}

std::uint64_t storage_pool::anchor_stripe_bytes() const
{
    std::scoped_lock lock(mutex_);
    return attached(0).array->stripe_bytes();
}

bool storage_pool::volume_writable(const std::string& name) const
{
    std::scoped_lock lock(mutex_);
    const auto& v = volume(name);
    if (poisoned_ || !catalog_->writable())
    {
        return false;
    }
    return std::all_of(
        v.extents.begin(),
        v.extents.end(),
        [&](const pool_extent& x) { return attached_[x.group].array && attached_[x.group].array->writable(); }
    );
}

std::shared_ptr<void> storage_pool::acquire_volume(const std::string& name, bool stable)
{
    std::scoped_lock lock(mutex_);
    (void)volume(name);
    require(
        !stable || !state_.balance
            || !std::binary_search(state_.balance->volumes.begin(), state_.balance->volumes.end(), name),
        errc::resource,
        "finish or cancel balance before opening a stable view of its scope"
    );
    require(
        !stable || !state_.move || state_.move->volume != name,
        errc::resource,
        "finish pool migration before opening a stable volume view"
    );
    auto& owner = volume_leases_[name];
    require(owner.expired(), errc::resource, "pool volume already has an active view");
    auto token = std::make_shared<int>(0);
    owner = token;
    stable_views_[name] = stable;
    return token;
}

void storage_pool::authorize_volume(const std::string& name, const std::shared_ptr<void>& lease) const
{
    (void)volume(name);
    auto found = volume_leases_.find(name);
    if (found != volume_leases_.end())
    {
        if (auto active = found->second.lock())
        {
            require(
                active == lease && !active.owner_before(lease) && !lease.owner_before(active),
                errc::resource,
                "mutation requires the owning pool volume lease"
            );
            return;
        }
    }
    require(!lease, errc::invalid, "pool volume lease does not own this volume");
}

void storage_pool::grow_volume(const std::string& name, std::uint32_t count, const std::shared_ptr<void>& lease)
{
    std::scoped_lock lock(mutex_);
    can_modify();
    const auto& v = volume(name);
    require(!state_.balance, errc::resource, "finish or cancel balance before growing volumes");
    authorize_volume(name, lease);
    require(!lease || !stable_views_.at(name), errc::resource, "cannot grow a stable pool volume view");
    if (v.extents.size() >= 4)
    {
        require(
            !attached(0).array->has_index(index_name(name)),
            errc::unsupported,
            "cannot grow a translated backing volume"
        );
        const auto& first = v.extents.front();
        const auto& group = attached(first.group);
        auto sector =
            group.array->read_volume(group.volume, checked_mul(first.zone, state_.groups[first.group].zone_blocks), 1);
        require(!has_translated_header(sector, name), errc::unsupported, "cannot grow a translated backing volume");
    }
    auto xs = allocate(state_.groups[v.extents[0].group], count);
    auto next = state_;
    auto& extents = next.volumes.at(name).extents;
    extents.insert(extents.end(), xs.begin(), xs.end());
    next.sequence = checked_add(state_.sequence, 1);
    (void)encode(next);
    try
    {
        for (std::size_t i = v.extents.size(); i < extents.size(); ++i)
        {
            prepare(extents[i]);
        }
        commit(std::move(next));
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

std::vector<stripe_zone_report> storage_pool::report_volume(const std::string& name) const
{
    std::scoped_lock lock(mutex_);
    std::vector<stripe_zone_report> result;
    for (const auto& x : volume(name).extents)
    {
        auto r = report(x);
        auto offset = r.wp - r.start;
        r.start = checked_mul(result.size(), r.length);
        r.wp = r.start + offset;
        result.push_back(r);
    }
    return result;
}

std::function<byte_buffer()> storage_pool::record_read(
    const std::string& name,
    std::uint64_t lba,
    std::uint32_t sectors
) const
{
    std::scoped_lock lock(mutex_);
    require_healthy();
    const auto& v = volume(name);
    const auto length = state_.groups[v.extents.front().group].zone_blocks;
    const auto& extent = v.extents.at(lba / length);
    const auto& group = attached(extent.group);
    return group.array->record_read(group.volume, extent.zone * length + lba % length, sectors);
}

byte_buffer storage_pool::read(const std::string& name, std::uint64_t lba, std::uint32_t blocks) const
{
    std::scoped_lock lock(mutex_);
    require_healthy();
    const auto& v = volume(name);
    const auto& g = state_.groups[v.extents[0].group];
    auto limit = checked_mul(v.extents.size(), g.zone_blocks);
    require(
        lba <= limit && blocks <= limit - lba && checked_mul(blocks, g.block_size) <= 1_MiB,
        errc::bounds,
        "pool read exceeds volume or I/O limit"
    );
    if (blocks && blocks <= g.zone_blocks - lba % g.zone_blocks)
    {
        const auto& x = v.extents[lba / g.zone_blocks];
        const auto& a = attached(x.group);
        return a.array->read_volume(a.volume, x.zone * g.zone_blocks + lba % g.zone_blocks, blocks);
    }
    byte_buffer result;
    result.reserve(static_cast<std::size_t>(blocks) * g.block_size);
    while (blocks)
    {
        const auto& x = v.extents[lba / g.zone_blocks];
        const auto& a = attached(x.group);
        auto n = static_cast<std::uint32_t>(std::min<std::uint64_t>(blocks, g.zone_blocks - lba % g.zone_blocks));
        auto bytes = a.array->read_volume(a.volume, x.zone * g.zone_blocks + lba % g.zone_blocks, n);
        result.insert(result.end(), bytes.begin(), bytes.end());
        lba += n;
        blocks -= n;
    }
    return result;
}

void storage_pool::mutable_zone(const std::string& name, std::uint32_t zone) const
{
    // The catalog's exclusive writer ownership also fences data-only writers.
    can_modify();
    require(
        !state_.move || state_.move->volume != name || state_.move->zone != zone,
        errc::resource,
        "pool zone is frozen for migration"
    );
}

void storage_pool::write_locked(
    const std::string& name,
    std::uint64_t lba,
    std::span<const std::uint8_t> bytes,
    bool fua,
    const stripe_array::index_update* update
)
{
    require_healthy();
    const auto& v = volume(name);
    const auto& g = state_.groups[v.extents[0].group];
    auto index = lba / g.zone_blocks;
    const auto limit = update && index < v.extents.size() && v.extents[index].group == 0
                           ? stripe_array::indexed_write_limit(attached(0).array->stripe_bytes())
                           : 1_MiB;
    require(
        index < v.extents.size() && !bytes.empty() && bytes.size() % g.block_size == 0 && bytes.size() <= limit
            && bytes.size() / g.block_size <= g.capacity_blocks - std::min(g.capacity_blocks, lba % g.zone_blocks),
        errc::bounds,
        "pool write exceeds one zone"
    );
    mutable_zone(name, static_cast<std::uint32_t>(index));
    const auto& x = v.extents[index];
    auto& a = attached(x.group);
    // The anchor cannot commit another group's write pointer with its map change. A translated write
    // outside group 0 therefore makes its data durable (FUA) before the map change that references it
    // is applied in group 0 (RFC 0023 J3, 5.4); that change completes in RAM like any write. After a
    // crash, the group's write pointer may lead the durable map: recovery treats the records the map
    // never published as dead space.
    const bool cross_group = update && x.group != 0;
    a.array->write_volume(
        a.volume,
        x.zone * g.zone_blocks + lba % g.zone_blocks,
        bytes,
        a.lease,
        x.group == 0 ? update : nullptr,
        default_stripe_verification,
        cross_group
    );
    if (cross_group)
    {
        const auto& anchor = attached(0);
        anchor.array->index_apply(anchor.volume, update->id, update->changes, update->context, anchor.lease);
    }
    // A FUA pool write covers every request completed before it, in every group. In the D8 build the
    // arrays commit each write themselves; only a cross-group map change is left to commit.
    if (fua || (per_request_durability && cross_group))
    {
        flush_locked();
    }
}

void storage_pool::write(
    const std::string& name,
    std::uint64_t lba,
    std::span<const std::uint8_t> bytes,
    const std::shared_ptr<void>& lease,
    bool fua
)
{
    std::scoped_lock lock(mutex_);
    authorize_volume(name, lease);
    write_locked(name, lba, bytes, fua);
}

void storage_pool::write_indexed(
    const std::string& name,
    std::uint64_t lba,
    std::span<const std::uint8_t> bytes,
    std::span<const paged_index::index_change> changes,
    byte_buffer context,
    const std::shared_ptr<void>& lease,
    bool fua
)
{
    std::scoped_lock lock(mutex_);
    authorize_volume(name, lease);
    stripe_array::index_update update{index_name(name), changes, std::move(context)};
    write_locked(name, lba, bytes, fua, &update);
}

std::uint64_t storage_pool::append(
    const std::string& name,
    std::uint32_t zone,
    std::span<const std::uint8_t> bytes,
    const std::shared_ptr<void>& lease,
    bool fua
)
{
    std::scoped_lock lock(mutex_);
    authorize_volume(name, lease);
    const auto& v = volume(name);
    require(zone < v.extents.size(), errc::bounds, "pool append zone out of bounds");
    auto r = report(v.extents[zone]);
    require(r.state != zone_state::full, errc::invalid, "cannot append to a full pool zone");
    auto lba = checked_add(checked_mul(zone, r.length), r.wp - r.start);
    write_locked(name, lba, bytes, fua);
    return lba;
}

void storage_pool::manage(const std::string& name, std::uint32_t zone, zone_op op, const std::shared_ptr<void>& lease)
{
    std::scoped_lock lock(mutex_);
    require_healthy();
    authorize_volume(name, lease);
    const auto& v = volume(name);
    require(zone < v.extents.size(), errc::bounds, "pool zone out of bounds");
    mutable_zone(name, zone);
    const auto& x = v.extents[zone];
    if (op == zone_op::reset)
    {
        (void)checked_add(report(x).generation, 1);
    }
    // Reset and finish commit their group before they complete; open and close are volatile (2.2).
    auto& a = attached(x.group);
    a.array->manage_volume(a.volume, x.zone, op, a.lease);
}

void storage_pool::flush() const
{
    std::scoped_lock lock(mutex_);
    flush_locked();
}

void storage_pool::require_healthy() const
{
    require(!poisoned_, errc::io, "pool needs reassembly after a failed commit");
}

void storage_pool::flush_locked() const
{
    require_healthy();
    // Dependencies point only from the anchor to data groups: a map change in group 0 may reference
    // records in group n, never the reverse. Cross-group data is already durable (FUA) before its map
    // change exists, so committing the anchor last is defence in depth (RFC 0023 6.4).
    try
    {
        for (std::size_t i = 1; i <= attached_.size(); ++i)
        {
            const auto& a = attached_[i % attached_.size()];
            if (a.array)
            {
                a.array->flush();
            }
        }
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

void storage_pool::close()
{
    std::scoped_lock lock(mutex_);
    require_healthy();
    try
    {
        for (std::size_t i = 1; i <= attached_.size(); ++i)
        {
            const auto& a = attached_[i % attached_.size()];
            if (a.array)
            {
                a.array->close();
            }
        }
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

void storage_pool::scrub() const
{
    std::scoped_lock lock(mutex_);
    for (std::uint32_t i = 0; i < attached_.size(); ++i)
    {
        attached(i).array->scrub();
    }
    catalog_->scrub();
}

void storage_pool::begin_move(
    const std::string& name,
    std::uint32_t zone,
    const std::string& target,
    const std::shared_ptr<void>& lease,
    bool paused
)
{
    std::scoped_lock lock(mutex_);
    require(!state_.balance, errc::resource, "balance owns pool migration");
    begin_move_locked(name, zone, target, lease, paused);
}

void storage_pool::begin_move_locked(
    const std::string& name,
    std::uint32_t zone,
    const std::string& target,
    const std::shared_ptr<void>& lease,
    bool paused
)
{
    authorize_volume(name, lease);
    can_modify();
    require(!state_.move, errc::resource, "pool migration already active");
    require(!lease || !stable_views_.at(name), errc::resource, "cannot move a stable pool volume view");
    for (const auto& a : attached_)
    {
        if (a.array)
        {
            require(!a.array->rebuild_status(), errc::resource, "finish member replacement before migration");
        }
    }
    const auto& v = volume(name);
    require(zone < v.extents.size(), errc::bounds, "pool migration zone out of bounds");
    const auto& source = v.extents[zone];
    auto it = std::find_if(state_.groups.begin(), state_.groups.end(), [&](const auto& g) { return g.id == target; });
    require(
        it != state_.groups.end() && compatible(state_.groups[source.group], *it),
        errc::invalid,
        "migration changes geometry/protection"
    );
    auto group = static_cast<std::uint32_t>(it - state_.groups.begin());
    require(group != source.group, errc::invalid, "migration target is the source group");
    require(attached(group).array->writable(), errc::read_only, "migration destination is read-only");
    auto occupied = used();
    std::uint32_t spare = 0;
    while (spare < it->zones && occupied.contains({group, spare}))
    {
        ++spare;
    }
    require(spare < it->zones, errc::no_space, "target group has no free migration zone");
    // The catalog freezes the source's write pointer: make it durable first, so a reassembled source
    // never holds less than the record (RFC 0023 5.4).
    attached(source.group).array->flush();
    auto r = report(source);
    auto next = state_;
    next.move = pool_move{name, zone, {group, spare, r.generation, 0}, r.generation, r.wp - r.start, r.state, paused};
    commit(std::move(next));
    scan_ = {};
}

bool storage_pool::step_move(std::size_t max_bytes)
{
    std::scoped_lock lock(mutex_);
    require(!state_.balance, errc::resource, "balance owns pool migration");
    return step_move_locked(max_bytes);
}

bool storage_pool::step_move_locked(std::size_t max_bytes)
{
    can_modify();
    auto m = require_value(state_.move, errc::invalid, "no pool migration");
    if (m.paused)
    {
        return false;
    }
    const auto& x = volume(m.volume).extents[m.zone];
    const auto& g = state_.groups[x.group];
    require(max_bytes >= g.block_size && max_bytes <= 1_MiB, errc::bounds, "invalid pool copy budget");
    const auto& src = attached(x.group);
    auto& dst = attached(m.destination.group);
    auto r = report(x);
    require(
        r.generation == m.source_generation && r.wp - r.start == m.blocks
            && durable_state(r.state, r.wp - r.start) == durable_state(m.state, m.blocks),
        errc::corrupt,
        "frozen pool migration source changed"
    );
    try
    {
        if (!scan_.initialized)
        {
            prepare(m.destination);
            scan_.initialized = true;
            return false;
        }
        auto n = static_cast<std::uint32_t>(std::min<std::uint64_t>(m.blocks - scan_.cursor, max_bytes / g.block_size));
        if (n)
        {
            auto bytes = src.array->read_volume(src.volume, x.zone * g.zone_blocks + scan_.cursor, n);
            if (!scan_.verifying)
            {
                dst.array->append_volume(dst.volume, m.destination.zone, bytes, dst.lease);
            }
            else
            {
                require(
                    dst.array->read_volume(dst.volume, m.destination.zone * g.zone_blocks + scan_.cursor, n) == bytes,
                    errc::corrupt,
                    "pool migration readback mismatch"
                );
            }
            scan_.cursor += n;
        }
        if (scan_.cursor < m.blocks)
        {
            return false;
        }
        if (!scan_.verifying)
        {
            scan_.cursor = 0;
            scan_.verifying = true;
            return false;
        }
        // The destination takes the source's current state, not the recorded one: open and close are
        // volatile, so a source frozen while open reassembles closed, or empty without data (2.2).
        if (r.state == zone_state::full)
        {
            dst.array->manage_volume(dst.volume, m.destination.zone, zone_op::finish, dst.lease);
        }
        else if (r.state == zone_state::closed)
        {
            dst.array->manage_volume(dst.volume, m.destination.zone, zone_op::close, dst.lease);
        }
        else if (r.state == zone_state::explicit_open)
        {
            dst.array->manage_volume(dst.volume, m.destination.zone, zone_op::open, dst.lease);
        }
        // The copy must be durable before the catalog commit that points to it; that commit, flushed,
        // happens before the source zone can be reset for reuse (5.4).
        dst.array->flush();
        m.destination.native_generation = dst.array->report_volume_zone(dst.volume, m.destination.zone).generation;
        auto next = state_;
        next.volumes.at(m.volume).extents[m.zone] = m.destination;
        next.move.reset();
        if (next.balance)
        {
            next.balance->completed = checked_add(next.balance->completed, 1);
        }
        commit(std::move(next));
        scan_ = {};
        return true;
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

void storage_pool::pause_move(bool paused)
{
    std::scoped_lock lock(mutex_);
    require(!state_.balance, errc::resource, "balance owns pool migration");
    auto next = state_;
    require_value(next.move, errc::invalid, "no pool migration").paused = paused;
    commit(std::move(next));
}

void storage_pool::cancel_move()
{
    std::scoped_lock lock(mutex_);
    require(!state_.balance, errc::resource, "balance owns pool migration");
    require(state_.move.has_value(), errc::invalid, "no pool migration");
    auto next = state_;
    next.move.reset();
    commit(std::move(next));
    scan_ = {};
}
} // namespace tau::shora
