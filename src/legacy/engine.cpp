#include <tau/shora/legacy/engine.hpp>
#include <algorithm>
#include <set>

namespace tau::shora {
namespace {
constexpr std::uint32_t max_zones = 128;
void count_bound(std::uint32_t count, std::uint32_t max) { require(count <= max, Errc::corrupt, "metadata count exceeds limit"); }
void range(std::uint64_t lba, std::uint64_t blocks, std::uint64_t capacity) {
    require(blocks && lba <= capacity && blocks <= capacity - lba, Errc::bounds, "volume range out of bounds");
}
}
Bytes Engine::encode(const PoolState& s) {
    Encoder e; e.u32(1); e.u32(s.geometry.block_size); e.u64(s.geometry.zone_blocks); e.u64(s.geometry.capacity_blocks);
    e.u32(s.geometry.max_open); e.u32(s.geometry.max_active); e.u32(static_cast<std::uint32_t>(s.zones.size()));
    for (const auto& z : s.zones) { e.u64(z.generation); e.u64(z.wp); e.u8(static_cast<std::uint8_t>(z.state)); e.blob(z.data); }
    e.u32(static_cast<std::uint32_t>(s.volumes.size()));
    for (const auto& [id, v] : s.volumes) {
        e.string(id); e.u8(static_cast<std::uint8_t>(v.mode)); e.u32(static_cast<std::uint32_t>(v.extents.size()));
        for (auto extent : v.extents) e.u32(extent);
        e.u32(static_cast<std::uint32_t>(v.log.size()));
        for (const auto& r : v.log) { e.u64(r.lba); e.blob(r.data); }
        e.u32(static_cast<std::uint32_t>(v.base.size()));
        for (const auto& [lba, data] : v.base) { e.u64(lba); e.blob(data); }
    }
    e.u8(s.job.has_value());
    if (s.job) { e.u8(static_cast<std::uint8_t>(s.job->kind)); e.string(s.job->volume); e.u32(s.job->progress); e.u8(s.job->paused); e.u8(s.job->complete); }
    return e.bytes;
}
PoolState Engine::decode(const Bytes& bytes) {
    Decoder d{bytes}; require(d.u32() == 1, Errc::corrupt, "unknown pool format"); PoolState s;
    s.geometry.block_size = d.u32(); s.geometry.zone_blocks = d.u64(); s.geometry.capacity_blocks = d.u64();
    s.geometry.max_open = d.u32(); s.geometry.max_active = d.u32(); s.geometry.validate();
    auto nz = d.u32(); count_bound(nz, max_zones);
    for (std::uint32_t i = 0; i < nz; ++i) {
        Zone z; z.generation = d.u64(); z.wp = d.u64(); z.state = static_cast<ZoneState>(d.u8()); z.data = d.blob(Store::max_payload); s.zones.push_back(std::move(z));
    }
    auto nv = d.u32(); count_bound(nv, max_zones);
    for (std::uint32_t i = 0; i < nv; ++i) {
        Volume v; v.id = d.string(); v.mode = static_cast<VolumeMode>(d.u8()); auto ne = d.u32(); count_bound(ne, max_zones);
        for (std::uint32_t j = 0; j < ne; ++j) v.extents.push_back(d.u32());
        auto nl = d.u32(); count_bound(nl, log_limit);
        for (std::uint32_t j = 0; j < nl; ++j) { auto lba = d.u64(); v.log.push_back({lba, d.blob(4096)}); }
        auto nb = d.u32(); count_bound(nb, Store::max_payload / 512);
        for (std::uint32_t j = 0; j < nb; ++j) {
            auto lba = d.u64(); require(v.base.emplace(lba, d.blob(4096)).second, Errc::corrupt, "duplicate base mapping");
        }
        auto id = v.id; require(s.volumes.emplace(id, std::move(v)).second, Errc::corrupt, "duplicate volume identity");
    }
    auto has_job = d.u8(); require(has_job <= 1, Errc::corrupt, "invalid job flag");
    if (has_job) {
        Job j; j.kind = static_cast<JobKind>(d.u8()); j.volume = d.string(); j.progress = d.u32();
        auto paused = d.u8(), complete = d.u8(); require(paused <= 1 && complete <= 1, Errc::corrupt, "invalid job flags");
        j.paused = paused; j.complete = complete; s.job = j;
    }
    d.end(); validate(s); return s;
}
void Engine::validate(const PoolState& s) {
    s.geometry.validate(); require(s.zones.size() >= 2 && s.zones.size() <= max_zones, Errc::invalid, "invalid pool zone count");
    std::set<std::uint32_t> owned;
    for (const auto& [id, v] : s.volumes) {
        require(!id.empty() && id.size() <= 128 && id == v.id && !v.extents.empty(), Errc::corrupt, "invalid volume identity/extents");
        require(v.mode == VolumeMode::zoned || v.mode == VolumeMode::conventional, Errc::corrupt, "unknown volume mode");
        for (auto i : v.extents) require(i < s.zones.size() && owned.insert(i).second, Errc::corrupt, "overlapping or invalid extent");
        require(v.log.size() <= log_limit, Errc::no_space, "HDD redo log full; destage required");
        if (v.mode == VolumeMode::zoned) require(v.log.empty() && v.base.empty(), Errc::corrupt, "block map on zoned volume");
        for (const auto& r : v.log) require(r.lba < capacity(s, v) && (r.data.empty() || r.data.size() == s.geometry.block_size), Errc::corrupt, "invalid log record");
        for (const auto& [lba, data] : v.base) require(lba < capacity(s, v) && data.size() == s.geometry.block_size, Errc::corrupt, "invalid block mapping");
    }
    require(owned.size() < s.zones.size(), Errc::no_space, "one repair zone must remain reserved");
    for (std::size_t i = 0; i < s.zones.size(); ++i) {
        const auto& z = s.zones[i];
        require(z.state <= ZoneState::full && z.wp <= s.geometry.capacity_blocks && z.data.size() % s.geometry.block_size == 0 &&
                z.data.size() / s.geometry.block_size <= z.wp, Errc::corrupt, "invalid zone record");
        if (z.state == ZoneState::full) require(z.wp == s.geometry.capacity_blocks, Errc::corrupt, "invalid full zone pointer");
        else require(z.data.size() / s.geometry.block_size == z.wp && z.wp < s.geometry.capacity_blocks, Errc::corrupt, "invalid zone prefix");
        if (z.state == ZoneState::empty) require(z.wp == 0, Errc::corrupt, "nonempty empty zone");
        if (!owned.contains(static_cast<std::uint32_t>(i))) require(z.state == ZoneState::empty && z.data.empty(), Errc::corrupt, "unowned live zone");
    }
    check_zone_limits(s.zones, s.geometry);
    if (s.job) {
        require(s.job->kind == JobKind::scrub || s.job->kind == JobKind::rebalance, Errc::corrupt, "unknown job kind");
        auto& v = volume(s, s.job->volume);
        require(s.job->progress <= v.extents.size() && (!s.job->complete || s.job->progress == v.extents.size()), Errc::corrupt, "invalid job progress");
    }
}
Engine::Engine(Store store, Geometry geometry, std::uint32_t zones) : store_(std::move(store)) {
    require(store_.sequence() == 0, Errc::invalid, "pool already initialized");
    require(zones >= 2 && zones <= max_zones, Errc::invalid, "invalid pool zone count");
    state_.geometry = geometry; state_.zones.resize(zones); publish(state_);
}
Engine::Engine(Store recovered) : store_(std::move(recovered)), state_(decode(store_.payload())) {}
void Engine::publish(PoolState s) {
    validate(s); auto bytes = encode(s); store_.commit(bytes); state_ = std::move(s); cache_.clear();
}
Volume& Engine::volume(PoolState& s, const std::string& id) {
    auto it = s.volumes.find(id); require(it != s.volumes.end(), Errc::invalid, "unknown volume"); return it->second;
}
const Volume& Engine::volume(const PoolState& s, const std::string& id) {
    auto it = s.volumes.find(id); require(it != s.volumes.end(), Errc::invalid, "unknown volume"); return it->second;
}
std::uint64_t Engine::capacity(const PoolState& s, const Volume& v) {
    return checked_mul(v.extents.size(), v.mode == VolumeMode::zoned ? s.geometry.zone_blocks : s.geometry.capacity_blocks);
}
std::vector<std::uint32_t> Engine::allocate(const PoolState& s, std::uint32_t count) {
    require(count > 0 && count < s.zones.size(), Errc::no_space, "invalid allocation size");
    std::set<std::uint32_t> owned;
    for (const auto& [id, v] : s.volumes) { (void)id; owned.insert(v.extents.begin(), v.extents.end()); }
    require(count < s.zones.size() - owned.size(), Errc::no_space, "allocation would consume repair reserve");
    std::vector<std::uint32_t> out;
    for (std::uint32_t i = 0; i < s.zones.size() && out.size() < count; ++i) if (!owned.contains(i)) out.push_back(i);
    return out;
}
void Engine::create_volume(const std::string& id, VolumeMode mode, std::uint32_t zones) {
    std::lock_guard lock(mutex_); auto s = state_;
    require(!s.volumes.contains(id), Errc::invalid, "volume already exists");
    Volume v; v.id = id; v.mode = mode; v.extents = allocate(s, zones); s.volumes.emplace(id, std::move(v)); publish(std::move(s));
}
void Engine::grow_pool(std::uint32_t zones) {
    std::lock_guard lock(mutex_); require(zones && zones <= max_zones - state_.zones.size(), Errc::no_space, "invalid pool growth");
    auto s = state_; s.zones.resize(s.zones.size() + zones); publish(std::move(s));
}
void Engine::grow_volume(const std::string& id, std::uint32_t zones) {
    std::lock_guard lock(mutex_); auto s = state_;
    require(!s.job || s.job->complete || s.job->volume != id, Errc::resource, "volume has an active job");
    auto extents = allocate(s, zones); auto& v = volume(s, id); v.extents.insert(v.extents.end(), extents.begin(), extents.end());
    if (s.job && s.job->volume == id) s.job.reset();
    publish(std::move(s));
}
std::uint64_t Engine::append(const std::string& id, std::uint32_t zone, std::span<const std::uint8_t> data) {
    std::lock_guard lock(mutex_); auto s = state_; auto& v = volume(s, id);
    require(v.mode == VolumeMode::zoned && zone < v.extents.size(), Errc::invalid, "invalid append target");
    auto& z = s.zones[v.extents[zone]]; auto lba = zone * s.geometry.zone_blocks + z.wp;
    zone_write(z, s.geometry, z.wp, data); publish(std::move(s)); return lba;
}
void Engine::compact(Volume& v) {
    std::set<std::uint64_t> seen; std::vector<BlockRecord> live;
    for (auto it = v.log.rbegin(); it != v.log.rend(); ++it) if (seen.insert(it->lba).second) live.push_back(*it);
    std::reverse(live.begin(), live.end()); v.log = std::move(live);
}
void Engine::write(const std::string& id, std::uint64_t lba, std::span<const std::uint8_t> data) {
    std::lock_guard lock(mutex_); auto s = state_; auto& v = volume(s, id); auto bs = s.geometry.block_size;
    require(!data.empty() && data.size() % bs == 0, Errc::invalid, "unaligned or empty write"); range(lba, data.size() / bs, capacity(s, v));
    if (v.mode == VolumeMode::zoned) {
        auto zone = lba / s.geometry.zone_blocks, offset = lba % s.geometry.zone_blocks;
        zone_write(s.zones[v.extents[zone]], s.geometry, offset, data);
    } else {
        require(data.size() / bs <= log_limit, Errc::resource, "write exceeds log transaction limit");
        for (std::size_t i = 0; i < data.size() / bs; ++i) v.log.push_back({lba + i, Bytes(data.begin() + i * bs, data.begin() + (i + 1) * bs)});
        compact(v);
    }
    publish(std::move(s));
}
Bytes Engine::read(const std::string& id, std::uint64_t lba, std::uint32_t blocks) const {
    std::lock_guard lock(mutex_); auto& v = volume(state_, id); auto bs = state_.geometry.block_size; range(lba, blocks, capacity(state_, v));
    require(checked_mul(blocks, bs) <= Store::max_payload, Errc::resource, "read exceeds experimental I/O limit");
    Bytes out(static_cast<std::size_t>(blocks) * bs);
    for (std::uint32_t i = 0; i < blocks; ++i) {
        auto address = lba + i; auto key = std::make_pair(id, address); Bytes block(bs);
        if (auto cached = cache_.find(key); cached != cache_.end()) block = cached->second;
        else {
            if (v.mode == VolumeMode::zoned) {
                auto zone = address / state_.geometry.zone_blocks, offset = address % state_.geometry.zone_blocks;
                const auto& z = state_.zones[v.extents[zone]];
                if (offset < z.data.size() / bs) std::copy_n(z.data.begin() + offset * bs, bs, block.begin());
            } else {
                auto record = std::find_if(v.log.rbegin(), v.log.rend(), [address](const auto& r) { return r.lba == address; });
                if (record != v.log.rend()) { if (!record->data.empty()) block = record->data; }
                else if (auto it = v.base.find(address); it != v.base.end()) block = it->second;
            }
            if (cache_capacity_) {
                if (cache_.size() >= cache_capacity_) cache_.erase(cache_.begin());
                cache_.emplace(std::move(key), block);
            }
        }
        std::copy(block.begin(), block.end(), out.begin() + i * bs);
    }
    return out;
}
void Engine::manage(const std::string& id, std::uint32_t zone, ZoneOp op) {
    std::lock_guard lock(mutex_); auto s = state_; auto& v = volume(s, id);
    require(v.mode == VolumeMode::zoned && zone < v.extents.size(), Errc::invalid, "invalid zone operation");
    zone_manage(s.zones[v.extents[zone]], s.geometry, op); publish(std::move(s));
}
void Engine::discard(const std::string& id, std::uint64_t lba, std::uint32_t blocks) {
    std::lock_guard lock(mutex_); auto s = state_; auto& v = volume(s, id);
    require(v.mode == VolumeMode::conventional, Errc::unsupported, "native discard requires explicit zone reset");
    range(lba, blocks, capacity(s, v)); require(blocks <= log_limit, Errc::resource, "discard exceeds transaction limit");
    for (std::uint32_t i = 0; i < blocks; ++i) v.log.push_back({lba + i, {}});
    compact(v); publish(std::move(s));
}
void Engine::write_zeroes(const std::string& id, std::uint64_t lba, std::uint32_t blocks) {
    // Discard has deterministic zero-read semantics for conventional volumes.
    discard(id, lba, blocks);
}
void Engine::destage(const std::string& id, std::uint32_t records) {
    std::lock_guard lock(mutex_); auto s = state_; auto& v = volume(s, id);
    require(v.mode == VolumeMode::conventional && records > 0, Errc::invalid, "invalid destage request");
    auto count = std::min<std::size_t>(records, v.log.size());
    for (std::size_t i = 0; i < count; ++i) {
        const auto& r = v.log[i]; if (r.data.empty()) v.base.erase(r.lba); else v.base[r.lba] = r.data;
    }
    v.log.erase(v.log.begin(), v.log.begin() + count); publish(std::move(s));
}
void Engine::gc(const std::string& id) {
    std::lock_guard lock(mutex_); auto s = state_; auto& v = volume(s, id);
    require(v.mode == VolumeMode::conventional, Errc::invalid, "GC requires a conventional volume"); compact(v); publish(std::move(s));
}
void Engine::flush() const {
    std::lock_guard lock(mutex_); require(store_.writable(), Errc::read_only, "flush requires a healthy store"); store_.scrub();
}
void Engine::start_job(JobKind kind, const std::string& id) {
    std::lock_guard lock(mutex_); auto s = state_; (void)volume(s, id);
    require(!s.job || s.job->complete, Errc::resource, "a job is already active"); s.job = Job{kind, id, 0, false, false}; publish(std::move(s));
}
void Engine::pause_job(bool paused) {
    std::lock_guard lock(mutex_); auto s = state_; require(s.job && !s.job->complete, Errc::invalid, "no active job");
    s.job->paused = paused; publish(std::move(s));
}
void Engine::cancel_job() {
    std::lock_guard lock(mutex_);
    require(state_.job && !state_.job->complete, Errc::invalid, "no active job");
    // Each completed step is already committed; no unpublished reservation
    // survives between steps in the snapshot backend.
    publish(PoolState{state_.geometry, state_.zones, state_.volumes, std::nullopt});
}
bool Engine::step_job() {
    std::lock_guard lock(mutex_); require(state_.job.has_value(), Errc::invalid, "no job");
    if (state_.job->complete || state_.job->paused) return state_.job->complete;
    auto s = state_; auto& j = *s.job; auto& v = volume(s, j.volume);
    store_.scrub();
    if (j.kind == JobKind::rebalance) {
        // Relocate one whole logical extent using the reserved free slot. The
        // snapshot commit publishes copy and ownership switch atomically.
        std::set<std::uint32_t> owned;
        for (const auto& [id, entry] : s.volumes) { (void)id; owned.insert(entry.extents.begin(), entry.extents.end()); }
        std::uint32_t dest = 0; while (owned.contains(dest)) ++dest;
        auto source = v.extents[j.progress]; s.zones[dest] = s.zones[source];
        s.zones[source] = Zone{}; v.extents[j.progress] = dest;
    }
    ++j.progress; j.complete = j.progress == v.extents.size(); auto complete = j.complete; publish(std::move(s)); return complete;
}
PoolState Engine::state() const { std::lock_guard lock(mutex_); return state_; }
bool Engine::writable() const { std::lock_guard lock(mutex_); return store_.writable(); }
void Engine::set_cache_capacity(std::size_t blocks) {
    std::lock_guard lock(mutex_); require(blocks <= 1024, Errc::resource, "cache limit exceeded"); cache_capacity_ = blocks; cache_.clear();
}
void Engine::drop_cache() { std::lock_guard lock(mutex_); cache_.clear(); }
}
