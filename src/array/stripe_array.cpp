#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/array/translated_volume.hpp>
#include <tau/shora/device/member_phase.hpp>

#include <algorithm>
#include <bit>
#include <set>

namespace tau::shora
{
namespace
{
constexpr std::size_t max_io = 1024 * 1024;
constexpr std::size_t member_transfer = 2 * 1024 * 1024;

bool same_geometry(const physical_geometry& a, const physical_geometry& b)
{
    return a.block_size == b.block_size && a.zone_blocks == b.zone_blocks && a.capacity_blocks == b.capacity_blocks
           && a.max_open == b.max_open && a.max_active == b.max_active;
}
} // namespace

// Cache only verified, sealed shards used for partial reads. Each set owns its
// lock so two workers fetching the same shard share one physical read.
struct stripe_array::fragment_cache
{
    struct stripe_slot
    {
        std::mutex mutex;
        std::shared_ptr<zoned_device> device;
        std::uint64_t address = 0, generation = 0;
        std::uint32_t zone = 0, checksum = 0;
        byte_buffer shard;
    };

    explicit fragment_cache(std::size_t unit)
        : slots(std::min<std::size_t>(4096, (32U << 20) / unit))
    {
    }

    std::vector<stripe_slot> slots;

    byte_buffer read(
        const std::shared_ptr<zoned_device>& device,
        std::uint32_t member,
        std::uint32_t zone,
        std::uint64_t generation,
        std::uint64_t address,
        std::size_t unit,
        std::uint32_t checksum,
        std::size_t offset,
        std::size_t length
    )
    {
        auto& slot = slots[(address / unit + 997ULL * member) % slots.size()];
        std::lock_guard lock(slot.mutex);
        if (slot.device != device || slot.address != address || slot.zone != zone || slot.generation != generation
            || slot.checksum != checksum)
        {
            auto shard = device->read(address, unit);
            require(shard.size() == unit && crc32c(shard) == checksum, errc::corrupt, "invalid native data shard");
            slot.shard = std::move(shard);
            slot.device = device;
            slot.address = address;
            slot.zone = zone;
            slot.generation = generation;
            slot.checksum = checksum;
        }
        return byte_buffer(slot.shard.begin() + offset, slot.shard.begin() + offset + length);
    }
};

void stripe_array::enable_fragment_cache()
{
    std::lock_guard lock(mutex_);
    if (!fragment_cache_ && unit_ > geometry_.block_size)
    {
        fragment_cache_ = std::make_shared<fragment_cache>(unit_);
    }
}

std::uint32_t stripe_array::read_member(const zone_mapping& zone, std::size_t stripe, std::uint32_t logical) const
{
    auto member = physical_slot(stripe, logical);
    if (store_.config().layout == raid_layout::raid10)
    {
        auto replica = member + store_.config().data_members();
        if ((stripe % 2 || !devices_[member] || pending_target(zone.logical, member)) && devices_[replica]
            && !pending_target(zone.logical, replica))
        {
            return replica;
        }
    }
    return member;
}

std::uint64_t stripe_array::stripe_bytes() const
{
    return checked_mul(unit_, store_.config().data_members());
}

std::size_t stripe_array::indexed_write_limit(std::uint64_t stripe)
{
    return std::max<std::size_t>(
        max_io,
        std::min<std::uint64_t>(
            paged_index::max_contiguous_changes * translated_block_size,
            stripe * paged_index::max_changes
        )
    );
}

std::size_t stripe_array::stripe_io_limit() const
{
    // One physical operation per member and one checksum-tree transaction.
    if (store_.config().layout != raid_layout::stripe || !paged_checksums_)
    {
        return max_io;
    }
    return std::max<std::size_t>(
        max_io,
        std::min<std::uint64_t>(2ULL * 1024 * 1024 * devices_.size(), stripe_bytes() * paged_index::max_changes)
    );
}

std::size_t stripe_array::stripe_write_limit(stripe_verification verification) const
{
    if (store_.config().layout != raid_layout::stripe || !paged_checksums_)
    {
        return max_io;
    }
    // Each Linux member accepts at most 64 MiB in one verified zone run.
    const auto members = verification == stripe_verification::on_read ? std::min<std::size_t>(devices_.size(), 4) : 1;
    return std::max<std::size_t>(
        max_io,
        std::min<std::uint64_t>(members * 64ULL * 1024 * 1024, stripe_bytes() * paged_index::max_contiguous_changes)
    );
}

std::uint64_t stripe_array::capacity_blocks() const
{
    return checked_mul(checked_mul(geometry_.capacity_blocks, geometry_.block_size) / unit_, stripe_bytes())
           / geometry_.block_size;
}

std::uint64_t stripe_array::zone_blocks() const
{
    return std::bit_ceil(checked_mul(geometry_.zone_blocks, store_.config().data_members()));
}

std::uint64_t stripe_array::valid_bytes(const zone_mapping& z) const
{
    return checked_add(checked_mul(stripe_count(z), stripe_bytes()), z.tail.size());
}

std::uint64_t stripe_array::write_pointer(const zone_mapping& z) const
{
    return z.state == zone_state::full ? capacity_blocks() : valid_bytes(z) / geometry_.block_size;
}

bool stripe_array::can_write() const
{
    return !poisoned_ && store_.writable()
           && std::all_of(
               store_.members().begin(),
               store_.members().end(),
               [&](const auto& id) { return leases_.contains(id); }
           );
}

bool stripe_array::writable() const
{
    std::lock_guard lock(mutex_);
    return can_write() && checksum_ready();
}

stripe_group_info stripe_array::group_info() const
{
    std::lock_guard lock(mutex_);
    auto members = store_.members();
    for (const auto& id : store_.proposed_members())
    {
        if (std::find(members.begin(), members.end(), id) == members.end())
        {
            members.push_back(id);
        }
    }
    return {store_.config(), std::move(members)};
}

void stripe_array::attach(std::vector<std::shared_ptr<zoned_device>> devices)
{
    std::map<std::string, std::shared_ptr<zoned_device>> by_id;
    for (auto& d : devices)
    {
        require(d && by_id.emplace(d->identity(), d).second, errc::invalid, "duplicate or missing physical adapter");
        require(store_.knows_device(d->identity()), errc::invalid, "unclaimed physical member");
        const auto count = d->report_zones().size();
        // Creation fixes the addressable prefix. Replacement and reassembly
        // use that same persisted prefix even when a member has extra zones.
        require(
            same_geometry(geometry_, d->geometry()) && count >= physical_zones_ && count <= 65536
                && (store_.sequence() != 0 || count == physical_zones_),
            errc::invalid,
            "physical geometry does not match native metadata"
        );
    }
    all_devices_ = std::move(devices);
    devices_.clear();
    for (const auto& id : store_.members())
    {
        auto it = by_id.find(id);
        devices_.push_back(it == by_id.end() ? nullptr : it->second);
    }
    if (store_.writable() || store_.maintenance_writable())
    {
        auto needed = store_.proposed_members();
        for (const auto& id : needed)
        {
            if (leases_.contains(id))
            {
                continue;
            }
            auto it = by_id.find(id);
            auto lease = it != by_id.end() ? it->second->try_acquire_writer() : nullptr;
            if (!lease)
            {
                leases_.clear();
                break;
            }
            leases_.emplace(id, std::move(lease));
        }
        std::erase_if(
            leases_,
            [&](const auto& item) { return std::find(needed.begin(), needed.end(), item.first) == needed.end(); }
        );
    }
}

stripe_array::stripe_array(
    checkpoint_store store,
    std::vector<std::shared_ptr<zoned_device>> devices,
    std::uint32_t logical_zones,
    std::uint32_t stripe_unit,
    bool paged_checksums,
    bool rotate
)
    : store_(std::move(store))
    , unit_(stripe_unit)
    , paged_checksums_(paged_checksums)
{
    require(
        store_.sequence() == 0 && !devices.empty() && devices.front(),
        errc::invalid,
        "native creation requires an empty metadata store"
    );
    geometry_ = devices.front()->geometry();
    geometry_.validate();
    auto count = devices.front()->report_zones().size();
    require(count <= UINT32_MAX, errc::bounds, "too many physical zones");
    require(logical_zones && logical_zones <= 1024, errc::bounds, "invalid native logical zone count");
    physical_zones_ = static_cast<std::uint32_t>(count);
    require(
        !rotate || (paged_checksums_ && store_.config().layout == raid_layout::raid5),
        errc::invalid,
        "rotating placement requires paged RAID5"
    );
    rotate_ = rotate;
    compact_tails_ = paged_checksums_ && count > 1024;
    zones_.resize(logical_zones);
    for (std::uint32_t i = 0; i < zones_.size(); ++i)
    {
        zones_[i].logical = i;
    }
    if (!unit_)
    {
        unit_ = 64 * 1024;
        while (!paged_checksums_ && stripe_bytes() <= 256 * 1024
               && checked_mul(
                      checked_mul(
                          checked_mul(geometry_.capacity_blocks, geometry_.block_size) / unit_,
                          store_.config().members * 4
                      ),
                      logical_zones
                  ) + logical_zones * 200ULL
                          + 256
                      > checkpoint_store::max_payload)
        {
            unit_ *= 2;
        }
    }
    validate(zones_);
    attach(std::move(devices));
    require(can_write(), errc::read_only, "native creation needs every physical member exclusively writable");
    // A new metadata pool must not silently adopt unrelated physical data.
    for (const auto& d : devices_)
    {
        for (const auto& z : d->report_zones())
        {
            require(
                z.wp == 0 && z.state == zone_state::empty,
                errc::invalid,
                "native creation requires reset physical zones"
            );
        }
    }
    if (paged_checksums_)
    {
        create_checksum_index();
    }
    else
    {
        publish(zones_);
    }
}

stripe_array::stripe_array(checkpoint_store store, std::vector<std::shared_ptr<zoned_device>> devices)
    : store_(std::move(store))
{
    decode();
    attach(std::move(devices));
}

byte_buffer stripe_array::encode(const std::vector<zone_mapping>& zones) const
{
    encoder e;
    e.string("tauSHORA-native");
    e.u32(rotate_ ? 7 : compact_tails_ ? 6 : paged_checksums_ ? 5 : indexes_.empty() ? 3 : 4);
    e.u32(geometry_.block_size);
    e.u64(geometry_.zone_blocks);
    e.u64(geometry_.capacity_blocks);
    e.u32(geometry_.max_open);
    e.u32(geometry_.max_active);
    e.u32(physical_zones_);
    e.u32(unit_);
    e.u32(static_cast<std::uint32_t>(zones.size()));
    for (const auto& z : zones)
    {
        e.u64(z.generation);
        e.u8(static_cast<std::uint8_t>(z.state));
        e.u32(z.band);
        e.u32(static_cast<std::uint32_t>(stripe_count(z)));
        if (!paged_checksums_)
        {
            for (const auto& sums : z.checksums)
            {
                for (auto sum : sums)
                {
                    e.u32(sum);
                }
            }
        }
        e.u64(z.tail_version);
        e.u32(static_cast<std::uint32_t>(z.tail.size()));
        e.u32(crc32c(z.tail));
    }
    e.u32(static_cast<std::uint32_t>(volumes_.size()));
    for (const auto& [id, extents] : volumes_)
    {
        e.string(id);
        e.u32(static_cast<std::uint32_t>(extents.size()));
        for (auto extent : extents)
        {
            e.u32(extent);
        }
    }
    if (!indexes_.empty())
    {
        e.u32(static_cast<std::uint32_t>(indexes_.size()));
        for (const auto& [id, item] : indexes_)
        {
            e.string(id);
            e.string(item.owner);
            e.u64(item.offset);
            e.u32(item.pages);
            e.blob(item.root);
        }
    }
    if (rebuild_)
    {
        auto suffix = encode_rebuild(*rebuild_);
        e.bytes.insert(e.bytes.end(), suffix.begin(), suffix.end());
    }
    if (maintenance_)
    {
        auto suffix = encode_maintenance();
        e.bytes.insert(e.bytes.end(), suffix.begin(), suffix.end());
    }
    require(e.bytes.size() <= checkpoint_store::max_payload, errc::no_space, "native mapping/tail checkpoint is full");
    return e.bytes;
}

void stripe_array::decode()
{
    zones_.clear();
    volumes_.clear();
    indexes_.clear();
    rebuild_.reset();
    rebuild_scan_.reset();
    maintenance_.reset();
    maintenance_scan_.reset();
    decoder d{store_.payload()};
    require(d.string() == "tauSHORA-native", errc::unsupported, "not a native array checkpoint");
    auto version = d.u32();
    require(version >= 3 && version <= 7, errc::unsupported, "unsupported native checkpoint version");
    paged_checksums_ = version >= 5;
    rotate_ = version == 7;
    require(
        !rotate_ || store_.config().layout == raid_layout::raid5,
        errc::corrupt,
        "rotating placement on non-RAID5 array"
    );
    geometry_.block_size = d.u32();
    geometry_.zone_blocks = d.u64();
    geometry_.capacity_blocks = d.u64();
    geometry_.max_open = d.u32();
    geometry_.max_active = d.u32();
    physical_zones_ = d.u32();
    unit_ = d.u32();
    compact_tails_ = version == 6 || (rotate_ && physical_zones_ > 1024);
    geometry_.validate();
    require(unit_, errc::corrupt, "zero native stripe unit");
    auto count = d.u32();
    require(count && count <= 1024, errc::corrupt, "invalid native logical zone count");
    zones_.resize(count);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> tails;
    for (auto& z : zones_)
    {
        z.logical = static_cast<std::uint32_t>(&z - zones_.data());
        z.generation = d.u64();
        z.state = static_cast<zone_state>(d.u8());
        z.band = d.u32();
        auto stripes = d.u32();
        require(
            stripes <= checked_mul(geometry_.capacity_blocks, geometry_.block_size) / unit_
                && (paged_checksums_ || stripes <= checkpoint_store::max_payload / 4 / store_.config().members),
            errc::corrupt,
            "native stripe map too large"
        );
        z.sealed = stripes;
        for (std::uint32_t i = 0; !paged_checksums_ && i < stripes; ++i)
        {
            std::vector<std::uint32_t> sums;
            for (std::uint32_t m = 0; m < store_.config().members; ++m)
            {
                sums.push_back(d.u32());
            }
            z.checksums.push_back(std::move(sums));
        }
        z.tail_version = d.u64();
        auto length = d.u32(), checksum = d.u32();
        require(length <= 512 * 1024, errc::corrupt, "native tail exceeds record limit");
        tails.emplace_back(length, checksum);
    }
    auto volumes = d.u32();
    require(volumes <= count, errc::corrupt, "too many native volumes");
    for (std::uint32_t i = 0; i < volumes; ++i)
    {
        auto id = d.string();
        auto extents = d.u32();
        require(extents && extents <= count && !volumes_.contains(id), errc::corrupt, "invalid native volume extents");
        std::vector<std::uint32_t> indices;
        for (std::uint32_t j = 0; j < extents; ++j)
        {
            indices.push_back(d.u32());
        }
        volumes_.emplace(std::move(id), std::move(indices));
    }
    if (version >= 4)
    {
        auto indices = d.u32();
        require(indices && indices <= 64, errc::corrupt, "invalid native index count");
        for (std::uint32_t i = 0; i < indices; ++i)
        {
            auto id = d.string();
            index_state item;
            item.owner = d.string();
            item.offset = d.u64();
            item.pages = d.u32();
            item.root = d.blob();
            require(indexes_.emplace(id, std::move(item)).second, errc::corrupt, "duplicate native index");
        }
    }
    if (d.pos != d.bytes.size())
    {
        auto peek = d;
        if (peek.string() == "tauSHORA-native-maintenance")
        {
            decode_maintenance(d);
        }
        else
        {
            rebuild_ = decode_rebuild(d);
        }
        // Member replacement may supersede a maintenance suffix in the old
        // payload. The protected enrollment appends its rebuild annotation;
        // the next native publication emits only the surviving rebuild job.
        if (maintenance_ && d.pos != d.bytes.size())
        {
            rebuild_ = decode_rebuild(d);
            maintenance_.reset();
        }
    }
    d.end();
    require(!paged_checksums_ || indexes_.contains(checksum_index), errc::corrupt, "native checksum index is missing");
    if (!rebuild_ && store_.maintenance() && !store_.maintenance()->payload_suffix.empty())
    {
        decoder annotation{store_.maintenance()->payload_suffix};
        rebuild_ = decode_rebuild(annotation);
        annotation.end();
        maintenance_.reset();
    }
    validate(zones_);
    for (std::uint32_t i = 0; i < zones_.size(); ++i)
    {
        auto [length, checksum] = tails[i];
        if (length)
        {
            zones_[i].tail = recover_tail(i, zones_[i], length, checksum);
        }
        else
        {
            require(checksum == crc32c(byte_buffer{}), errc::corrupt, "invalid empty tail checksum");
        }
    }
    for (auto& [id, item] : indexes_)
    {
        item.tree = std::make_unique<paged_index>(store_, item.offset, item.root, index_publisher(id));
        item.tree->cache_publications_ = id == checksum_index && store_.config().layout == raid_layout::stripe;
        require(item.tree->stats().total_pages == item.pages, errc::corrupt, "native index arena size mismatch");
        if (paged_checksums_ && id == checksum_index)
        {
            require(
                item.owner.empty() && item.tree->key_limit() == checksum_limit(),
                errc::corrupt,
                "native checksum index domain mismatch"
            );
        }
    }
    validate(zones_);
}

void stripe_array::validate(const std::vector<zone_mapping>& zones) const
{
    geometry_.validate();
    require(
        !paged_checksums_ || store_.config().members <= paged_index::index_payload{}.size() / sizeof(std::uint32_t),
        errc::unsupported,
        "member checksums do not fit the native paged format"
    );
    require(
        unit_ && unit_ % geometry_.block_size == 0 && stripe_bytes() <= 512 * 1024
            && unit_ <= checked_mul(geometry_.capacity_blocks, geometry_.block_size),
        errc::invalid,
        "invalid native stripe unit"
    );
    require(
        physical_zones_ > zones.size() && physical_zones_ <= 65536 && !zones.empty() && zones.size() <= 1024,
        errc::invalid,
        "native array needs bounded zone count and a spare band"
    );
    require(
        geometry_.max_active == 0 || geometry_.max_active >= 2,
        errc::resource,
        "native array needs an active-zone reserve"
    );
    require(
        tail_region_size() <= store_.auxiliary_size(),
        errc::no_space,
        "insufficient reserved HDD partial-stripe log space"
    );
    auto maximum_stripes = checked_mul(geometry_.capacity_blocks, geometry_.block_size) / unit_;
    auto full_map =
        paged_checksums_ ? 0 : checked_mul(checked_mul(maximum_stripes, store_.config().members * 4), zones.size());
    std::uint64_t index_reserve = 0;
    for (const auto& [id, item] : indexes_)
    {
        index_reserve = checked_add(
            index_reserve,
            std::max<std::size_t>(8192, item.root.size()) + id.size() + item.owner.size() + 32
        );
    }
    require(
        checked_add(index_reserve, checked_add(full_map, checked_add(checked_mul(zones.size(), 200), 256)))
            <= checkpoint_store::max_payload,
        errc::no_space,
        "mapping checkpoint cannot cover advertised native capacity"
    );
    require(indexes_.size() <= 64, errc::no_space, "native index directory is full");
    std::vector<std::pair<std::uint64_t, std::uint64_t>> arenas;
    auto tails_end = tail_region_size();
    for (const auto& [id, item] : indexes_)
    {
        bool system_index = paged_checksums_ && id == checksum_index && item.owner.empty();
        require(
            !id.empty() && id.size() <= 256 && (system_index || volumes_.contains(item.owner))
                && item.offset >= tails_end && item.offset % paged_index::page_size == 0 && item.pages
                && item.pages <= paged_index::max_pages && !item.root.empty()
                && item.root.size() <= paged_index::max_context + 4096,
            errc::corrupt,
            "invalid native index descriptor"
        );
        auto end = checked_add(item.offset, checked_mul(item.pages, paged_index::page_size));
        require(end <= store_.auxiliary_size(), errc::no_space, "native index exceeds conventional metadata capacity");
        arenas.emplace_back(item.offset, end);
    }
    std::sort(arenas.begin(), arenas.end());
    for (std::size_t i = 1; i < arenas.size(); ++i)
    {
        require(arenas[i - 1].second <= arenas[i].first, errc::corrupt, "overlapping native index arenas");
    }
    std::set<std::uint32_t> bands;
    std::uint32_t open = 0, active = 0;
    for (const auto& z : zones)
    {
        require(
            z.logical == static_cast<std::size_t>(&z - zones.data()) && stripe_count(z) <= maximum_stripes
                && (!paged_checksums_ || z.checksums.empty()),
            errc::corrupt,
            "invalid native checksum namespace/count"
        );
        require(
            z.state <= zone_state::full && z.tail.size() < stripe_bytes() && z.tail.size() % geometry_.block_size == 0,
            errc::corrupt,
            "invalid native zone state/tail"
        );
        require(z.tail.empty() || z.tail_version, errc::corrupt, "native tail has no version");
        require(
            valid_bytes(z) <= checked_mul(capacity_blocks(), geometry_.block_size),
            errc::corrupt,
            "native zone exceeds capacity"
        );
        require(
            z.band == no_band || (z.band < physical_zones_ && bands.insert(z.band).second),
            errc::corrupt,
            "native band ownership conflict"
        );
        require(!stripe_count(z) || z.band != no_band, errc::corrupt, "sealed native stripes lack a physical band");
        require(
            z.state != zone_state::empty || valid_bytes(z) == 0,
            errc::corrupt,
            "empty native zone contains valid bytes"
        );
        require(
            valid_bytes(z) < checked_mul(capacity_blocks(), geometry_.block_size) || z.state == zone_state::full,
            errc::corrupt,
            "capacity-filled native zone is not full"
        );
        for (const auto& sums : z.checksums)
        {
            require(sums.size() == store_.config().members, errc::corrupt, "native checksum width mismatch");
        }
        open += z.state == zone_state::implicit_open || z.state == zone_state::explicit_open;
        active += z.state != zone_state::empty && z.state != zone_state::full;
    }
    require(!geometry_.max_open || open <= geometry_.max_open, errc::resource, "native open zone limit");
    require(
        !geometry_.max_active || active < geometry_.max_active,
        errc::resource,
        "native active zone reserve exhausted"
    );
    if (rebuild_)
    {
        const auto& job = *rebuild_;
        auto proposed = store_.proposed_members();
        auto expected_epoch =
            proposed == store_.members() ? store_.membership_epoch() : checked_add(store_.membership_epoch(), 1);
        require(job.epoch == expected_epoch, errc::corrupt, "native rebuild membership epoch mismatch");
        require(
            !job.targets.empty() && job.targets.size() <= store_.config().parity() && job.done.size() == zones.size(),
            errc::corrupt,
            "invalid native rebuild roster/map"
        );
        for (const auto& [slot, id] : job.targets)
        {
            require(
                slot < proposed.size() && proposed[slot] == id,
                errc::corrupt,
                "native rebuild target identity mismatch"
            );
        }
        for (auto done : job.done)
        {
            require(done <= 1, errc::corrupt, "invalid rebuild completion bitmap");
        }
        require(
            !geometry_.max_active || active + 1 < geometry_.max_active,
            errc::resource,
            "native rebuild needs a second active-zone reserve"
        );
    }
    if (maintenance_)
    {
        require(
            !rebuild_ && !store_.maintenance() && maintenance_->epoch == store_.membership_epoch()
                && maintenance_->zone < zones.size() && maintenance_->kind <= stripe_maintenance_kind::rebalance,
            errc::corrupt,
            "invalid native maintenance progress or membership"
        );
    }
    std::set<std::uint32_t> allocated;
    for (const auto& [id, extents] : volumes_)
    {
        require(!id.empty() && id.size() <= 128 && !extents.empty(), errc::corrupt, "invalid native volume");
        for (auto extent : extents)
        {
            require(
                extent < zones.size() && allocated.insert(extent).second,
                errc::corrupt,
                "native volume ownership conflict"
            );
        }
    }
}

void stripe_array::publish(std::vector<zone_mapping> zones, const checkpoint_store::dependent_writes* data)
{
    require(can_write(), errc::read_only, "native array is read-only");
    validate(zones);
    auto payload = encode(zones);
    try
    {
        store_.commit(payload, data);
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
    zones_ = std::move(zones);
}

std::uint32_t stripe_array::physical_slot(std::size_t stripe, std::uint32_t logical) const
{
    return rotate_ ? (logical + stripe % devices_.size()) % devices_.size() : logical;
}

std::vector<byte_buffer> stripe_array::physical_shards(std::size_t stripe, std::span<const std::uint8_t> bytes) const
{
    auto shards = encode_shards(store_.config(), bytes);
    if (rotate_)
    {
        std::rotate(shards.rbegin(), shards.rbegin() + stripe % shards.size(), shards.rend());
    }
    return shards;
}

byte_buffer stripe_array::read_stripe(
    const zone_mapping& zone,
    std::size_t stripe,
    bool require_all,
    std::uint32_t exclude
) const
{
    require(stripe < stripe_count(zone), errc::bounds, "native stripe index out of bounds");
    auto sums = stripe_checksums(zone, stripe);
    auto offset = checked_add(
        checked_mul(zone.band, checked_mul(geometry_.zone_blocks, geometry_.block_size)),
        checked_mul(stripe, unit_)
    );
    std::vector<std::optional<byte_buffer>> shards(store_.config().members);
    auto owned = std::find_if(zones_.begin(), zones_.end(), [&](const auto& z) { return z.band == zone.band; });
    auto index = static_cast<std::uint32_t>(owned - zones_.begin());
    for (std::uint32_t i = 0; i < devices_.size(); ++i)
    {
        if (devices_[i] && i != exclude && (require_all || !pending_target(index, i)))
        {
            try
            {
                auto bytes = devices_[i]->read(offset, unit_);
                if (crc32c(bytes) == sums[i])
                {
                    shards[i] = std::move(bytes);
                }
            }
            catch (const error& e)
            {
                if (e.code != errc::unavailable && e.code != errc::io)
                {
                    throw;
                }
            }
        }
    }
    if (require_all)
    {
        for (const auto& shard : shards)
        {
            require(shard.has_value(), errc::unavailable, "native scrub/copy found a missing or corrupt shard");
        }
    }
    if (rotate_)
    {
        std::rotate(shards.begin(), shards.begin() + stripe % shards.size(), shards.end());
    }
    return decode_shards(store_.config(), shards, static_cast<std::size_t>(stripe_bytes()));
}

void stripe_array::read_stripe_range(
    const zone_mapping& zone,
    std::size_t stripe,
    std::size_t offset,
    std::span<std::uint8_t> output
) const
{
    const auto sums = stripe_checksums(zone, stripe);
    const auto address = checked_add(
        checked_mul(zone.band, checked_mul(geometry_.zone_blocks, geometry_.block_size)),
        checked_mul(stripe, unit_)
    );
    while (!output.empty())
    {
        const auto member = read_member(zone, stripe, static_cast<std::uint32_t>(offset / unit_));
        const auto within = offset % unit_;
        const auto count = std::min<std::size_t>(output.size(), unit_ - within);
        if (devices_[member] && !pending_target(zone.logical, member))
        {
            try
            {
                if (fragment_cache_ && count < unit_)
                {
                    auto bytes = fragment_cache_->read(
                        devices_[member],
                        member,
                        zone.logical,
                        zone.generation,
                        address,
                        unit_,
                        sums[member],
                        within,
                        count
                    );
                    std::copy(bytes.begin(), bytes.end(), output.begin());
                    output = output.subspan(count);
                    offset += count;
                    continue;
                }
                auto shard = devices_[member]->read(address, unit_);
                if (crc32c(shard) == sums[member])
                {
                    std::copy_n(shard.begin() + within, count, output.begin());
                    output = output.subspan(count);
                    offset += count;
                    continue;
                }
            }
            catch (const error& e)
            {
                if (e.code != errc::unavailable && e.code != errc::io && e.code != errc::corrupt)
                {
                    throw;
                }
            }
        }
        const auto data = read_stripe(zone, stripe);
        std::copy_n(data.begin() + offset, output.size(), output.begin());
        return;
    }
}

void stripe_array::write_stripe(
    std::uint32_t band,
    std::size_t stripe,
    const std::vector<byte_buffer>& shards,
    stripe_verification verification
)
{
    auto offset = checked_add(
        checked_mul(band, checked_mul(geometry_.zone_blocks, geometry_.block_size)),
        checked_mul(stripe, unit_)
    );
    member_phase(
        devices_,
        [&](zoned_device& dev, std::size_t i)
        {
            dev.write_run(offset, shards[i], true);
            if (verification == stripe_verification::on_commit)
            {
                dev.verify_run(offset, shards[i]);
            }
        }
    );
}

bool stripe_array::reclaim(bool one_operation, std::uint32_t keep_open)
{
    bool changed = false;
    std::set<std::uint32_t> owned;
    for (const auto& z : zones_)
    {
        if (z.band != no_band)
        {
            owned.insert(z.band);
        }
    }
    if (maintenance_scan_ && maintenance_scan_->scratch != no_band)
    {
        owned.insert(maintenance_scan_->scratch);
    }
    for (std::uint32_t member = 0; member < devices_.size(); ++member)
    {
        const auto& d = devices_[member];
        const auto nonempty = d->nonempty_zones();
        for (const auto& [i, physical] : nonempty)
        {
            if (i < physical_zones_ && !owned.contains(i))
            {
                d->manage_zone(i, zone_op::reset);
                changed = true;
                if (one_operation)
                {
                    return true;
                }
            }
        }
        // A committed finish can precede a crash in the physical finish loop.
        for (std::uint32_t index = 0; index < zones_.size(); ++index)
        {
            const auto& z = zones_[index];
            if (z.band == no_band)
            {
                continue;
            }
            auto found = nonempty.find(z.band);
            auto state = found == nonempty.end() ? zone_state::empty : found->second.state;
            bool pending = rebuild_ && rebuild_->targets.contains(member) && !rebuild_->done[index];
            if (!pending && z.state == zone_state::full && state != zone_state::full)
            {
                d->manage_zone(z.band, zone_op::finish);
                changed = true;
                if (one_operation)
                {
                    return true;
                }
            }
            else if (z.band != keep_open && (state == zone_state::implicit_open || state == zone_state::explicit_open))
            {
                d->manage_zone(z.band, zone_op::close);
                changed = true;
                if (one_operation)
                {
                    return true;
                }
            }
        }
    }
    return changed;
}

void stripe_array::ensure_band(std::uint32_t index, bool force)
{
    // Interrupted reset/copy can leave unreferenced open or active zones even
    // when this particular band's pointer is aligned. Release their resources.
    const auto original = zones_[index];
    reclaim(false, force ? no_band : original.band);
    auto expected = checked_mul(stripe_count(original), unit_);
    bool aligned = original.band != no_band;
    if (aligned)
    {
        for (const auto& d : devices_)
        {
            const auto zone = d->report_zone(original.band);
            aligned &= zone.wp == expected && zone.state != zone_state::full;
        }
    }
    if (aligned && !force)
    {
        return;
    }
    // Foreground remapping has priority over speculative background copying.
    // Abandoning an uncommitted scratch band cannot change logical contents.
    maintenance_scan_.reset();
    reclaim();
    std::set<std::uint32_t> owned;
    for (const auto& z : zones_)
    {
        if (z.band != no_band)
        {
            owned.insert(z.band);
        }
    }
    std::uint32_t spare = 0;
    while (owned.contains(spare))
    {
        ++spare;
    }
    require(spare < physical_zones_, errc::no_space, "no spare physical band");
    for (std::size_t stripe = 0; stripe < stripe_count(original); ++stripe)
    {
        write_stripe(spare, stripe, physical_shards(stripe, read_stripe(original, stripe)));
    }
    auto next = zones_;
    next[index].band = spare;
    for (std::size_t stripe = 0; stripe < stripe_count(original); ++stripe)
    {
        require(
            read_stripe(next[index], stripe, true) == read_stripe(original, stripe),
            errc::corrupt,
            "native remap verification failed"
        );
    }
    for (const auto& d : devices_)
    {
        d->manage_zone(spare, zone_op::close);
    }
    publish(std::move(next));
    reclaim();
}

void stripe_array::write_locked(
    std::uint64_t lba,
    std::span<const std::uint8_t> bytes,
    const std::shared_ptr<void>& lease,
    const index_update* update,
    stripe_verification verification
)
{
    require(can_write() && checksum_ready(), errc::read_only, "native array is read-only");
    require(
        verification == stripe_verification::on_commit
            || (paged_checksums_ && !update && store_.config().layout == raid_layout::stripe),
        errc::invalid,
        "verify-on-read requires a native paged RAID0 data write"
    );
    require(
        !bytes.empty()
            && bytes.size() <= (update ? indexed_write_limit(stripe_bytes()) : stripe_write_limit(verification))
            && bytes.size() % geometry_.block_size == 0,
        errc::invalid,
        "invalid native write size"
    );
    auto index64 = lba / zone_blocks();
    require(index64 < zones_.size(), errc::bounds, "native write out of bounds");
    auto index = static_cast<std::uint32_t>(index64);
    auto relative = lba % zone_blocks();
    authorize_zone(index, lease);
    const auto& old = zones_[index];
    require(
        old.state != zone_state::full && relative == write_pointer(old),
        errc::invalid,
        "native write pointer mismatch"
    );
    require(
        relative <= capacity_blocks() && bytes.size() / geometry_.block_size <= capacity_blocks() - relative,
        errc::bounds,
        "native write exceeds zone capacity"
    );
    auto next = zones_;
    auto& changed = next[index];
    auto old_stripes = stripe_count(changed);
    byte_buffer joined;
    auto buffered = bytes;
    if (!changed.tail.empty())
    {
        joined.reserve(changed.tail.size() + bytes.size());
        joined.insert(joined.end(), changed.tail.begin(), changed.tail.end());
        joined.insert(joined.end(), bytes.begin(), bytes.end());
        buffered = joined;
    }
    const auto stripe_size = stripe_bytes();
    auto full = buffered.size() / stripe_size;
    std::vector<byte_buffer> encoded(devices_.size());
    std::vector<std::vector<std::uint32_t>> new_sums;
    if (paged_checksums_ && store_.config().layout == raid_layout::stripe)
    {
        new_sums.assign(full, std::vector<std::uint32_t>(devices_.size()));
        auto gather = [&](zoned_device&, std::size_t member)
        {
            auto& run = encoded[member];
            run.reserve(full * unit_);
            for (std::size_t i = 0; i < full; ++i)
            {
                auto shard = buffered.subspan(i * stripe_size + member * unit_, unit_);
                new_sums[i][member] = crc32c(shard);
                run.insert(run.end(), shard.begin(), shard.end());
            }
        };
        if (buffered.size() >= 8 * 1024 * 1024)
        {
            member_phase(devices_, gather);
        }
        else
        {
            for (std::size_t i = 0; i < devices_.size(); ++i)
            {
                gather(*devices_[i], i);
            }
        }
        changed.sealed += full;
    }
    else
    {
        for (auto& member : encoded)
        {
            member.reserve(full * unit_);
        }
        for (std::size_t i = 0; i < full; ++i)
        {
            auto shards = physical_shards(old_stripes + i, buffered.subspan(i * stripe_size, stripe_size));
            std::vector<std::uint32_t> sums;
            for (const auto& shard : shards)
            {
                sums.push_back(crc32c(shard));
            }
            if (paged_checksums_)
            {
                new_sums.push_back(std::move(sums));
                ++changed.sealed;
            }
            else
            {
                changed.checksums.push_back(std::move(sums));
            }
            for (std::size_t member = 0; member < shards.size(); ++member)
            {
                encoded[member].insert(encoded[member].end(), shards[member].begin(), shards[member].end());
            }
        }
    }
    changed.tail.assign(buffered.begin() + static_cast<std::ptrdiff_t>(full * stripe_size), buffered.end());
    changed.tail_version = checked_add(changed.tail_version, 1);
    changed.state = relative + bytes.size() / geometry_.block_size == capacity_blocks() ? zone_state::full
                    : changed.state == zone_state::explicit_open                        ? zone_state::explicit_open
                                                                                        : zone_state::implicit_open;
    // Check capacity before touching devices; a new band is assigned below.
    (void)encode(next);
    auto admission = next;
    if (paged_checksums_)
    {
        admission[index].sealed = old_stripes;
    }
    else
    {
        admission[index].checksums.resize(old_stripes);
    }
    admission[index].tail.clear();
    validate(admission);
    // A protected partial tail belongs to the same generation as the new
    // write pointer. Include it in the verified page phase before publishing
    // the root, even if this request does not complete a full stripe.
    const auto checksum_budget =
        store_.config().layout == raid_layout::stripe ? paged_index::max_contiguous_changes : paged_index::max_changes;
    const bool native_run = !update && paged_checksums_ && new_sums.size() <= checksum_budget;
    try
    {
        std::optional<checkpoint_store::dependent_writes> data;
        if (full)
        {
            ensure_band(index);
            changed.band = zones_[index].band;
            bool share = native_run || (update && new_sums.size() <= paged_index::max_changes);
            for (std::size_t i = 0; share && i < devices_.size(); ++i)
            {
                share = store_.shares_flush_domain(i, *devices_[i]);
            }
            if (share)
            {
                const auto address = checked_add(
                    checked_mul(changed.band, checked_mul(geometry_.zone_blocks, geometry_.block_size)),
                    checked_mul(old_stripes, unit_)
                );
                data.emplace(
                    checkpoint_store::dependent_writes{
                        [&, address](std::size_t i) { devices_[i]->write_run(address, encoded[i], false); },
                        [&, address](std::size_t i)
                        {
                            if (verification == stripe_verification::on_commit)
                            {
                                devices_[i]->verify_run(address, encoded[i]);
                            }
                        }
                    }
                );
            }
            else
            {
                write_stripe(changed.band, old_stripes, encoded, verification);
                for (const auto& dev : devices_)
                {
                    dev->manage_zone(changed.band, zone_op::close);
                }
            }
        }
        if (update)
        {
            // Only inactive tail slots and fresh COW pages can be written before the root.
            // Holding the array lock keeps the checksum and map publishers in one generation.
            auto commit = [&] { publish(std::move(next), data ? &*data : nullptr); };
            auto publish_map = [&]
            {
                auto tail = encode_tail(index, changed);
                std::optional<checkpoint_store::auxiliary_page> replica;
                if (!tail.empty())
                {
                    replica = checkpoint_store::auxiliary_page{tail_offset(index, changed), tail};
                }
                indexes_.at(update->id)
                    .tree->apply_joined(update->changes, update->context, index_publisher(update->id, commit), replica);
            };
            persist_checksums(index, old_stripes, new_sums, publish_map);
        }
        else if (native_run)
        {
            auto tail = encode_tail(index, changed);
            std::vector<checkpoint_store::auxiliary_page> pages;
            if (!tail.empty())
            {
                pages.push_back({tail_offset(index, changed), tail});
            }
            store_.publish_with_pages(
                pages,
                [&]
                {
                    persist_checksums(
                        index,
                        old_stripes,
                        new_sums,
                        [&] { publish(std::move(next), data ? &*data : nullptr); }
                    );
                }
            );
        }
        else
        {
            persist_tail(index, changed);
            persist_checksums(index, old_stripes, new_sums);
            publish(std::move(next));
        }
        if (zones_[index].state == zone_state::full)
        {
            reclaim();
        }
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

void stripe_array::write(std::uint64_t lba, std::span<const std::uint8_t> bytes)
{
    std::lock_guard lock(mutex_);
    write_locked(lba, bytes);
}

std::uint64_t stripe_array::append(std::uint32_t zone, std::span<const std::uint8_t> bytes)
{
    std::lock_guard lock(mutex_);
    require(zone < zones_.size(), errc::bounds, "native append zone out of bounds");
    require(zones_[zone].state != zone_state::full, errc::invalid, "cannot append to a full native zone");
    auto lba = checked_add(checked_mul(zone, zone_blocks()), write_pointer(zones_[zone]));
    write_locked(lba, bytes);
    return lba;
}

byte_buffer stripe_array::read(std::uint64_t lba, std::uint32_t blocks) const
{
    std::lock_guard lock(mutex_);
    return read_locked(lba, blocks);
}

byte_buffer stripe_array::read_locked(std::uint64_t lba, std::uint32_t blocks) const
{
    auto capacity = checked_mul(zones_.size(), zone_blocks());
    require(
        lba <= capacity && blocks <= capacity - lba && checked_mul(blocks, geometry_.block_size) <= stripe_io_limit(),
        errc::bounds,
        "native read out of bounds"
    );
    byte_buffer out(static_cast<std::size_t>(checked_mul(blocks, geometry_.block_size)));
    std::size_t copied = 0;
    auto cursor = checked_mul(lba, geometry_.block_size), zone_bytes = checked_mul(zone_blocks(), geometry_.block_size);
    while (copied < out.size())
    {
        const auto& zone = zones_[cursor / zone_bytes];
        auto offset = cursor % zone_bytes;
        auto count = std::min<std::uint64_t>(out.size() - copied, zone_bytes - offset);
        if (offset < valid_bytes(zone))
        {
            count = std::min(count, valid_bytes(zone) - offset);
            auto stripe = offset / stripe_bytes(), in_stripe = offset % stripe_bytes();
            if (stripe < stripe_count(zone))
            {
                const auto stripe_size = stripe_bytes();
                if (store_.config().layout == raid_layout::stripe && count >= stripe_size && devices_.size() > 1)
                {
                    // Bound each contiguous member run to one physical transfer.
                    const auto end_stripe =
                        std::min<std::uint64_t>(stripe_count(zone), stripe + member_transfer / unit_);
                    count = std::min(count, end_stripe * stripe_size - offset);
                    const auto end = offset + count;
                    const auto last = (end - 1) / stripe_size;
                    std::vector<std::vector<std::uint32_t>> sums;
                    for (auto i = stripe; i <= last; ++i)
                    {
                        sums.push_back(stripe_checksums(zone, i));
                    }
                    const auto band = checked_mul(zone.band, checked_mul(geometry_.zone_blocks, geometry_.block_size));
                    for (const auto& dev : devices_)
                    {
                        require(bool(dev), errc::unavailable, "RAID0 read requires every member");
                    }
                    member_phase(
                        devices_,
                        [&](zoned_device& dev, std::size_t member)
                        {
                            const auto position = member * unit_;
                            const auto first = stripe + (in_stripe >= position + unit_);
                            const auto stop = last + (end > last * stripe_size + position);
                            if (first >= stop)
                            {
                                return;
                            }
                            const auto size = (stop - first) * unit_;
                            auto bytes = dev.read(band + first * unit_, size);
                            require(bytes.size() == size, errc::io, "short contiguous stripe read");
                            for (auto i = first; i < stop; ++i)
                            {
                                const auto shard = std::span(bytes).subspan((i - first) * unit_, unit_);
                                require(
                                    crc32c(shard) == sums[i - stripe][member],
                                    errc::corrupt,
                                    "native stripe checksum mismatch"
                                );
                                const auto logical = i * stripe_size + position;
                                const auto begin = std::max(offset, logical);
                                const auto length = std::min(end, logical + unit_) - begin;
                                std::copy_n(
                                    shard.begin() + (begin - logical),
                                    length,
                                    out.begin() + copied + (begin - offset)
                                );
                            }
                        }
                    );
                }
                else
                {
                    count = std::min(count, stripe_bytes() - in_stripe);
                    read_stripe_range(zone, stripe, in_stripe, std::span(out).subspan(copied, count));
                }
            }
            else
            {
                count = std::min<std::uint64_t>(count, zone.tail.size() - in_stripe);
                std::copy_n(
                    zone.tail.begin() + static_cast<std::ptrdiff_t>(in_stripe),
                    count,
                    out.begin() + static_cast<std::ptrdiff_t>(copied)
                );
            }
        }
        copied += count;
        cursor += count;
    }
    return out;
}

void stripe_array::manage(std::uint32_t index, zone_op operation)
{
    std::lock_guard lock(mutex_);
    manage_locked(index, operation);
}

void stripe_array::manage_locked(std::uint32_t index, zone_op operation, const std::shared_ptr<void>& lease)
{
    require(can_write() && checksum_ready(), errc::read_only, "native array is read-only");
    require(index < zones_.size(), errc::bounds, "native management zone out of bounds");
    authorize_zone(index, lease);
    auto next = zones_;
    auto& z = next[index];
    switch (operation)
    {
        case zone_op::reset:
        {
            auto generation = checked_add(z.generation, 1);
            z = {};
            z.logical = index;
            z.generation = generation;
            break;
        }
        case zone_op::finish:
            z.state = zone_state::full;
            break;
        case zone_op::open:
            require(z.state != zone_state::full, errc::invalid, "cannot open a full native zone");
            z.state = zone_state::explicit_open;
            break;
        case zone_op::close:
            if (z.state == zone_state::implicit_open || z.state == zone_state::explicit_open)
            {
                z.state = valid_bytes(z) ? zone_state::closed : zone_state::empty;
            }
            break;
        default:
            throw error(errc::unsupported, "unsupported native zone operation");
    }
    publish(std::move(next));
    if (operation == zone_op::reset || operation == zone_op::finish || operation == zone_op::close)
    {
        try
        {
            reclaim();
        }
        catch (...)
        {
            poisoned_ = true;
            throw;
        }
    }
}

std::vector<stripe_zone_report> stripe_array::report_zones() const
{
    std::lock_guard lock(mutex_);
    std::vector<stripe_zone_report> report;
    for (std::size_t i = 0; i < zones_.size(); ++i)
    {
        const auto& z = zones_[i];
        auto start = checked_mul(i, zone_blocks());
        report.push_back(
            {z.generation, start, zone_blocks(), capacity_blocks(), checked_add(start, write_pointer(z)), z.state}
        );
    }
    return report;
}

void stripe_array::flush() const
{
    std::lock_guard lock(mutex_);
    require(!poisoned_, errc::io, "native array needs recovery after failed mutation");
    // Every successful mutation already waited for all data and metadata barriers.
}

void stripe_array::scrub() const
{
    std::lock_guard lock(mutex_);
    require(!rebuild_, errc::resource, "native member rebuild is incomplete");
    store_.scrub();
    for (const auto& [id, item] : indexes_)
    {
        (void)id;
        item.tree->scrub();
    }
    for (const auto& z : zones_)
    {
        for (std::size_t i = 0; i < stripe_count(z); ++i)
        {
            (void)read_stripe(z, i, true);
        }
    }
    for (std::uint32_t i = 0; i < zones_.size(); ++i)
    {
        if (!zones_[i].tail.empty())
        {
            (void)recover_tail(
                i,
                zones_[i],
                static_cast<std::uint32_t>(zones_[i].tail.size()),
                crc32c(zones_[i].tail),
                true
            );
        }
    }
}

void stripe_array::repair_zone(std::uint32_t index)
{
    std::lock_guard lock(mutex_);
    require(can_write(), errc::read_only, "native repair needs all members writable");
    require(index < zones_.size(), errc::bounds, "native repair zone out of bounds");
    try
    {
        if (stripe_count(zones_[index]) != 0)
        {
            ensure_band(index, true);
        }
        if (!zones_[index].tail.empty())
        {
            auto next = zones_;
            next[index].tail_version = checked_add(next[index].tail_version, 1);
            persist_tail(index, next[index]);
            publish(std::move(next));
        }
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

std::uint64_t stripe_array::tail_region_size() const
{
    // Tail pairs are addressed by logical zone number. V3–V5 reserved one
    // pair for every physical band. Preserve their persisted arena geometry.
    const auto slots = compact_tails_ ? std::min(physical_zones_, 1024U) : physical_zones_;
    return checked_mul(checked_mul(slots, 2), tail_record_size());
}

std::uint64_t stripe_array::tail_record_size() const
{
    return ((stripe_bytes() + 512 + 4095) / 4096) * 4096;
}

byte_buffer stripe_array::encode_tail(std::uint32_t index, const zone_mapping& z) const
{
    if (z.tail.empty())
    {
        return {};
    }
    encoder e;
    e.string("tauSHORA-tail");
    e.u32(1);
    e.u32(index);
    e.u64(z.generation);
    e.u64(z.tail_version);
    e.blob(z.tail);
    auto record = frame(e.bytes);
    require(record.size() <= tail_record_size(), errc::bounds, "partial-stripe record exceeds slot");
    record.resize(
        (record.size() + checkpoint_store::page_size - 1) / checkpoint_store::page_size * checkpoint_store::page_size
    );
    return record;
}

std::uint64_t stripe_array::tail_offset(std::uint32_t index, const zone_mapping& z) const
{
    return checked_mul(checked_add(checked_mul(index, 2), z.tail_version % 2), tail_record_size());
}

void stripe_array::persist_tail(std::uint32_t index, const zone_mapping& z)
{
    auto record = encode_tail(index, z);
    if (!record.empty())
    {
        store_.write_auxiliary(tail_offset(index, z), record);
    }
}

byte_buffer stripe_array::recover_tail(
    std::uint32_t index,
    const zone_mapping& z,
    std::uint32_t length,
    std::uint32_t checksum,
    bool require_all
) const
{
    require(
        length && length < stripe_bytes() && length % geometry_.block_size == 0 && z.tail_version,
        errc::corrupt,
        "invalid partial-stripe reference"
    );
    auto offset = checked_mul(checked_add(checked_mul(index, 2), z.tail_version % 2), tail_record_size());
    std::optional<byte_buffer> recovered;
    for (std::uint32_t member = 0; member < store_.config().members; ++member)
    {
        if (!require_all && pending_target(index, member))
        {
            continue;
        }
        std::optional<byte_buffer> candidate;
        try
        {
            auto payload = unframe(store_.read_auxiliary(member, offset, static_cast<std::size_t>(tail_record_size())));
            decoder d{payload};
            require(
                d.string() == "tauSHORA-tail" && d.u32() == 1 && d.u32() == index && d.u64() == z.generation
                    && d.u64() == z.tail_version,
                errc::corrupt,
                "partial-stripe record identity mismatch"
            );
            auto bytes = d.blob(512 * 1024);
            d.end();
            require(
                bytes.size() == length && crc32c(bytes) == checksum,
                errc::corrupt,
                "partial-stripe record checksum mismatch"
            );
            candidate = std::move(bytes);
        }
        catch (const error&)
        {
            if (require_all)
            {
                throw;
            }
        }
        if (candidate)
        {
            require(!recovered || *recovered == *candidate, errc::corrupt, "conflicting partial-stripe replicas");
            recovered = std::move(candidate);
        }
    }
    require(recovered.has_value(), errc::unavailable, "no valid referenced partial-stripe replica");
    return std::move(*recovered);
}

bool stripe_array::pending_target(std::uint32_t zone, std::uint32_t member) const
{
    return rebuild_ && zone < rebuild_->done.size() && !rebuild_->done[zone] && rebuild_->targets.contains(member)
           && store_.members()[member] == rebuild_->targets.at(member);
}

const std::vector<std::uint32_t>& stripe_array::volume(const std::string& id) const
{
    auto it = volumes_.find(id);
    require(it != volumes_.end(), errc::invalid, "unknown native volume");
    return it->second;
}

std::shared_ptr<void> stripe_array::acquire_volume(const std::string& id)
{
    std::lock_guard lock(mutex_);
    (void)volume(id);
    auto& owner = volume_leases_[id];
    require(owner.expired(), errc::resource, "native volume already has an active view");
    auto token = std::make_shared<int>(0);
    owner = token;
    return token;
}

void stripe_array::authorize_zone(std::uint32_t zone, const std::shared_ptr<void>& lease) const
{
    for (const auto& [id, owner] : volume_leases_)
    {
        if (auto active = owner.lock())
        {
            const auto& extents = volume(id);
            if (std::find(extents.begin(), extents.end(), zone) != extents.end())
            {
                require(
                    active == lease && !active.owner_before(lease) && !lease.owner_before(active),
                    errc::resource,
                    "mutation requires the owning volume lease"
                );
                return;
            }
        }
    }
    require(!lease, errc::invalid, "volume lease does not own this zone");
}

std::vector<std::string> stripe_array::volume_ids() const
{
    std::lock_guard lock(mutex_);
    std::vector<std::string> ids;
    for (const auto& [id, extents] : volumes_)
    {
        (void)extents;
        ids.push_back(id);
    }
    return ids;
}

std::vector<std::uint32_t> stripe_array::allocate(std::uint32_t count) const
{
    require(count && count <= zones_.size(), errc::invalid, "invalid native volume zone count");
    std::set<std::uint32_t> owned;
    for (const auto& [id, extents] : volumes_)
    {
        (void)id;
        owned.insert(extents.begin(), extents.end());
    }
    std::vector<std::uint32_t> chosen;
    for (std::uint32_t i = 0; i < zones_.size() && chosen.size() < count; ++i)
    {
        if (!owned.contains(i) && zones_[i].state == zone_state::empty)
        {
            chosen.push_back(i);
        }
    }
    require(chosen.size() == count, errc::no_space, "not enough unowned empty native zones");
    return chosen;
}

void stripe_array::publish_volumes(std::map<std::string, std::vector<std::uint32_t>> volumes)
{
    auto previous = std::move(volumes_);
    volumes_ = std::move(volumes);
    try
    {
        publish(zones_);
    }
    catch (...)
    {
        volumes_ = std::move(previous);
        throw;
    }
}

void stripe_array::create_volume(const std::string& id, std::uint32_t count)
{
    std::lock_guard lock(mutex_);
    require(
        !id.empty() && id.size() <= 128 && !volumes_.contains(id),
        errc::invalid,
        "invalid or duplicate native volume"
    );
    auto next = volumes_;
    next.emplace(id, allocate(count));
    publish_volumes(std::move(next));
}

void stripe_array::initialize_volumes(const std::map<std::string, std::uint32_t>& volumes)
{
    std::lock_guard lock(mutex_);
    require(
        volumes_.empty() && !volumes.empty() && !rebuild_ && !maintenance_,
        errc::invalid,
        "native group is already owned or busy"
    );
    for (const auto& z : zones_)
    {
        require(z.state == zone_state::empty && !valid_bytes(z), errc::invalid, "native group contains data");
    }
    std::map<std::string, std::vector<std::uint32_t>> next;
    std::uint32_t cursor = 0;
    for (const auto& [id, count] : volumes)
    {
        require(
            !id.empty() && id.size() <= 128 && count && count <= zones_.size() - cursor,
            errc::bounds,
            "invalid initial native volume allocation"
        );
        auto& extents = next[id];
        for (std::uint32_t i = 0; i < count; ++i)
        {
            extents.push_back(cursor++);
        }
    }
    publish_volumes(std::move(next));
}

void stripe_array::grow_pool(std::uint32_t count)
{
    std::lock_guard lock(mutex_);
    require(!rebuild_ && !maintenance_, errc::resource, "finish native jobs before extending the zone map");
    require(
        count && count <= 1024 && zones_.size() + count < physical_zones_,
        errc::bounds,
        "native growth must retain a spare band"
    );
    auto next = zones_;
    next.resize(next.size() + count);
    for (std::uint32_t i = static_cast<std::uint32_t>(zones_.size()); i < next.size(); ++i)
    {
        next[i].logical = i;
    }
    publish(std::move(next));
}

void stripe_array::grow_volume(const std::string& id, std::uint32_t count)
{
    std::lock_guard lock(mutex_);
    const auto& owned = volume(id);
    require(
        !volume_leases_.contains(id) || volume_leases_.at(id).expired(),
        errc::resource,
        "cannot grow a leased native volume"
    );
    if (owned.size() >= 4)
    {
        const auto map = indexes_.find("block/" + id);
        require(
            map == indexes_.end() || map->second.owner != id,
            errc::unsupported,
            "cannot grow a translated backing volume"
        );
        auto sector = read_locked(checked_mul(owned.front(), zone_blocks()), 1);
        require(!has_translated_header(sector, id), errc::unsupported, "cannot grow a translated backing volume");
    }
    auto extents = allocate(count);
    auto next = volumes_;
    next.at(id).insert(next.at(id).end(), extents.begin(), extents.end());
    publish_volumes(std::move(next));
}

stripe_zone_report stripe_array::volume_zone_report(const std::vector<std::uint32_t>& extents, std::size_t zone) const
{
    const auto& z = zones_[extents[zone]];
    const auto start = checked_mul(zone, zone_blocks());
    return {z.generation, start, zone_blocks(), capacity_blocks(), start + write_pointer(z), z.state};
}

stripe_zone_report stripe_array::report_volume_zone(const std::string& id, std::uint64_t zone) const
{
    std::lock_guard lock(mutex_);
    const auto& extents = volume(id);
    require(zone < extents.size(), errc::bounds, "volume zone out of range");
    return volume_zone_report(extents, zone);
}

std::vector<stripe_zone_report> stripe_array::report_volume(const std::string& id) const
{
    std::lock_guard lock(mutex_);
    const auto& extents = volume(id);
    std::vector<stripe_zone_report> report;
    report.reserve(extents.size());
    for (std::size_t i = 0; i < extents.size(); ++i)
    {
        report.push_back(volume_zone_report(extents, i));
    }
    return report;
}

std::function<byte_buffer()> stripe_array::prepare_stripe_read(
    const std::string& id,
    std::uint64_t lba,
    std::uint32_t sectors
) const
{
    auto fetch = record_read(id, lba, sectors, true);
    if (!fetch)
    {
        return {};
    }
    std::lock_guard lock(mutex_);
    if (store_.config().layout == raid_layout::stripe)
    {
        return fetch;
    }
    return [this, id, lba, sectors, fetch = std::move(fetch)]
    {
        try
        {
            return fetch();
        }
        catch (const error& e)
        {
            if (e.code != errc::unavailable && e.code != errc::io && e.code != errc::corrupt)
            {
                throw;
            }
        }
        return read_volume(id, lba, sectors);
    };
}

std::function<byte_buffer()> stripe_array::record_read(
    const std::string& id,
    std::uint64_t lba,
    std::uint32_t sectors,
    bool verify_shard
) const
{
    std::lock_guard lock(mutex_);
    const auto& extents = volume(id);
    const auto logical = lba / zone_blocks();
    if (logical >= extents.size())
    {
        return {};
    }
    const auto& zone = zones_[extents[logical]];
    const auto position = (lba % zone_blocks()) * geometry_.block_size;
    const auto bytes = std::uint64_t(sectors) * geometry_.block_size;
    const auto stripe = position / stripe_bytes();
    const auto within = position % unit_;
    if (stripe >= stripe_count(zone) || bytes > unit_ - within)
    {
        return {};
    }
    const auto member = read_member(zone, stripe, static_cast<std::uint32_t>((position % stripe_bytes()) / unit_));
    const auto dev = devices_[member];
    if (!dev || !dev->concurrent_reads() || pending_target(zone.logical, member))
    {
        return {};
    }
    const auto base = zone.band * checked_mul(geometry_.zone_blocks, geometry_.block_size) + stripe * unit_;
    if (verify_shard)
    {
        if (!sectors)
        {
            return {};
        }
        const auto expected = stripe_checksums(zone, stripe).at(member);
        if (fragment_cache_ && bytes < unit_)
        {
            return [cache = fragment_cache_,
                    dev,
                    member,
                    logical = zone.logical,
                    generation = zone.generation,
                    base,
                    unit = unit_,
                    expected,
                    within,
                    bytes]
            { return cache->read(dev, member, logical, generation, base, unit, expected, within, bytes); };
        }
        return [dev, base, within, bytes, unit = unit_, expected]
        {
            auto shard = dev->read(base, unit);
            require(
                shard.size() == unit && crc32c(shard) == expected,
                errc::corrupt,
                "native data shard failed verification"
            );
            return byte_buffer(shard.begin() + within, shard.begin() + within + bytes);
        };
    }
    const auto offset = base + within;
    return [dev, offset, bytes] { return dev->read(offset, bytes); };
}

byte_buffer stripe_array::read_volume(const std::string& id, std::uint64_t lba, std::uint32_t blocks) const
{
    std::lock_guard lock(mutex_);
    const auto& extents = volume(id);
    auto total = checked_mul(extents.size(), zone_blocks());
    require(
        lba <= total && blocks <= total - lba && checked_mul(blocks, geometry_.block_size) <= stripe_io_limit(),
        errc::bounds,
        "native volume read out of bounds"
    );
    if (blocks && blocks <= zone_blocks() - lba % zone_blocks())
    {
        return read_locked(checked_mul(extents[lba / zone_blocks()], zone_blocks()) + lba % zone_blocks(), blocks);
    }
    byte_buffer out;
    out.reserve(static_cast<std::size_t>(checked_mul(blocks, geometry_.block_size)));
    while (blocks)
    {
        auto relative = lba % zone_blocks();
        auto count = static_cast<std::uint32_t>(std::min<std::uint64_t>(blocks, zone_blocks() - relative));
        auto data = read_locked(checked_add(checked_mul(extents[lba / zone_blocks()], zone_blocks()), relative), count);
        out.insert(out.end(), data.begin(), data.end());
        lba += count;
        blocks -= count;
    }
    return out;
}

void stripe_array::write_volume(
    const std::string& id,
    std::uint64_t lba,
    std::span<const std::uint8_t> bytes,
    const std::shared_ptr<void>& lease,
    const index_update* update,
    stripe_verification verification
)
{
    std::lock_guard lock(mutex_);
    const auto& extents = volume(id);
    auto index = lba / zone_blocks();
    require(index < extents.size(), errc::bounds, "native volume write out of bounds");
    if (update)
    {
        require(this->index(update->id).owner == id && !id.empty(), errc::invalid, "unexpected embedded map owner");
    }
    write_locked(
        checked_add(checked_mul(extents[index], zone_blocks()), lba % zone_blocks()),
        bytes,
        lease,
        update,
        verification
    );
}

std::uint64_t stripe_array::append_volume(
    const std::string& id,
    std::uint32_t index,
    std::span<const std::uint8_t> bytes,
    const std::shared_ptr<void>& lease
)
{
    std::lock_guard lock(mutex_);
    const auto& extents = volume(id);
    require(index < extents.size(), errc::bounds, "native volume append out of bounds");
    require(
        zones_[extents[index]].state != zone_state::full,
        errc::invalid,
        "cannot append to a full native volume zone"
    );
    auto relative = write_pointer(zones_[extents[index]]);
    write_locked(checked_add(checked_mul(extents[index], zone_blocks()), relative), bytes, lease);
    return checked_add(checked_mul(index, zone_blocks()), relative);
}

void stripe_array::manage_volume(
    const std::string& id,
    std::uint32_t index,
    zone_op operation,
    const std::shared_ptr<void>& lease
)
{
    std::lock_guard lock(mutex_);
    const auto& extents = volume(id);
    require(index < extents.size(), errc::bounds, "native volume management out of bounds");
    manage_locked(extents[index], operation, lease);
}

byte_buffer stripe_array::encode_rebuild(const stripe_rebuild& job) const
{
    encoder e;
    e.string("tauSHORA-native-rebuild");
    e.u32(1);
    e.u64(job.epoch);
    e.u32(static_cast<std::uint32_t>(job.targets.size()));
    for (const auto& [slot, id] : job.targets)
    {
        e.u32(slot);
        e.string(id);
    }
    e.blob(job.done);
    e.u32(job.zone);
    e.u32(job.member);
    e.u64(job.copied_bytes);
    e.u8(job.paused);
    require(e.bytes.size() <= 4096, errc::no_space, "native rebuild descriptor exceeds annotation reserve");
    return e.bytes;
}

stripe_rebuild stripe_array::decode_rebuild(decoder& d) const
{
    require(
        d.string() == "tauSHORA-native-rebuild" && d.u32() == 1,
        errc::unsupported,
        "unknown native checkpoint annotation"
    );
    stripe_rebuild job;
    job.epoch = d.u64();
    auto count = d.u32();
    require(count && count <= store_.config().parity(), errc::corrupt, "invalid native rebuild target count");
    for (std::uint32_t i = 0; i < count; ++i)
    {
        auto slot = d.u32();
        auto id = d.string();
        require(
            slot < store_.config().members && !id.empty() && id.size() <= 128 && job.targets.emplace(slot, id).second,
            errc::corrupt,
            "invalid native rebuild target"
        );
    }
    job.done = d.blob(1024);
    job.zone = d.u32();
    job.member = d.u32();
    job.copied_bytes = d.u64();
    auto paused = d.u8();
    require(paused <= 1, errc::corrupt, "invalid native rebuild pause state");
    job.paused = paused;
    require(
        job.zone < zones_.size() && job.member < store_.config().members,
        errc::corrupt,
        "invalid native rebuild progress hint"
    );
    return job;
}

std::optional<stripe_rebuild> stripe_array::rebuild_status() const
{
    std::lock_guard lock(mutex_);
    return rebuild_;
}

bool stripe_array::redundancy_restored() const
{
    std::lock_guard lock(mutex_);
    return !rebuild_ && store_.healthy()
           && std::all_of(
               indexes_.begin(),
               indexes_.end(),
               [](const auto& entry) { return entry.second.tree->membership_ready(); }
           );
}

std::uint64_t stripe_array::checkpoint_sequence() const
{
    std::lock_guard lock(mutex_);
    return store_.sequence();
}

void stripe_array::pause_rebuild(bool paused)
{
    std::lock_guard lock(mutex_);
    require(rebuild_ && can_write(), errc::read_only, "pause requires enrolled writable rebuild membership");
    rebuild_->paused = paused;
    publish(zones_);
}

void stripe_array::begin_replacement(const std::map<std::uint32_t, stripe_replacement>& replacements)
{
    std::lock_guard lock(mutex_);
    require(
        !poisoned_ && !rebuild_ && !store_.maintenance(),
        errc::resource,
        "native array already needs recovery or member enrollment"
    );
    require(
        !replacements.empty() && replacements.size() <= store_.config().parity(),
        errc::invalid,
        "invalid native replacement count"
    );
    auto maximum_stripes = checked_mul(geometry_.capacity_blocks, geometry_.block_size) / unit_;
    auto full_map =
        paged_checksums_ ? 0 : checked_mul(checked_mul(maximum_stripes, store_.config().members * 4), zones_.size());
    std::uint64_t index_reserve = 0;
    for (const auto& [id, item] : indexes_)
    {
        index_reserve = checked_add(
            index_reserve,
            std::max<std::size_t>(8192, item.root.size()) + id.size() + item.owner.size() + 32
        );
    }
    require(
        checked_add(index_reserve, checked_add(full_map, checked_add(checked_mul(zones_.size(), 200), 4352)))
            <= checkpoint_store::max_payload,
        errc::no_space,
        "native geometry lacks rebuilding metadata reserve"
    );
    std::uint32_t active = 0;
    for (const auto& z : zones_)
    {
        active += z.state != zone_state::empty && z.state != zone_state::full;
    }
    require(
        !geometry_.max_active || active + 1 < geometry_.max_active,
        errc::resource,
        "finish active zones to reserve rebuilding resources"
    );
    stripe_rebuild job;
    job.epoch = checked_add(store_.membership_epoch(), 1);
    job.done.resize(zones_.size());
    auto next_leases = leases_;
    auto next_devices = all_devices_;
    std::map<std::uint32_t, std::shared_ptr<storage_device>> metadata;
    for (const auto& [slot, replacement] : replacements)
    {
        const auto& m = replacement.metadata;
        const auto& d = replacement.data;
        require(
            slot < store_.config().members && m && d && m->identity() == d->identity()
                && !store_.knows_device(m->identity()) && same_geometry(geometry_, d->geometry()),
            errc::invalid,
            "invalid native replacement identity/geometry"
        );
        auto metadata_end = tail_region_size();
        for (const auto& [name, item] : indexes_)
        {
            (void)name;
            metadata_end =
                std::max(metadata_end, checked_add(item.offset, checked_mul(item.pages, paged_index::page_size)));
        }
        require(
            m->size() >= checked_add(checkpoint_store::media_size, metadata_end),
            errc::no_space,
            "replacement has insufficient conventional log reservation"
        );
        const auto report = d->report_zones();
        require(
            report.size() >= physical_zones_ && report.size() <= 65536,
            errc::bounds,
            "replacement physical zone count is incompatible"
        );
        for (const auto& z : report)
        {
            require(
                z.wp == 0 && z.state == zone_state::empty,
                errc::invalid,
                "replacement physical zones must be reset"
            );
        }
        auto lease = d->try_acquire_writer();
        require(bool(lease), errc::resource, "replacement physical adapter is busy or read-only");
        require(
            next_leases.emplace(d->identity(), std::move(lease)).second,
            errc::invalid,
            "duplicate native replacement identity"
        );
        metadata.emplace(slot, m);
        job.targets.emplace(slot, d->identity());
        next_devices.push_back(d);
    }
    try
    {
        store_.begin_replacement(metadata, encode_rebuild(job));
        maintenance_.reset();
        maintenance_scan_.reset();
        leases_ = std::move(next_leases);
        rebuild_ = std::move(job);
        attach(std::move(next_devices));
        validate(zones_);
    }
    catch (...)
    {
        if (store_.maintenance())
        {
            poisoned_ = true;
        }
        throw;
    }
}

void stripe_array::repair_tail_member(std::uint32_t index, std::uint32_t member)
{
    const auto& z = zones_[index];
    if (z.tail.empty())
    {
        return;
    }
    encoder e;
    e.string("tauSHORA-tail");
    e.u32(1);
    e.u32(index);
    e.u64(z.generation);
    e.u64(z.tail_version);
    e.blob(z.tail);
    auto bytes = frame(e.bytes);
    bytes.resize(static_cast<std::size_t>(tail_record_size()));
    auto offset = checked_mul(checked_add(checked_mul(index, 2), z.tail_version % 2), tail_record_size());
    try
    {
        if (unframe(store_.read_auxiliary(member, offset, bytes.size())) == e.bytes)
        {
            return;
        }
    }
    catch (const error&)
    {
    } // Repair only an invalid destination replica.
    store_.write_auxiliary_member(member, offset, bytes);
    require(
        store_.read_auxiliary(member, offset, bytes.size()) == bytes,
        errc::corrupt,
        "rebuilt native tail failed readback"
    );
}

bool stripe_array::step_rebuild(std::size_t max_bytes)
{
    std::lock_guard lock(mutex_);
    require(!poisoned_ && rebuild_, errc::invalid, "no native member rebuild to resume");
    require(max_bytes >= unit_ && max_bytes <= 16 * 1024 * 1024, errc::bounds, "invalid native rebuild byte budget");
    auto proposed = store_.proposed_members();
    require(
        std::all_of(proposed.begin(), proposed.end(), [&](const auto& id) { return leases_.contains(id); }),
        errc::read_only,
        "native rebuild needs all proposed physical writers"
    );
    if (rebuild_->paused)
    {
        return false;
    }
    try
    {
        if (store_.maintenance())
        {
            if (store_.step_maintenance(std::min<std::size_t>(max_bytes, checkpoint_store::bank_size)))
            {
                decode();
                attach(all_devices_);
            }
            return false;
        }
        require(can_write(), errc::read_only, "native rebuild needs healthy checkpoint membership");
        // Root epochs remain old while auxiliary pages are copied. Unrelated
        // native volumes remain writable; the affected block map is fenced.
        for (const auto& [name, item] : indexes_)
        {
            if (!item.tree->membership_ready())
            {
                (void)name;
                item.tree->repair_membership_step();
                return false;
            }
        }
        // Orphan/open recovery must not issue one command per physical zone
        // while holding the foreground lock. Each call retires at most one.
        if (reclaim(true))
        {
            return false;
        }
        auto& job = *rebuild_;
        auto index = static_cast<std::uint32_t>(std::find(job.done.begin(), job.done.end(), 0) - job.done.begin());
        require(index < zones_.size(), errc::corrupt, "unfinished native rebuild has no pending zone");
        const auto& z = zones_[index];
        auto count = stripe_count(z);
        if (!rebuild_scan_ || rebuild_scan_->zone != index || rebuild_scan_->generation != z.generation
            || rebuild_scan_->band != z.band || rebuild_scan_->stripes != count)
        {
            rebuild_scan_ = rebuild_scan{index, z.band, job.targets.begin()->first, z.generation, count};
        }
        auto& scan = *rebuild_scan_;
        const auto quantum = max_bytes / unit_;
        auto base = count ? checked_mul(z.band, checked_mul(geometry_.zone_blocks, geometry_.block_size)) : 0;
        if (count && scan.phase != rebuild_scan::phase_kind::verify)
        {
            const auto member = scan.member;
            const auto& target = devices_[member];
            if (scan.phase == rebuild_scan::phase_kind::prefix)
            {
                const auto physical = target->report_zone(z.band);
                scan.prefix = static_cast<std::size_t>(std::min<std::uint64_t>(physical.wp / unit_, count));
                bool valid = scan.prefix == count || (physical.wp % unit_ == 0 && physical.state != zone_state::full);
                auto end = std::min(scan.prefix, scan.cursor + quantum);
                while (scan.cursor < end && valid)
                {
                    valid = crc32c(target->read(base + scan.cursor * unit_, unit_))
                            == stripe_checksums(z, scan.cursor)[member];
                    ++scan.cursor;
                }
                if (!valid)
                {
                    scan.phase = rebuild_scan::phase_kind::sources;
                    scan.cursor = 0;
                    return false;
                }
                if (scan.cursor < scan.prefix)
                {
                    return false;
                }
                scan.phase = rebuild_scan::phase_kind::copy;
                // Keep prefix verification and copy in separate byte quanta.
                if (scan.prefix)
                {
                    return false;
                }
            }
            if (scan.phase == rebuild_scan::phase_kind::sources)
            {
                auto end = std::min(count, scan.cursor + quantum);
                for (; scan.cursor < end; ++scan.cursor)
                {
                    (void)read_stripe(z, scan.cursor, false, member);
                }
                if (scan.cursor == count)
                {
                    target->manage_zone(z.band, zone_op::reset);
                    scan.prefix = scan.cursor = 0;
                    scan.phase = rebuild_scan::phase_kind::copy;
                }
                return false;
            }
            if (scan.prefix == count)
            {
                auto next = job.targets.upper_bound(member);
                scan.cursor = 0;
                if (next == job.targets.end())
                {
                    scan.phase = rebuild_scan::phase_kind::verify;
                }
                else
                {
                    scan.member = next->first;
                    scan.phase = rebuild_scan::phase_kind::prefix;
                }
                return false;
            }
            auto chunk = std::min(count - scan.prefix, quantum);
            byte_buffer bytes;
            for (std::size_t stripe = scan.prefix; stripe < scan.prefix + chunk; ++stripe)
            {
                auto shards = physical_shards(stripe, read_stripe(z, stripe));
                bytes.insert(bytes.end(), shards[member].begin(), shards[member].end());
            }
            target->write(base + scan.prefix * unit_, bytes);
            target->flush();
            require(
                target->read(base + scan.prefix * unit_, bytes.size()) == bytes,
                errc::corrupt,
                "rebuilt native stripe failed readback"
            );
            target->manage_zone(z.band, zone_op::close);
            scan.prefix += chunk;
            job.zone = index;
            job.member = member;
            job.copied_bytes = checked_mul(scan.prefix, unit_);
            publish(zones_);
            return false;
        }
        // Final stripe verification also yields between quanta. A foreground
        // reset, remap or new sealed stripe invalidates the scan above. Tail-only
        // writes need no data rescan: their latest replicas are verified below.
        auto end = std::min(count, scan.cursor + quantum);
        for (; scan.cursor < end; ++scan.cursor)
        {
            (void)read_stripe(z, scan.cursor, true);
        }
        if (scan.cursor < count)
        {
            return false;
        }
        for (const auto& [member, id] : job.targets)
        {
            (void)id;
            repair_tail_member(index, member);
            if (count && z.state == zone_state::full && devices_[member]->report_zone(z.band).state != zone_state::full)
            {
                devices_[member]->manage_zone(z.band, zone_op::finish);
            }
        }
        if (!z.tail.empty())
        {
            (void)recover_tail(index, z, static_cast<std::uint32_t>(z.tail.size()), crc32c(z.tail), true);
        }
        job.done[index] = 1;
        job.zone = index;
        job.copied_bytes = checked_mul(count, unit_);
        bool finished = std::find(job.done.begin(), job.done.end(), 0) == job.done.end();
        if (finished)
        {
            rebuild_.reset();
        }
        publish(zones_);
        rebuild_scan_.reset();
        return finished;
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}
} // namespace tau::shora
