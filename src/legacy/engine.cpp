#include <tau/shora/legacy/engine.hpp>

#include <algorithm>
#include <set>

namespace tau::shora
{
namespace
{
constexpr std::uint32_t max_zones = 128;

void count_bound(std::uint32_t count, std::uint32_t max)
{
    require(count <= max, errc::corrupt, "metadata count exceeds limit");
}

void range(std::uint64_t lba, std::uint64_t blocks, std::uint64_t capacity)
{
    require(blocks && lba <= capacity && blocks <= capacity - lba, errc::bounds, "volume range out of bounds");
}
} // namespace

byte_buffer legacy_engine::encode(const legacy_pool_state& s)
{
    encoder e;
    e.u32(1);
    e.u32(s.geometry.block_size);
    e.u64(s.geometry.zone_blocks);
    e.u64(s.geometry.capacity_blocks);
    e.u32(s.geometry.max_open);
    e.u32(s.geometry.max_active);
    e.u32(static_cast<std::uint32_t>(s.zones.size()));
    for (const auto& z : s.zones)
    {
        e.u64(z.generation);
        e.u64(z.wp);
        e.u8(static_cast<std::uint8_t>(z.state));
        e.blob(z.data);
    }
    e.u32(static_cast<std::uint32_t>(s.volumes.size()));
    for (const auto& [id, v] : s.volumes)
    {
        e.string(id);
        e.u8(static_cast<std::uint8_t>(v.mode));
        e.u32(static_cast<std::uint32_t>(v.extents.size()));
        for (auto extent : v.extents)
        {
            e.u32(extent);
        }
        e.u32(static_cast<std::uint32_t>(v.log.size()));
        for (const auto& r : v.log)
        {
            e.u64(r.lba);
            e.blob(r.data);
        }
        e.u32(static_cast<std::uint32_t>(v.base.size()));
        for (const auto& [lba, data] : v.base)
        {
            e.u64(lba);
            e.blob(data);
        }
    }
    e.u8(s.job.has_value());
    if (s.job)
    {
        e.u8(static_cast<std::uint8_t>(s.job->kind));
        e.string(s.job->volume);
        e.u32(s.job->progress);
        e.u8(s.job->paused);
        e.u8(s.job->complete);
    }
    return e.bytes;
}

legacy_pool_state legacy_engine::decode(const byte_buffer& bytes)
{
    decoder d{bytes};
    require(d.u32() == 1, errc::corrupt, "unknown pool format");
    legacy_pool_state s;
    s.geometry.block_size = d.u32();
    s.geometry.zone_blocks = d.u64();
    s.geometry.capacity_blocks = d.u64();
    s.geometry.max_open = d.u32();
    s.geometry.max_active = d.u32();
    s.geometry.validate();
    auto nz = d.u32();
    count_bound(nz, max_zones);
    for (std::uint32_t i = 0; i < nz; ++i)
    {
        zone_descriptor z;
        z.generation = d.u64();
        z.wp = d.u64();
        z.state = static_cast<zone_state>(d.u8());
        z.data = d.blob(checkpoint_store::max_payload);
        s.zones.push_back(std::move(z));
    }
    auto nv = d.u32();
    count_bound(nv, max_zones);
    for (std::uint32_t i = 0; i < nv; ++i)
    {
        legacy_volume v;
        v.id = d.string();
        v.mode = static_cast<volume_mode>(d.u8());
        auto ne = d.u32();
        count_bound(ne, max_zones);
        for (std::uint32_t j = 0; j < ne; ++j)
        {
            v.extents.push_back(d.u32());
        }
        auto nl = d.u32();
        count_bound(nl, log_limit);
        for (std::uint32_t j = 0; j < nl; ++j)
        {
            auto lba = d.u64();
            v.log.push_back({lba, d.blob(4096)});
        }
        auto nb = d.u32();
        count_bound(nb, checkpoint_store::max_payload / 512);
        for (std::uint32_t j = 0; j < nb; ++j)
        {
            auto lba = d.u64();
            require(v.base.emplace(lba, d.blob(4096)).second, errc::corrupt, "duplicate base mapping");
        }
        auto id = v.id;
        require(s.volumes.emplace(id, std::move(v)).second, errc::corrupt, "duplicate volume identity");
    }
    auto has_job = d.u8();
    require(has_job <= 1, errc::corrupt, "invalid job flag");
    if (has_job)
    {
        legacy_job j;
        j.kind = static_cast<legacy_job_kind>(d.u8());
        j.volume = d.string();
        j.progress = d.u32();
        auto paused = d.u8(), complete = d.u8();
        require(paused <= 1 && complete <= 1, errc::corrupt, "invalid job flags");
        j.paused = paused;
        j.complete = complete;
        s.job = j;
    }
    d.end();
    validate(s);
    return s;
}

void legacy_engine::validate(const legacy_pool_state& s)
{
    s.geometry.validate();
    require(s.zones.size() >= 2 && s.zones.size() <= max_zones, errc::invalid, "invalid pool zone count");
    std::set<std::uint32_t> owned;
    for (const auto& [id, v] : s.volumes)
    {
        require(
            !id.empty() && id.size() <= 128 && id == v.id && !v.extents.empty(),
            errc::corrupt,
            "invalid volume identity/extents"
        );
        require(
            v.mode == volume_mode::zoned || v.mode == volume_mode::conventional,
            errc::corrupt,
            "unknown volume mode"
        );
        for (auto i : v.extents)
        {
            require(i < s.zones.size() && owned.insert(i).second, errc::corrupt, "overlapping or invalid extent");
        }
        require(v.log.size() <= log_limit, errc::no_space, "HDD redo log full; destage required");
        if (v.mode == volume_mode::zoned)
        {
            require(v.log.empty() && v.base.empty(), errc::corrupt, "block map on zoned volume");
        }
        for (const auto& r : v.log)
        {
            require(
                r.lba < capacity(s, v) && (r.data.empty() || r.data.size() == s.geometry.block_size),
                errc::corrupt,
                "invalid log record"
            );
        }
        for (const auto& [lba, data] : v.base)
        {
            require(
                lba < capacity(s, v) && data.size() == s.geometry.block_size,
                errc::corrupt,
                "invalid block mapping"
            );
        }
    }
    require(owned.size() < s.zones.size(), errc::no_space, "one repair zone must remain reserved");
    for (std::size_t i = 0; i < s.zones.size(); ++i)
    {
        const auto& z = s.zones[i];
        require(
            z.state <= zone_state::full && z.wp <= s.geometry.capacity_blocks
                && z.data.size() % s.geometry.block_size == 0 && z.data.size() / s.geometry.block_size <= z.wp,
            errc::corrupt,
            "invalid zone record"
        );
        if (z.state == zone_state::full)
        {
            require(z.wp == s.geometry.capacity_blocks, errc::corrupt, "invalid full zone pointer");
        }
        else
        {
            require(
                z.data.size() / s.geometry.block_size == z.wp && z.wp < s.geometry.capacity_blocks,
                errc::corrupt,
                "invalid zone prefix"
            );
        }
        if (z.state == zone_state::empty)
        {
            require(z.wp == 0, errc::corrupt, "nonempty empty zone");
        }
        if (!owned.contains(static_cast<std::uint32_t>(i)))
        {
            require(z.state == zone_state::empty && z.data.empty(), errc::corrupt, "unowned live zone");
        }
    }
    check_zone_limits(s.zones, s.geometry);
    if (s.job)
    {
        require(
            s.job->kind == legacy_job_kind::scrub || s.job->kind == legacy_job_kind::rebalance,
            errc::corrupt,
            "unknown job kind"
        );
        auto& v = volume(s, s.job->volume);
        require(
            s.job->progress <= v.extents.size() && (!s.job->complete || s.job->progress == v.extents.size()),
            errc::corrupt,
            "invalid job progress"
        );
    }
}

legacy_engine::legacy_engine(checkpoint_store store, device_geometry geometry, std::uint32_t zones)
    : store_(std::move(store))
{
    require(store_.sequence() == 0, errc::invalid, "pool already initialized");
    require(zones >= 2 && zones <= max_zones, errc::invalid, "invalid pool zone count");
    state_.geometry = geometry;
    state_.zones.resize(zones);
    publish(state_);
}

legacy_engine::legacy_engine(checkpoint_store recovered)
    : store_(std::move(recovered))
    , state_(decode(store_.payload()))
{
}

void legacy_engine::publish(legacy_pool_state s)
{
    validate(s);
    auto bytes = encode(s);
    store_.commit(bytes);
    state_ = std::move(s);
    cache_.clear();
}

legacy_volume& legacy_engine::volume(legacy_pool_state& s, const std::string& id)
{
    auto it = s.volumes.find(id);
    require(it != s.volumes.end(), errc::invalid, "unknown volume");
    return it->second;
}

const legacy_volume& legacy_engine::volume(const legacy_pool_state& s, const std::string& id)
{
    auto it = s.volumes.find(id);
    require(it != s.volumes.end(), errc::invalid, "unknown volume");
    return it->second;
}

std::uint64_t legacy_engine::capacity(const legacy_pool_state& s, const legacy_volume& v)
{
    return checked_mul(
        v.extents.size(),
        v.mode == volume_mode::zoned ? s.geometry.zone_blocks : s.geometry.capacity_blocks
    );
}

std::vector<std::uint32_t> legacy_engine::allocate(const legacy_pool_state& s, std::uint32_t count)
{
    require(count > 0 && count < s.zones.size(), errc::no_space, "invalid allocation size");
    std::set<std::uint32_t> owned;
    for (const auto& [id, v] : s.volumes)
    {
        (void)id;
        owned.insert(v.extents.begin(), v.extents.end());
    }
    require(count < s.zones.size() - owned.size(), errc::no_space, "allocation would consume repair reserve");
    std::vector<std::uint32_t> out;
    for (std::uint32_t i = 0; i < s.zones.size() && out.size() < count; ++i)
    {
        if (!owned.contains(i))
        {
            out.push_back(i);
        }
    }
    return out;
}

void legacy_engine::create_volume(const std::string& id, volume_mode mode, std::uint32_t zones)
{
    std::lock_guard lock(mutex_);
    auto s = state_;
    require(!s.volumes.contains(id), errc::invalid, "volume already exists");
    legacy_volume v;
    v.id = id;
    v.mode = mode;
    v.extents = allocate(s, zones);
    s.volumes.emplace(id, std::move(v));
    publish(std::move(s));
}

void legacy_engine::grow_pool(std::uint32_t zones)
{
    std::lock_guard lock(mutex_);
    require(zones && zones <= max_zones - state_.zones.size(), errc::no_space, "invalid pool growth");
    auto s = state_;
    s.zones.resize(s.zones.size() + zones);
    publish(std::move(s));
}

void legacy_engine::grow_volume(const std::string& id, std::uint32_t zones)
{
    std::lock_guard lock(mutex_);
    auto s = state_;
    require(!s.job || s.job->complete || s.job->volume != id, errc::resource, "volume has an active job");
    auto extents = allocate(s, zones);
    auto& v = volume(s, id);
    v.extents.insert(v.extents.end(), extents.begin(), extents.end());
    if (s.job && s.job->volume == id)
    {
        s.job.reset();
    }
    publish(std::move(s));
}

std::uint64_t legacy_engine::append(const std::string& id, std::uint32_t zone, std::span<const std::uint8_t> data)
{
    std::lock_guard lock(mutex_);
    auto s = state_;
    auto& v = volume(s, id);
    require(v.mode == volume_mode::zoned && zone < v.extents.size(), errc::invalid, "invalid append target");
    auto& z = s.zones[v.extents[zone]];
    auto lba = zone * s.geometry.zone_blocks + z.wp;
    zone_write(z, s.geometry, z.wp, data);
    publish(std::move(s));
    return lba;
}

void legacy_engine::compact(legacy_volume& v)
{
    std::set<std::uint64_t> seen;
    std::vector<block_record> live;
    for (auto it = v.log.rbegin(); it != v.log.rend(); ++it)
    {
        if (seen.insert(it->lba).second)
        {
            live.push_back(*it);
        }
    }
    std::reverse(live.begin(), live.end());
    v.log = std::move(live);
}

void legacy_engine::write(const std::string& id, std::uint64_t lba, std::span<const std::uint8_t> data)
{
    std::lock_guard lock(mutex_);
    auto s = state_;
    auto& v = volume(s, id);
    auto bs = s.geometry.block_size;
    require(!data.empty() && data.size() % bs == 0, errc::invalid, "unaligned or empty write");
    range(lba, data.size() / bs, capacity(s, v));
    if (v.mode == volume_mode::zoned)
    {
        auto zone = lba / s.geometry.zone_blocks, offset = lba % s.geometry.zone_blocks;
        zone_write(s.zones[v.extents[zone]], s.geometry, offset, data);
    }
    else
    {
        require(data.size() / bs <= log_limit, errc::resource, "write exceeds log transaction limit");
        for (std::size_t i = 0; i < data.size() / bs; ++i)
        {
            v.log.push_back({lba + i, byte_buffer(data.begin() + i * bs, data.begin() + (i + 1) * bs)});
        }
        compact(v);
    }
    publish(std::move(s));
}

byte_buffer legacy_engine::read(const std::string& id, std::uint64_t lba, std::uint32_t blocks) const
{
    std::lock_guard lock(mutex_);
    auto& v = volume(state_, id);
    auto bs = state_.geometry.block_size;
    range(lba, blocks, capacity(state_, v));
    require(
        checked_mul(blocks, bs) <= checkpoint_store::max_payload,
        errc::resource,
        "read exceeds experimental I/O limit"
    );
    byte_buffer out(static_cast<std::size_t>(blocks) * bs);
    for (std::uint32_t i = 0; i < blocks; ++i)
    {
        auto address = lba + i;
        auto key = std::make_pair(id, address);
        byte_buffer block(bs);
        if (auto cached = cache_.find(key); cached != cache_.end())
        {
            block = cached->second;
        }
        else
        {
            if (v.mode == volume_mode::zoned)
            {
                auto zone = address / state_.geometry.zone_blocks, offset = address % state_.geometry.zone_blocks;
                const auto& z = state_.zones[v.extents[zone]];
                if (offset < z.data.size() / bs)
                {
                    std::copy_n(z.data.begin() + offset * bs, bs, block.begin());
                }
            }
            else
            {
                auto record =
                    std::find_if(v.log.rbegin(), v.log.rend(), [address](const auto& r) { return r.lba == address; });
                if (record != v.log.rend())
                {
                    if (!record->data.empty())
                    {
                        block = record->data;
                    }
                }
                else if (auto it = v.base.find(address); it != v.base.end())
                {
                    block = it->second;
                }
            }
            if (cache_capacity_)
            {
                if (cache_.size() >= cache_capacity_)
                {
                    cache_.erase(cache_.begin());
                }
                cache_.emplace(std::move(key), block);
            }
        }
        std::copy(block.begin(), block.end(), out.begin() + i * bs);
    }
    return out;
}

void legacy_engine::manage(const std::string& id, std::uint32_t zone, zone_op op)
{
    std::lock_guard lock(mutex_);
    auto s = state_;
    auto& v = volume(s, id);
    require(v.mode == volume_mode::zoned && zone < v.extents.size(), errc::invalid, "invalid zone operation");
    zone_manage(s.zones[v.extents[zone]], s.geometry, op);
    publish(std::move(s));
}

void legacy_engine::discard(const std::string& id, std::uint64_t lba, std::uint32_t blocks)
{
    std::lock_guard lock(mutex_);
    auto s = state_;
    auto& v = volume(s, id);
    require(v.mode == volume_mode::conventional, errc::unsupported, "native discard requires explicit zone reset");
    range(lba, blocks, capacity(s, v));
    require(blocks <= log_limit, errc::resource, "discard exceeds transaction limit");
    for (std::uint32_t i = 0; i < blocks; ++i)
    {
        v.log.push_back({lba + i, {}});
    }
    compact(v);
    publish(std::move(s));
}

void legacy_engine::write_zeroes(const std::string& id, std::uint64_t lba, std::uint32_t blocks)
{
    // Discard has deterministic zero-read semantics for conventional volumes.
    discard(id, lba, blocks);
}

void legacy_engine::destage(const std::string& id, std::uint32_t records)
{
    std::lock_guard lock(mutex_);
    auto s = state_;
    auto& v = volume(s, id);
    require(v.mode == volume_mode::conventional && records > 0, errc::invalid, "invalid destage request");
    auto count = std::min<std::size_t>(records, v.log.size());
    for (std::size_t i = 0; i < count; ++i)
    {
        const auto& r = v.log[i];
        if (r.data.empty())
        {
            v.base.erase(r.lba);
        }
        else
        {
            v.base[r.lba] = r.data;
        }
    }
    v.log.erase(v.log.begin(), v.log.begin() + count);
    publish(std::move(s));
}

void legacy_engine::gc(const std::string& id)
{
    std::lock_guard lock(mutex_);
    auto s = state_;
    auto& v = volume(s, id);
    require(v.mode == volume_mode::conventional, errc::invalid, "GC requires a conventional volume");
    compact(v);
    publish(std::move(s));
}

void legacy_engine::flush() const
{
    std::lock_guard lock(mutex_);
    require(store_.writable(), errc::read_only, "flush requires a healthy store");
    store_.scrub();
}

void legacy_engine::start_job(legacy_job_kind kind, const std::string& id)
{
    std::lock_guard lock(mutex_);
    auto s = state_;
    (void)volume(s, id);
    require(!s.job || s.job->complete, errc::resource, "a job is already active");
    s.job = legacy_job{kind, id, 0, false, false};
    publish(std::move(s));
}

void legacy_engine::pause_job(bool paused)
{
    std::lock_guard lock(mutex_);
    auto s = state_;
    require(s.job && !s.job->complete, errc::invalid, "no active job");
    s.job->paused = paused;
    publish(std::move(s));
}

void legacy_engine::cancel_job()
{
    std::lock_guard lock(mutex_);
    require(state_.job && !state_.job->complete, errc::invalid, "no active job");
    // Each completed step is already committed; no unpublished reservation
    // survives between steps in the snapshot backend.
    publish(legacy_pool_state{state_.geometry, state_.zones, state_.volumes, std::nullopt});
}

bool legacy_engine::step_job()
{
    std::lock_guard lock(mutex_);
    require(state_.job.has_value(), errc::invalid, "no job");
    if (state_.job->complete || state_.job->paused)
    {
        return state_.job->complete;
    }
    auto s = state_;
    auto& j = *s.job;
    auto& v = volume(s, j.volume);
    store_.scrub();
    if (j.kind == legacy_job_kind::rebalance)
    {
        // Relocate one whole logical extent using the reserved free slot. The
        // snapshot commit publishes copy and ownership switch atomically.
        std::set<std::uint32_t> owned;
        for (const auto& [id, entry] : s.volumes)
        {
            (void)id;
            owned.insert(entry.extents.begin(), entry.extents.end());
        }
        std::uint32_t dest = 0;
        while (owned.contains(dest))
        {
            ++dest;
        }
        auto source = v.extents[j.progress];
        s.zones[dest] = s.zones[source];
        s.zones[source] = zone_descriptor{};
        v.extents[j.progress] = dest;
    }
    ++j.progress;
    j.complete = j.progress == v.extents.size();
    auto complete = j.complete;
    publish(std::move(s));
    return complete;
}

legacy_pool_state legacy_engine::state() const
{
    std::lock_guard lock(mutex_);
    return state_;
}

bool legacy_engine::writable() const
{
    std::lock_guard lock(mutex_);
    return store_.writable();
}

void legacy_engine::set_cache_capacity(std::size_t blocks)
{
    std::lock_guard lock(mutex_);
    require(blocks <= 1024, errc::resource, "cache limit exceeded");
    cache_capacity_ = blocks;
    cache_.clear();
}

void legacy_engine::drop_cache()
{
    std::lock_guard lock(mutex_);
    cache_.clear();
}
} // namespace tau::shora
