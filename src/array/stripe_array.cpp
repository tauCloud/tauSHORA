#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/array/translated_volume.hpp>
#include <tau/shora/device/member_phase.hpp>
#include "stripe_internal.hpp"

#include <algorithm>
#include <bit>
#include <set>

namespace tau::shora
{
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
} // namespace tau::shora
