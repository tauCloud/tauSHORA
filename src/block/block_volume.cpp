#include <tau/shora/block/block_volume.hpp>
#include <tau/shora/device/file_device.hpp>
#include <tau/shora/pool/pool.hpp>

#include <algorithm>
#include <limits>
#include <numeric>

namespace tau::shora
{
namespace
{
constexpr std::uint32_t no_zone = UINT32_MAX, io_blocks = block_volume::max_scattered_blocks;

struct block_header
{
    std::uint32_t version;
    std::uint64_t blocks;
    std::uint32_t zones;
    std::uint64_t length, capacity;
};

block_header decode_header(std::span<const std::uint8_t> sector, const std::string& volume)
{
    auto payload = unframe(sector);
    decoder d{payload};
    require(d.string() == "tauSHORA-block-volume", errc::unsupported, "unknown translation format");
    auto version = d.u32();
    require(version >= 1 && version <= 4, errc::unsupported, "unknown translation version");
    require(
        d.string() == volume && d.u32() == block_volume::block_size,
        errc::corrupt,
        "translation identity/block size mismatch"
    );
    auto blocks = d.u64();
    require(
        !sector.empty() && d.u32() == sector.size()
            && d.u32() == (version < 4) + block_volume::block_size / sector.size(),
        errc::corrupt,
        "translation sector geometry mismatch"
    );
    block_header header{version, blocks, d.u32(), d.u64(), d.u64()};
    d.end();
    require(
        header.zones >= 4 && blocks && header.capacity && header.capacity <= header.length,
        errc::corrupt,
        "invalid translation header geometry"
    );
    return header;
}
} // namespace

bool block_volume::has_header(std::span<const std::uint8_t> sector, const std::string& volume)
{
    // Raw zoned volumes may contain arbitrary user data in their first sector.
    try
    {
        (void)decode_header(sector, volume);
        return true;
    }
    catch (const error&)
    {
        return false;
    }
}

void block_volume::geometry()
{
    sector_ = pool_ ? pool_->block_size(id_) : array_->block_size();
    require(
        sector_ <= block_size && block_size % sector_ == 0,
        errc::unsupported,
        "unsupported translation sector size"
    );
    record_sectors_ = block_size / sector_ + (packed_ ? 0 : 1);
    zones_ = native_report();
    require(zones_.size() >= 4, errc::no_space, "block translation needs a header and at least three data zones");
    auto slots = zones_[0].capacity / record_sectors_;
    require(slots && slots <= UINT32_MAX, errc::bounds, "invalid translation segment capacity");
    slots_ = static_cast<std::uint32_t>(slots);
    used_.resize(zones_.size());
    live_.resize(zones_.size());
    if (packed_)
    {
        const auto stripe = pool_ ? pool_->anchor_stripe_bytes() : array_->stripe_bytes();
        const auto quantum = std::lcm<std::uint64_t>(stripe, block_size) / block_size;
        auto aligned = [&](std::size_t bytes)
        {
            const auto limit = std::min<std::uint64_t>(slots_, bytes / block_size);
            return std::max<std::uint64_t>(io_blocks, quantum <= limit ? limit / quantum * quantum : limit);
        };
        io_limit_ = aligned(1024 * 1024);
        join_limit_ = aligned(stripe_array::indexed_write_limit(stripe));
    }
    for (const auto& z : zones_)
    {
        require(
            z.capacity == zones_[0].capacity && z.length == zones_[0].length,
            errc::invalid,
            "nonuniform translation zones"
        );
    }
}

byte_buffer block_volume::header(std::uint64_t blocks) const
{
    encoder e;
    e.string("tauSHORA-block-volume");
    e.u32(packed_ ? 4 : checkpointed_ ? 3 : paged_ ? 2 : 1);
    e.string(id_);
    e.u32(block_size);
    e.u64(blocks);
    e.u32(sector_);
    e.u32(record_sectors_);
    e.u32(static_cast<std::uint32_t>(zones_.size()));
    e.u64(zones_[0].length);
    e.u64(zones_[0].capacity);
    auto bytes = frame(e.bytes);
    require(bytes.size() <= sector_, errc::bounds, "translation header exceeds sector");
    bytes.resize(sector_);
    return bytes;
}

block_volume::block_volume(
    std::shared_ptr<stripe_array> array,
    std::string id,
    std::uint64_t blocks,
    bool paged,
    bool checkpointed,
    bool packed
)
    : array_(std::move(array))
    , id_(std::move(id))
    , packed_(packed)
    , paged_(paged)
    , checkpointed_(checkpointed)
{
    initialize(blocks);
}

block_volume::block_volume(std::shared_ptr<stripe_array> array, std::string id)
    : array_(std::move(array))
    , id_(std::move(id))
{
    initialize(std::nullopt);
}

block_volume::block_volume(
    std::shared_ptr<storage_pool> pool,
    std::string id,
    std::uint64_t blocks,
    bool paged,
    bool checkpointed,
    bool packed
)
    : pool_(std::move(pool))
    , id_(std::move(id))
    , packed_(packed)
    , paged_(paged)
    , checkpointed_(checkpointed)
{
    initialize(blocks);
}

block_volume::block_volume(std::shared_ptr<storage_pool> pool, std::string id)
    : pool_(std::move(pool))
    , id_(std::move(id))
{
    initialize(std::nullopt);
}

std::vector<stripe_zone_report> block_volume::native_report() const
{
    return pool_ ? pool_->report_volume(id_) : array_->report_volume(id_);
}

byte_buffer block_volume::native_read(std::uint64_t lba, std::uint32_t blocks) const
{
    return pool_ ? pool_->read(id_, lba, blocks) : array_->read_volume(id_, lba, blocks);
}

std::uint64_t block_volume::native_append(std::uint32_t zone, std::span<const std::uint8_t> bytes)
{
    return pool_ ? pool_->append(id_, zone, bytes, lease_) : array_->append_volume(id_, zone, bytes, lease_);
}

void block_volume::native_manage(std::uint32_t zone, zone_op op)
{
    if (pool_)
    {
        pool_->manage(id_, zone, op, lease_);
    }
    else
    {
        array_->manage_volume(id_, zone, op, lease_);
    }
    zones_ = native_report();
}

bool block_volume::native_writable() const
{
    return pool_ ? pool_->volume_writable(id_) : array_->writable();
}

void block_volume::initialize(std::optional<std::uint64_t> count)
{
    auto transaction = pool_ ? pool_->lock_block_transaction() : std::unique_lock<std::mutex>{};
    require(bool(array_) != bool(pool_), errc::invalid, "block volume needs one owned native array or pool");
    require(!checkpointed_ || paged_, errc::invalid, "checkpointed recovery requires a paged map");
    lease_ = pool_ ? pool_->acquire_volume(id_, true) : array_->acquire_volume(id_);
    require(!packed_ || checkpointed_, errc::invalid, "packed payloads require checkpointed headers");
    if (!count)
    {
        recover();
        return;
    }
    geometry();
    require(native_writable(), errc::read_only, "translation creation needs writable native members");
    auto blocks = *count;
    require(
        blocks && (paged_ || blocks <= max_blocks) && blocks <= checked_mul(zones_.size() - 2, slots_) / 2,
        errc::no_space,
        "translation capacity must retain GC headroom and fit the selected map"
    );
    for (const auto& z : zones_)
    {
        require(
            z.state == zone_state::empty && z.wp == z.start,
            errc::invalid,
            "translation creation needs empty native volume"
        );
    }
    blocks_ = blocks;
    if (paged_)
    {
        create_map(blocks);
    }
    else
    {
        map_.resize(static_cast<std::size_t>(blocks));
    }
    // Reserve the full, fixed-size summary in the protected native checkpoint
    // before any block-volume data exists. Later appends cannot enlarge it.
    if (checkpointed_)
    {
        map_apply({}, 0);
    }
    native_append(0, header(blocks));
    native_manage(0, zone_op::finish);
}

void block_volume::recover()
{
    const auto header = decode_header(native_read(0, 1), id_);
    packed_ = header.version == 4;
    geometry();
    paged_ = header.version >= 2;
    checkpointed_ = header.version >= 3;
    auto count = header.blocks;
    require(
        (paged_ || count <= max_blocks) && count <= checked_mul(zones_.size() - 2, slots_) / 2,
        errc::corrupt,
        "translation capacity exceeds reserved space"
    );
    require(
        header.zones == zones_.size() && header.length == zones_[0].length && header.capacity == zones_[0].capacity,
        errc::corrupt,
        "translation geometry mismatch"
    );
    blocks_ = count;
    std::uint64_t mapped_sequence = 0;
    if (paged_)
    {
        require(
            (pool_ ? pool_->index_limit(id_) : array_->index_limit("block/" + id_)) == blocks_,
            errc::corrupt,
            "block index capacity mismatch"
        );
        if (checkpointed_)
        {
            recover_checkpointed(map_context());
            return;
        }
        auto context = map_context();
        if (!context.empty())
        {
            decoder c{context};
            mapped_sequence = c.u64();
            c.end();
        }
    }
    else
    {
        map_.resize(static_cast<std::size_t>(count));
    }
    for (std::uint32_t zone = 1; zone < zones_.size(); ++zone)
    {
        const auto& z = zones_[zone];
        auto written = z.wp - z.start;
        require(
            z.state == zone_state::full || written % record_sectors_ == 0,
            errc::corrupt,
            "incomplete translation record"
        );
        used_[zone] = z.state == zone_state::full ? slots_ : static_cast<std::uint32_t>(written / record_sectors_);
        require(used_[zone] <= slots_, errc::corrupt, "translation segment overflow");
        for (std::uint32_t slot = 0; slot < used_[zone];)
        {
            auto batch = std::min(io_blocks, used_[zone] - slot);
            auto bytes = native_read(z.start + std::uint64_t(slot) * record_sectors_, batch * record_sectors_);
            for (std::uint32_t i = 0; i < batch; ++i)
            {
                auto r = decode_record(
                    std::span(bytes)
                        .subspan(static_cast<std::size_t>(i) * record_sectors_ * sector_, record_sectors_ * sector_)
                );
                ++recovered_records_;
                sequence_ = std::max(sequence_, r.sequence);
                auto entry = map_entry(r.lba);
                block_map_entry next{r.sequence, zone, slot + i, r.discarded, crc32c(r.data)};
                if (paged_ && entry.sequence == r.sequence)
                {
                    require(
                        entry.zone == zone && entry.slot == slot + i && entry.discarded == r.discarded
                            && entry.checksum == next.checksum,
                        errc::corrupt,
                        "block index disagrees with native record"
                    );
                }
                else
                {
                    require(entry.sequence != r.sequence, errc::corrupt, "duplicate translation version");
                    if (r.sequence > entry.sequence)
                    {
                        if (paged_)
                        {
                            require(
                                r.sequence > mapped_sequence,
                                errc::corrupt,
                                "committed block index omitted a record"
                            );
                            recovery_overlay_[r.lba] = next;
                            require(
                                recovery_overlay_.size() <= io_blocks,
                                errc::corrupt,
                                "block replay suffix exceeds one append"
                            );
                        }
                        else
                        {
                            map_[static_cast<std::size_t>(r.lba)] = next;
                        }
                    }
                }
            }
            slot += batch;
        }
    }
    require(sequence_ >= mapped_sequence, errc::corrupt, "block index sequence leads surviving log");
    for (std::uint64_t lba = 0; lba < blocks_; ++lba)
    {
        auto e = map_entry(lba);
        if (!e.sequence)
        {
            continue;
        }
        require(
            e.sequence <= sequence_ && e.zone > 0 && e.zone < used_.size() && e.slot < used_[e.zone],
            errc::corrupt,
            "block index points outside committed log"
        );
        if (paged_ && !recovery_overlay_.contains(lba))
        {
            require(e.sequence <= mapped_sequence, errc::corrupt, "block entry exceeds index watermark");
        }
        ++live_[e.zone];
    }
    if (paged_ && !recovery_overlay_.empty() && native_writable() && map_writable())
    {
        std::vector<paged_index::index_change> changes;
        for (const auto& [lba, e] : recovery_overlay_)
        {
            changes.push_back({lba, map_value(e)});
        }
        map_apply(changes, sequence_);
        recovery_overlay_.clear();
    }
}

byte_buffer block_volume::encode_record(const version_record& r) const
{
    encoder e;
    e.string("tauSHORA-block-record");
    e.u32(1);
    e.u64(r.sequence);
    e.u64(r.lba);
    e.u8(r.discarded);
    e.u32(crc32c(r.data));
    auto bytes = frame(e.bytes);
    require(bytes.size() <= sector_ && r.data.size() == block_size, errc::invalid, "invalid translation record");
    bytes.resize(sector_);
    bytes.insert(bytes.end(), r.data.begin(), r.data.end());
    return bytes;
}

block_volume::version_record block_volume::decode_mapped(
    std::span<const std::uint8_t> bytes,
    std::uint64_t lba,
    const block_map_entry& entry
) const
{
    if (!packed_)
    {
        return decode_record(bytes, entry.checksum);
    }
    // The certified COW leaf holds the record headers; consecutive physical
    // sectors carry only payload. A stale or misdirected read must match its leaf.
    require(
        bytes.size() == block_size && crc32c(bytes) == entry.checksum,
        errc::corrupt,
        "packed payload checksum mismatch"
    );
    require(
        !entry.discarded || std::all_of(bytes.begin(), bytes.end(), [](auto v) { return v == 0; }),
        errc::corrupt,
        "nonzero packed tombstone"
    );
    return {entry.sequence, lba, entry.discarded, byte_buffer(bytes.begin(), bytes.end())};
}

block_volume::version_record block_volume::read_record(std::uint64_t lba, const block_map_entry& entry) const
{
    auto bytes = native_read(zones_[entry.zone].start + std::uint64_t(entry.slot) * record_sectors_, record_sectors_);
    return decode_mapped(bytes, lba, entry);
}

block_volume::version_record block_volume::decode_record(
    std::span<const std::uint8_t> bytes,
    std::optional<std::uint32_t> expected
) const
{
    require(bytes.size() == record_sectors_ * sector_, errc::corrupt, "translation record size mismatch");
    auto payload = unframe(bytes.first(sector_));
    decoder d{payload};
    require(d.string() == "tauSHORA-block-record" && d.u32() == 1, errc::corrupt, "unknown translation record");
    version_record r;
    r.sequence = d.u64();
    r.lba = d.u64();
    auto discarded = d.u8();
    auto sum = d.u32();
    d.end();
    require(
        r.sequence && r.lba < blocks_ && discarded <= 1,
        errc::corrupt,
        "invalid translation record address/version"
    );
    r.discarded = discarded;
    r.data.assign(bytes.begin() + sector_, bytes.end());
    require(
        (!expected || *expected == sum) && crc32c(r.data) == sum,
        errc::corrupt,
        "translation data checksum mismatch"
    );
    require(
        !r.discarded || std::all_of(r.data.begin(), r.data.end(), [](auto v) { return v == 0; }),
        errc::corrupt,
        "nonzero translation tombstone"
    );
    return r;
}

void block_volume::bounds(std::uint64_t lba, std::uint32_t count) const
{
    require(
        count && count <= io_limit_ && lba < blocks_ && count <= blocks_ - lba,
        errc::bounds,
        "block request exceeds range or I/O limit"
    );
}

void block_volume::can_modify() const
{
    require(
        !poisoned_ && native_writable() && map_writable() && recovery_overlay_.empty(),
        errc::read_only,
        "translation requires healthy writable native array"
    );
}

bool block_volume::writable() const
{
    std::lock_guard lock(mutex_);
    return !poisoned_ && native_writable() && map_writable() && recovery_overlay_.empty();
}

std::optional<stripe_rebuild> block_volume::rebuild_status() const
{
    std::lock_guard lock(mutex_);
    require(bool(array_), errc::unsupported, "manage pool member jobs through their groups");
    return array_->rebuild_status();
}

std::optional<stripe_maintenance> block_volume::maintenance_status() const
{
    std::lock_guard lock(mutex_);
    require(bool(array_), errc::unsupported, "manage pool member jobs through their groups");
    return array_->maintenance_status();
}

bool block_volume::step_maintenance(std::size_t max_bytes)
{
    std::lock_guard lock(mutex_);
    require(bool(array_), errc::unsupported, "manage pool member jobs through their groups");
    require(!poisoned_, errc::read_only, "block volume needs reassembly");
    try
    {
        return array_->step_maintenance(max_bytes);
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

void block_volume::pause_maintenance(bool paused)
{
    std::lock_guard lock(mutex_);
    require(bool(array_), errc::unsupported, "manage pool member jobs through their groups");
    can_modify();
    try
    {
        array_->pause_maintenance(paused);
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

bool block_volume::step_rebuild(std::size_t max_bytes)
{
    std::lock_guard lock(mutex_);
    require(bool(array_), errc::unsupported, "manage pool member jobs through their groups");
    require(!poisoned_, errc::read_only, "block volume needs reassembly");
    try
    {
        return array_->step_rebuild(max_bytes);
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

void block_volume::pause_rebuild(bool paused)
{
    std::lock_guard lock(mutex_);
    require(bool(array_), errc::unsupported, "manage pool member jobs through their groups");
    can_modify();
    try
    {
        array_->pause_rebuild(paused);
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

std::function<byte_buffer()> block_volume::prepare_read(std::uint64_t lba) const
{
    std::lock_guard lock(mutex_);
    bounds(lba, 1);
    const auto entry = map_entry(lba);
    if (!cache_ && entry.sequence && !entry.discarded)
    {
        require(
            entry.sequence <= sequence_ && entry.zone > 0 && entry.zone < used_.size()
                && entry.slot < used_[entry.zone],
            errc::corrupt,
            "block entry exceeds committed log"
        );
        const auto pos = zones_[entry.zone].start + std::uint64_t(entry.slot) * record_sectors_;
        auto fetch =
            pool_ ? pool_->record_read(id_, pos, record_sectors_) : array_->record_read(id_, pos, record_sectors_);
        if (fetch)
        {
            return [this, lba, entry, fetch = std::move(fetch)]
            {
                try
                {
                    auto record = decode_mapped(fetch(), lba, entry);
                    if (record.sequence == entry.sequence && record.lba == lba && !record.discarded)
                    {
                        return std::move(record.data);
                    }
                }
                catch (const error& e)
                {
                    if (e.code != errc::io && e.code != errc::unavailable && e.code != errc::corrupt)
                    {
                        throw;
                    }
                }
                return read(lba, 1);
            };
        }
    }
    return [this, lba] { return read(lba, 1); };
}

byte_buffer block_volume::read(std::uint64_t lba, std::uint32_t count) const
{
    std::lock_guard lock(mutex_);
    bounds(lba, count);
    byte_buffer out(static_cast<std::size_t>(count) * block_size);
    std::vector<block_map_entry> entries(count);
    for (std::uint32_t i = 0; i < count; ++i)
    {
        entries[i] = map_entry(lba + i);
        const auto& e = entries[i];
        require(
            !e.sequence || (e.sequence <= sequence_ && e.zone > 0 && e.zone < used_.size() && e.slot < used_[e.zone]),
            errc::corrupt,
            "block entry exceeds committed log"
        );
    }
    const auto record_bytes = record_sectors_ * sector_;
    for (std::uint32_t i = 0; i < count;)
    {
        const auto& e = entries[i];
        if (!e.sequence || e.discarded)
        {
            ++i;
            continue;
        }
        if (auto hit = cached(lba + i, e))
        {
            std::copy(hit->begin(), hit->end(), out.begin() + std::size_t(i) * block_size);
            ++i;
            continue;
        }
        auto end = i + 1;
        while (!cache_ && end < count && entries[end].sequence && !entries[end].discarded && entries[end].zone == e.zone
               && entries[end].slot == e.slot + (end - i))
        {
            ++end;
        }
        const auto address = zones_[e.zone].start + std::uint64_t(e.slot) * record_sectors_;
        const auto sectors = (end - i) * record_sectors_;
        // A fragmented range may contain just one record per physical shard.
        // Its certified map already contains independent payload checksums.
        if (packed_ && !cache_)
        {
            auto fetch = pool_ ? pool_->record_read(id_, address, sectors) : array_->record_read(id_, address, sectors);
            if (fetch)
            {
                try
                {
                    auto bytes = fetch();
                    bool valid = bytes.size() == std::size_t(end - i) * block_size;
                    for (auto j = i; valid && j < end; ++j)
                    {
                        valid = crc32c(std::span(bytes).subspan(std::size_t(j - i) * block_size, block_size))
                                == entries[j].checksum;
                    }
                    if (valid)
                    {
                        std::copy(bytes.begin(), bytes.end(), out.begin() + std::size_t(i) * block_size);
                        i = end;
                        continue;
                    }
                }
                catch (const error& error)
                {
                    if (error.code != errc::unavailable && error.code != errc::io && error.code != errc::corrupt)
                    {
                        throw;
                    }
                }
            }
        }
        auto bytes = native_read(address, sectors);
        auto remaining = std::span(bytes);
        for (; i < end; ++i)
        {
            const auto& entry = entries[i];
            auto r = decode_mapped(remaining.first(record_bytes), lba + i, entry);
            require(
                r.lba == lba + i && r.sequence == entry.sequence && !r.discarded,
                errc::corrupt,
                "translation map no longer matches record"
            );
            cache_copy(lba + i, entry, r.data);
            std::copy(r.data.begin(), r.data.end(), out.begin() + std::size_t(i) * block_size);
            remaining = remaining.subspan(record_bytes);
        }
    }
    return out;
}

void block_volume::set_cache(std::shared_ptr<record_cache> cache)
{
    std::lock_guard lock(mutex_);
    if (!cache)
    {
        cache_.reset();
        cache_owner_.clear();
        cache_attachment_.clear();
        return;
    }
    auto owner = pool_ ? pool_->id() + "/" + pool_->volumes().at(id_).uuid : array_->identity() + "/" + id_;
    auto attachment = random_uuid();
    cache_owner_ = std::move(owner);
    cache_attachment_ = std::move(attachment);
    cache_ = std::move(cache);
}

std::optional<byte_buffer> block_volume::cached(std::uint64_t lba, const block_map_entry& entry) const
{
    if (!cache_)
    {
        return {};
    }
    try
    {
        return cache_->get({cache_owner_, cache_attachment_, lba, entry.sequence, entry.checksum});
    }
    catch (const std::bad_alloc&)
    {
        return {};
    }
}

void block_volume::cache_copy(std::uint64_t lba, const block_map_entry& entry, std::span<const std::uint8_t> data) const
{
    if (!cache_)
    {
        return;
    }
    try
    {
        cache_->put({cache_owner_, cache_attachment_, lba, entry.sequence, entry.checksum}, data);
    }
    catch (const std::bad_alloc&)
    {
    } // Optional allocation cannot fail an HDD-durable write.
}

bool block_volume::settle_one()
{
    // The exclusive translated view owns all resets and finishes. The initial
    // report comes from recovery; refresh it after a successful management op.
    for (std::uint32_t zone = 0; zone < zones_.size(); ++zone)
    {
        if ((zone == 0 || used_[zone] == slots_) && zones_[zone].state != zone_state::full)
        {
            native_manage(zone, zone_op::finish);
            return true;
        }
    }
    return false;
}

bool block_volume::finish_zone(std::uint32_t zone)
{
    if (used_[zone] != slots_ || std::uint64_t(slots_) * record_sectors_ == zones_[zone].capacity)
    {
        return false;
    }
    native_manage(zone, zone_op::finish);
    return true;
}

std::uint64_t block_volume::foreground_space() const
{
    std::uint64_t free = 0, empty = 0;
    for (std::uint32_t zone = 1; zone < used_.size(); ++zone)
    {
        if (gc_ && zone == gc_->victim)
        {
            continue;
        }
        if (used_[zone])
        {
            free += slots_ - used_[zone];
        }
        else
        {
            ++empty;
        }
    }
    // A restart/cancel can lose the volatile cursor after GC consumed the last
    // empty zone. Reconstruct a victim before exposing any remaining copy space.
    if (!gc_ && !empty)
    {
        return 0;
    }
    if (empty)
    {
        free += (empty - 1) * slots_; // Keep an empty allocation reserve.
    }
    auto copies = gc_ ? live_[gc_->victim] : 0;
    return free > copies ? free - copies : 0; // Foreground cannot steal GC space.
}

std::uint32_t block_volume::destination(std::uint32_t exclude, bool reserve) const
{
    std::uint32_t empty = 0, candidate = no_zone;
    for (std::uint32_t zone = 1; zone < used_.size(); ++zone)
    {
        if (zone == exclude || used_[zone] == slots_)
        {
            continue;
        }
        if (used_[zone])
        {
            return zone;
        }
        ++empty;
        candidate = zone;
    }
    return empty > (reserve ? 1U : 0U) ? candidate : no_zone;
}

void block_volume::append_records(
    std::uint32_t zone,
    std::uint64_t lba,
    std::span<const std::uint8_t> data,
    std::uint32_t count,
    bool discarded,
    std::span<const std::uint64_t> addresses
)
{
    auto key = [&](unsigned i) { return addresses.empty() ? lba + i : addresses[i]; };
    require(count && count <= slots_ - used_[zone], errc::no_space, "translation segment has insufficient space");
    checked_add(sequence_, count);
    byte_buffer storage;
    auto payload = data;
    if (discarded)
    {
        storage.resize(std::size_t(count) * block_size);
        payload = storage;
    }
    else
    {
        payload = payload.first(std::size_t(count) * block_size);
    }
    byte_buffer legacy;
    auto bytes = payload;
    if (!packed_)
    {
        legacy.reserve(std::size_t(count) * record_sectors_ * sector_);
        for (std::uint32_t i = 0; i < count; ++i)
        {
            const auto value = payload.subspan(std::size_t(i) * block_size, block_size);
            auto record =
                encode_record({sequence_ + i + 1, key(i), discarded, byte_buffer(value.begin(), value.end())});
            legacy.insert(legacy.end(), record.begin(), record.end());
        }
        bytes = legacy;
    }
    const auto address = zones_[zone].start + std::uint64_t(used_[zone]) * record_sectors_;
    std::vector<block_map_entry> previous, updated;
    std::vector<paged_index::index_change> changes;
    for (std::uint32_t i = 0; i < count; ++i)
    {
        auto value = payload.subspan(std::size_t(i) * block_size, block_size);
        previous.push_back(map_entry(key(i)));
        updated.push_back({sequence_ + i + 1, zone, used_[zone] + i, discarded, crc32c(value)});
        if (paged_)
        {
            changes.push_back({key(i), map_value(updated.back())});
        }
    }
    auto next_live = live_, next_used = used_;
    next_used[zone] += count;
    for (std::uint32_t i = 0; i < count; ++i)
    {
        const auto& old = previous[i];
        if (old.sequence)
        {
            require(next_live.at(old.zone) != 0, errc::corrupt, "invalid live-record count");
            --next_live[old.zone];
        }
        ++next_live[zone];
    }
    // Mapping and segment counts share one protected root publication. A GC
    // source cannot be reclaimed before both become durable.
    if (paged_)
    {
        auto context = map_checkpoint(sequence_ + count, next_used, next_live);
        if (pool_)
        {
            pool_->write_indexed(id_, address, bytes, changes, std::move(context), lease_);
        }
        else
        {
            stripe_array::index_update update{"block/" + id_, changes, std::move(context)};
            array_->write_volume(id_, address, bytes, lease_, &update);
        }
    }
    else
    {
        require(native_append(zone, bytes) == address, errc::corrupt, "unexpected translation append pointer");
        for (std::uint32_t i = 0; i < count; ++i)
        {
            map_[static_cast<std::size_t>(key(i))] = updated[i];
        }
    }
    live_ = std::move(next_live);
    used_ = std::move(next_used);
    sequence_ += count;
    if (std::uint64_t(used_[zone]) * record_sectors_ == zones_[zone].capacity)
    {
        zones_[zone].state = zone_state::full;
    }
    // Publish every HDD-derived map entry before touching the optional cache.
    if (cache_ && !discarded)
    {
        for (std::uint32_t i = 0; i < count; ++i)
        {
            cache_copy(key(i), updated[i], data.subspan(static_cast<std::size_t>(i) * block_size, block_size));
        }
    }
}

bool block_volume::start_gc_locked()
{
    if (gc_)
    {
        return true;
    }
    std::uint64_t free = 0;
    for (std::uint32_t zone = 1; zone < used_.size(); ++zone)
    {
        free += slots_ - used_[zone];
    }
    std::uint32_t victim = no_zone;
    for (std::uint32_t zone = 1; zone < used_.size(); ++zone)
    {
        if (used_[zone] > live_[zone] && free - (slots_ - used_[zone]) >= live_[zone]
            && (victim == no_zone || live_[zone] < live_[victim]))
        {
            victim = zone;
        }
    }
    if (victim == no_zone)
    {
        return false;
    }
    gc_ = gc_progress{victim};
    return true;
}

block_gc_step block_volume::step_gc_locked(std::uint32_t max_scan, std::uint32_t max_copy)
{
    block_gc_step result;
    if (!gc_)
    {
        return result;
    }
    result.active = true;
    if (settle_one())
    {
        result.finished = 1;
        return result;
    }
    auto victim = gc_->victim;
    // Reclamation is a separate quantum. Foreground allocation never writes
    // into this victim, so a scanned prefix cannot acquire new live records.
    if (!live_[victim])
    {
        native_manage(victim, zone_op::reset);
        used_[victim] = 0;
        gc_.reset();
        ++reclaimed_;
        result.active = false;
        result.reclaimed = true;
        return result;
    }
    while (gc_->cursor < blocks_ && result.scanned < max_scan && result.copied < max_copy)
    {
        auto lba = gc_->cursor;
        auto entry = map_entry(lba);
        ++result.scanned;
        if (entry.sequence && entry.zone == victim)
        {
            auto record = read_record(lba, entry);
            require(
                record.lba == lba && record.sequence == entry.sequence && record.discarded == entry.discarded
                    && crc32c(record.data) == entry.checksum,
                errc::corrupt,
                "GC source changed"
            );
            auto zone = destination(victim, false);
            require(zone != no_zone, errc::no_space, "no GC copy reserve");
            append_records(zone, lba, record.data, 1, entry.discarded);
            result.finished += finish_zone(zone);
            ++result.copied;
        }
        ++gc_->cursor;
    }
    require(gc_->cursor < blocks_ || !live_[victim], errc::corrupt, "GC scan disagrees with live-record count");
    return result;
}

bool block_volume::start_gc()
{
    std::lock_guard lock(mutex_);
    can_modify();
    return start_gc_locked();
}

std::optional<block_gc_status> block_volume::gc_status() const
{
    std::lock_guard lock(mutex_);
    if (!gc_)
    {
        return {};
    }
    return block_gc_status{gc_->victim, gc_->cursor, live_[gc_->victim]};
}

void block_volume::cancel_gc()
{
    std::lock_guard lock(mutex_);
    can_modify();
    gc_.reset();
}

block_gc_step block_volume::step_gc(std::uint32_t max_scan, std::uint32_t max_copy)
{
    auto transaction = pool_ ? pool_->lock_block_transaction() : std::unique_lock<std::mutex>{};
    std::lock_guard lock(mutex_);
    can_modify();
    require(max_scan && max_scan <= 4096 && max_copy && max_copy <= io_blocks, errc::bounds, "invalid GC step budget");
    try
    {
        return step_gc_locked(max_scan, max_copy);
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

bool block_volume::gc()
{
    std::uint64_t before;
    {
        auto transaction = pool_ ? pool_->lock_block_transaction() : std::unique_lock<std::mutex>{};
        std::lock_guard lock(mutex_);
        can_modify();
        before = reclaimed_;
        if (!start_gc_locked())
        {
            return false;
        }
    }
    // Compatibility wrapper: yield the volume lock after every bounded quantum.
    for (;;)
    {
        auto transaction = pool_ ? pool_->lock_block_transaction() : std::unique_lock<std::mutex>{};
        std::lock_guard lock(mutex_);
        can_modify();
        if (reclaimed_ != before)
        {
            return true;
        }
        if (!gc_)
        {
            return false;
        }
        try
        {
            step_gc_locked(256, 1);
        }
        catch (...)
        {
            poisoned_ = true;
            throw;
        }
    }
}

bool block_volume::try_mutate(
    std::uint64_t lba,
    std::span<const std::uint8_t> data,
    std::uint32_t count,
    bool discarded
)
{
    bounds(lba, count);
    can_modify();
    auto records = count;
    if (discarded)
    {
        records = 0;
        for (std::uint32_t i = 0; i < count; ++i)
        {
            const auto e = map_entry(lba + i);
            records += e.sequence && !e.discarded;
        }
    }
    if (!records)
    {
        return true;
    }
    try
    {
        if (settle_one())
        {
            return false;
        }
        if (foreground_space() < records)
        {
            require(start_gc_locked(), errc::no_space, "translation GC cannot free space");
            return false;
        }
        while (count)
        {
            if (discarded && (!map_entry(lba).sequence || map_entry(lba).discarded))
            {
                ++lba;
                --count;
                continue;
            }
            auto zone = destination(gc_ ? gc_->victim : no_zone, true);
            require(zone != no_zone, errc::corrupt, "translation reservation disagrees with allocation");
            auto chunk = std::min(count, slots_ - used_[zone]);
            if (packed_ && pool_ && pool_->groups().size() > 1)
            {
                chunk = std::min(chunk, io_blocks);
            }
            if (discarded)
            {
                for (std::uint32_t i = 1; i < chunk; ++i)
                {
                    const auto entry = map_entry(lba + i);
                    if (!entry.sequence || entry.discarded)
                    {
                        chunk = i;
                        break;
                    }
                }
            }
            append_records(zone, lba, data, chunk, discarded);
            finish_zone(zone);
            count -= chunk;
            lba += chunk;
            if (!discarded)
            {
                data = data.subspan(static_cast<std::size_t>(chunk) * block_size);
            }
        }
        return true;
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

bool block_volume::try_join_write(
    std::uint64_t lba,
    std::span<const std::uint8_t> bytes,
    std::span<const std::uint64_t> addresses
)
{
    auto transaction = pool_ ? pool_->lock_block_transaction() : std::unique_lock<std::mutex>{};
    std::lock_guard lock(mutex_);
    if (bytes.empty() || bytes.size() % block_size || bytes.size() > join_limit_blocks() * block_size)
    {
        return false;
    }
    const auto count = static_cast<std::uint32_t>(bytes.size() / block_size);
    if (!checkpointed_ || (pool_ && pool_->groups().size() != 1))
    {
        return false;
    }
    if (addresses.empty())
    {
        if (lba >= blocks_ || count > blocks_ - lba)
        {
            return false;
        }
    }
    else
    {
        if (addresses.size() != count || addresses.front() != lba)
        {
            return false;
        }
        std::set<std::uint64_t> seen;
        for (std::size_t i = 0; i < addresses.size(); ++i)
        {
            const auto address = addresses[i];
            if (address >= blocks_ || !seen.insert(address).second)
            {
                return false;
            }
            // Existing map arenas reserve COW paths for 32 independent keys.
            if (count > io_blocks && address != lba + i)
            {
                return false;
            }
        }
    }
    can_modify();
    const auto zone = destination(gc_ ? gc_->victim : no_zone, true);
    if (zone == no_zone || count > slots_ - used_[zone] || foreground_space() < count)
    {
        return false;
    }
    // A free/admitted segment keeps the entire batch inside one map publication.
    for (std::size_t i = 1; i < zones_.size(); ++i)
    {
        if (used_[i] == slots_ && zones_[i].state != zone_state::full)
        {
            return false;
        }
    }
    try
    {
        append_records(zone, lba, bytes, count, false, addresses);
        finish_zone(zone);
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
    return true;
}

bool block_volume::try_write(std::uint64_t lba, std::span<const std::uint8_t> bytes)
{
    auto transaction = pool_ ? pool_->lock_block_transaction() : std::unique_lock<std::mutex>{};
    std::lock_guard lock(mutex_);
    require(
        !bytes.empty() && bytes.size() % block_size == 0 && bytes.size() <= io_limit_ * block_size,
        errc::invalid,
        "unaligned or oversized block write"
    );
    return try_mutate(lba, bytes, static_cast<std::uint32_t>(bytes.size() / block_size), false);
}

bool block_volume::try_discard(std::uint64_t lba, std::uint32_t count)
{
    auto transaction = pool_ ? pool_->lock_block_transaction() : std::unique_lock<std::mutex>{};
    std::lock_guard lock(mutex_);
    return try_mutate(lba, {}, count, true);
}

void block_volume::write(std::uint64_t lba, std::span<const std::uint8_t> bytes)
{
    while (!try_write(lba, bytes))
    {
        step_gc();
    }
}

void block_volume::discard(std::uint64_t lba, std::uint32_t count)
{
    while (!try_discard(lba, count))
    {
        step_gc();
    }
}

void block_volume::flush() const
{
    std::lock_guard lock(mutex_);
    require(!poisoned_, errc::io, "translation needs recovery");
    if (pool_)
    {
        pool_->flush();
    }
    else
    {
        array_->flush();
    }
}

void block_volume::scrub() const
{
    std::lock_guard lock(mutex_);
    if (pool_)
    {
        pool_->scrub();
    }
    else
    {
        array_->scrub();
    }
    std::vector<std::uint32_t> observed(zones_.size());
    for (std::uint64_t lba = 0; lba < blocks_; ++lba)
    {
        const auto e = map_entry(lba);
        if (!e.sequence)
        {
            continue;
        }
        require(
            e.sequence <= sequence_ && e.zone > 0 && e.zone < used_.size() && e.slot < used_[e.zone],
            errc::corrupt,
            "scrub entry exceeds committed log"
        );
        auto r = read_record(lba, e);
        require(
            r.lba == lba && r.sequence == e.sequence && r.discarded == e.discarded && crc32c(r.data) == e.checksum,
            errc::corrupt,
            "scrub map mismatch"
        );
        ++observed[e.zone];
    }
    require(observed == live_, errc::corrupt, "scrub disagrees with segment live counts");
}
} // namespace tau::shora
