#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/array/translated_volume.hpp>
#include <tau/shora/device/member_phase.hpp>
#include "stripe_internal.hpp"

#include <algorithm>
#include <bit>
#include <set>

namespace tau::shora
{
const std::vector<std::uint32_t>& stripe_array::volume(const std::string& id) const
{
    auto it = volumes_.find(id);
    require(it != volumes_.end(), errc::invalid, "unknown native volume");
    return it->second;
}

std::shared_ptr<void> stripe_array::acquire_volume(const std::string& id)
{
    // Requests read the leases without L4; none is in progress while the map changes.
    const exclusive_section section(*this);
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
    const std::shared_lock state(sync_->state);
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
    require(count && count <= zone_count_, errc::invalid, "invalid native volume zone count");
    std::set<std::uint32_t> owned;
    for (const auto& [id, extents] : volumes_)
    {
        (void)id;
        owned.insert(extents.begin(), extents.end());
    }
    std::vector<std::uint32_t> chosen;
    for (std::uint32_t i = 0; i < zone_count_ && chosen.size() < count; ++i)
    {
        if (!owned.contains(i) && zones_[i].current.state == zone_state::empty)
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
        publish();
    }
    catch (...)
    {
        volumes_ = std::move(previous);
        throw;
    }
}

void stripe_array::create_volume(const std::string& id, std::uint32_t count)
{
    const exclusive_section section(*this);
    require_mutable();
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
    const exclusive_section section(*this);
    require_mutable();
    require(
        volumes_.empty() && !volumes.empty() && !rebuild_ && !maintenance_,
        errc::invalid,
        "native group is already owned or busy"
    );
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        const auto& z = zones_[i].current;
        require(z.state == zone_state::empty && !valid_bytes(z), errc::invalid, "native group contains data");
    }
    std::map<std::string, std::vector<std::uint32_t>> next;
    std::uint32_t cursor = 0;
    for (const auto& [id, count] : volumes)
    {
        require(
            !id.empty() && id.size() <= 128 && count && count <= zone_count_ - cursor,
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
    const exclusive_section section(*this);
    require_mutable();
    require(!rebuild_ && !maintenance_, errc::resource, "finish native jobs before extending the zone map");
    require(
        count && count <= 1024 && zone_count_ + count < physical_zones_,
        errc::bounds,
        "native growth must retain a spare band"
    );
    // New zones are empty and own no band; a refused publication shrinks the table again.
    const auto zones = zone_count_;
    resize_zones(zones + count);
    // Growth may take reserved spares; at least one always remains.
    const auto spares = journal_.reserved_spares;
    journal_.reserved_spares = std::min<std::uint32_t>(spares, physical_zones_ - zone_count_);
    bands_.set_reserved_spares(journal_.reserved_spares);
    try
    {
        publish();
    }
    catch (...)
    {
        if (!poisoned_)
        {
            resize_zones(zones);
            journal_.reserved_spares = spares;
            bands_.set_reserved_spares(spares);
        }
        throw;
    }
}

void stripe_array::grow_volume(const std::string& id, std::uint32_t count)
{
    const exclusive_section section(*this);
    require_mutable();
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
    require_live();
    const auto z = snapshot(extents[zone]);
    const auto start = checked_mul(zone, zone_blocks());
    return {z.generation, start, zone_blocks(), capacity_blocks(), start + write_pointer(z), z.state};
}

stripe_zone_report stripe_array::report_volume_zone(const std::string& id, std::uint64_t zone) const
{
    const std::shared_lock state(sync_->state);
    const auto& extents = volume(id);
    require(zone < extents.size(), errc::bounds, "volume zone out of range");
    return volume_zone_report(extents, zone);
}

std::vector<stripe_zone_report> stripe_array::report_volume(const std::string& id) const
{
    const std::shared_lock state(sync_->state);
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
    const operation op(*this);
    const std::shared_lock state(sync_->state);
    require_live();
    const auto& extents = volume(id);
    const auto logical = lba / zone_blocks();
    if (logical >= extents.size())
    {
        return {};
    }
    const auto zone = snapshot(extents[logical]);
    const auto position = (lba % zone_blocks()) * geometry_.block_size;
    const auto bytes = static_cast<std::uint64_t>(sectors) * geometry_.block_size;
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
            const auto part = std::span(shard).subspan(within, bytes);
            return byte_buffer(part.begin(), part.end());
        };
    }
    const auto offset = base + within;
    return [dev, offset, bytes] { return dev->read(offset, bytes); };
}

byte_buffer stripe_array::read_volume(const std::string& id, std::uint64_t lba, std::uint32_t blocks) const
{
    const operation op(*this);
    const std::shared_lock state(sync_->state);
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
    stripe_verification verification,
    bool fua
)
{
    std::uint32_t zone = 0;
    {
        // The volume map changes only in exclusive sections, which drain requests (write_zone holds one).
        const std::shared_lock state(sync_->state);
        const auto& extents = volume(id);
        auto index = lba / zone_blocks();
        require(index < extents.size(), errc::bounds, "native volume write out of bounds");
        if (update)
        {
            require(this->index(update->id).owner == id && !id.empty(), errc::invalid, "unexpected embedded map owner");
        }
        zone = extents[index];
    }
    write_zone(zone, lba % zone_blocks(), bytes, lease, update, verification, fua);
}

std::uint64_t stripe_array::append_volume(
    const std::string& id,
    std::uint32_t index,
    std::span<const std::uint8_t> bytes,
    const std::shared_ptr<void>& lease,
    bool fua
)
{
    std::uint32_t zone = 0;
    {
        const std::shared_lock state(sync_->state);
        require_live();
        const auto& extents = volume(id);
        require(index < extents.size(), errc::bounds, "native volume append out of bounds");
        zone = extents[index];
    }
    const auto relative = write_zone(zone, UINT64_MAX, bytes, lease, nullptr, default_stripe_verification, fua);
    return checked_add(checked_mul(index, zone_blocks()), relative);
}

void stripe_array::manage_volume(
    const std::string& id,
    std::uint32_t index,
    zone_op operation,
    const std::shared_ptr<void>& lease
)
{
    std::uint32_t zone = 0;
    {
        const std::shared_lock state(sync_->state);
        const auto& extents = volume(id);
        require(index < extents.size(), errc::bounds, "native volume management out of bounds");
        zone = extents[index];
    }
    manage_zone_op(zone, operation, lease);
}
} // namespace tau::shora
