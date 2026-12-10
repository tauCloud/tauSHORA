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
    std::scoped_lock lock(mutex_);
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
    if (store_.config().layout != raid_layout::stripe)
    {
        return max_io;
    }
    return std::max<std::size_t>(
        max_io,
        std::min<std::uint64_t>(2_MiB * devices_.size(), stripe_bytes() * paged_index::max_changes)
    );
}

std::size_t stripe_array::stripe_write_limit(stripe_verification verification) const
{
    if (store_.config().layout != raid_layout::stripe)
    {
        return max_io;
    }
    // Each Linux member accepts at most 64 MiB in one verified zone run.
    const auto members = verification == stripe_verification::on_read ? std::min<std::size_t>(devices_.size(), 4) : 1;
    return std::max<std::size_t>(
        max_io,
        std::min<std::uint64_t>(members * 64_MiB, stripe_bytes() * paged_index::max_contiguous_changes)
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
    return !poisoned_ && !closed_ && !journal_loss_ && store_.writable()
           && std::all_of(
               store_.members().begin(),
               store_.members().end(),
               [&](const auto& id) { return leases_.contains(id); }
           );
}

void stripe_array::require_live() const
{
    require(!poisoned_, errc::io, "native array needs reassembly after a failed mutation");
}

void stripe_array::require_mutable() const
{
    require_live();
    require(!closed_, errc::read_only, "native array is closed");
}

bool stripe_array::writable() const
{
    std::scoped_lock lock(mutex_);
    return can_write() && checksum_ready();
}

stripe_group_info stripe_array::group_info() const
{
    std::scoped_lock lock(mutex_);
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
    auto detached = std::move(devices_);
    devices_.clear();
    for (const auto& id : store_.members())
    {
        auto it = by_id.find(id);
        devices_.push_back(it == by_id.end() ? nullptr : it->second);
    }
    // A member that left the roster no longer needs its queue (S1-9): no batch is in flight here.
    for (const auto& d : detached)
    {
        if (d && std::ranges::find(devices_, d) == devices_.end())
        {
            store_.release_io(d.get());
        }
    }
    // A roster change follows a full commit (J5a), so no slot holds unflushed data here.
    data_dirty_.assign(devices_.size(), false);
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
    bool rotate,
    array_options options
)
    : store_(std::move(store))
    , unit_(stripe_unit)
    , options_(std::move(options))
{
    if (options_.io)
    {
        store_.set_io(options_.io);
    }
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
        !rotate || store_.config().layout == raid_layout::raid5,
        errc::invalid,
        "rotating placement requires RAID5"
    );
    rotate_ = rotate;
    compact_tails_ = count > 1024;
    resize_zones(logical_zones);
    if (!unit_)
    {
        unit_ = 64_KiB;
    }
    validate();
    create_journal_layout();
    bands_.reset(physical_zones_, journal_.reserved_spares);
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
    create_checksum_index();
}

stripe_array::stripe_array(
    checkpoint_store store,
    std::vector<std::shared_ptr<zoned_device>> devices,
    array_options options
)
    : store_(std::move(store))
    , options_(std::move(options))
{
    if (options_.io)
    {
        store_.set_io(options_.io);
    }
    decode();
    attach(std::move(devices));
    replay_journal();
    // J4: a writable assembly starts a new epoch before anything else; a read-only or degraded one
    // keeps the replayed state in RAM and writes nothing (J8).
    if (can_write())
    {
        recovery_checkpoint();
    }
}

// Issues no I/O (7.4). A shared array_options::io engine outlives the array, so the array drops its
// devices' queues: the engine must not pin closed members (their worker threads and file locks).
stripe_array::~stripe_array()
{
    for (const auto& device : all_devices_)
    {
        store_.release_io(device.get());
    }
    store_.release_io();
}

stripe_zone_limits stripe_array::default_zone_limits(
    const physical_geometry& geometry,
    std::uint32_t physical_zones,
    std::uint32_t logical_zones
)
{
    auto headroom = [](std::uint32_t x) { return std::min(3U, x / 4); };
    const auto open = geometry.max_open;
    const auto active = geometry.max_active;
    return {
        .max_open = open ? open - headroom(open) : unlimited_logical_cap,
        .max_active = active ? active - std::min(active, std::max(1U, headroom(active))) : unlimited_logical_cap,
        .reserved_spares = physical_zones > logical_zones ? std::min(2U, physical_zones - logical_zones) : 0,
    };
}

std::uint64_t stripe_array::zone_table_copies() const
{
    std::scoped_lock lock(mutex_);
    return zone_table_copies_;
}

std::vector<std::uint32_t> stripe_array::zone_bands() const
{
    std::scoped_lock lock(mutex_);
    require_live();
    std::vector<std::uint32_t> bands(zone_count_);
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        bands[i] = zones_[i].current.band;
    }
    return bands;
}

stripe_array::zone_mapping& stripe_array::mapping(std::uint32_t index)
{
    require(index < zone_count_, errc::bounds, "native zone out of bounds");
    return zones_[index].current;
}

const stripe_array::zone_mapping& stripe_array::mapping(std::uint32_t index) const
{
    require(index < zone_count_, errc::bounds, "native zone out of bounds");
    return zones_[index].current;
}

stripe_array::zone_mapping stripe_array::band_view(const zone_mapping& zone, std::uint32_t band)
{
    zone_mapping view;
    view.logical = zone.logical;
    view.sealed = zone.sealed;
    view.generation = zone.generation;
    view.state = zone.state;
    view.band = band;
    view.tail_version = zone.tail_version;
    return view;
}

void stripe_array::resize_zones(std::uint32_t count)
{
    auto table = std::make_unique<zone_runtime[]>(count);
    for (std::uint32_t i = 0; i < count; ++i)
    {
        if (i < zone_count_)
        {
            table[i] = std::move(zones_[i]);
        }
        table[i].current.logical = i;
    }
    zones_ = std::move(table);
    zone_count_ = count;
    ++zone_table_copies_;
}

void stripe_array::count_zones()
{
    open_zones_ = active_zones_ = 0;
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        const auto state = zones_[i].current.state;
        open_zones_ += state == zone_state::implicit_open || state == zone_state::explicit_open;
        active_zones_ += state != zone_state::empty && state != zone_state::full;
    }
}

void stripe_array::complete()
{
    if (completed_seq_ == durable_seq_)
    {
        dirty_since_ = std::chrono::steady_clock::now();
    }
    ++completed_seq_;
}

void stripe_array::mark_dirty(std::uint32_t index)
{
    complete();
    if (!zones_[index].dirty)
    {
        zones_[index].dirty = true;
        dirty_zones_.push_back(index);
    }
}

void stripe_array::set_state(std::uint32_t index, zone_state state)
{
    auto& z = mapping(index);
    auto open = [](zone_state s) { return s == zone_state::implicit_open || s == zone_state::explicit_open; };
    auto active = [](zone_state s) { return s != zone_state::empty && s != zone_state::full; };
    open_zones_ = open_zones_ - open(z.state) + open(state);
    active_zones_ = active_zones_ - active(z.state) + active(state);
    z.state = state;
    mark_dirty(index);
}

void stripe_array::check_limits(std::uint32_t index, zone_state state) const
{
    const auto before = mapping(index).state;
    auto open = [](zone_state s) { return s == zone_state::implicit_open || s == zone_state::explicit_open; };
    auto active = [](zone_state s) { return s != zone_state::empty && s != zone_state::full; };
    // Only a growing count is checked, so a zone already counted never fails here.
    require(
        open(before) || !open(state) || open_zones_ < journal_.logical_max_open,
        errc::resource,
        "native open zone limit"
    );
    // A rebuild keeps one more active zone in reserve, as validate() does.
    require(
        active(before) || !active(state)
            || (active_zones_ < journal_.logical_max_active
                && (!rebuild_ || !geometry_.max_active || active_zones_ + 2 < geometry_.max_active)),
        errc::resource,
        "native active zone reserve exhausted"
    );
}

void stripe_array::install_band(std::uint32_t index, std::uint32_t band, std::uint32_t from)
{
    auto& z = mapping(index);
    if (z.band != no_band)
    {
        value_or_throw(bands_.transfer(z.band, index, band_allocator::no_owner));
    }
    if (from != index)
    {
        value_or_throw(bands_.transfer(band, from, index));
    }
    z.band = band;
    mark_dirty(index);
}

void stripe_array::drop_scratch()
{
    if (maintenance_scan_ && maintenance_scan_->scratch != no_band)
    {
        value_or_throw(
            bands_.transfer(maintenance_scan_->scratch, band_allocator::scratch_owner, band_allocator::no_owner)
        );
    }
    maintenance_scan_.reset();
}
} // namespace tau::shora
