#include <tau/shora/array/stripe_array.hpp>
#include "stripe_internal.hpp"

#include <algorithm>

namespace tau::shora
{
// A filesystem retains its original lease throughout the operation. The
// ordinary unleased grow_volume() entry point still refuses an active owner.
stripe_volume_growth stripe_array::grow_leased(
    const std::string& owner,
    const std::string& id,
    const std::shared_ptr<void>& lease,
    std::uint32_t volume_zones,
    std::uint32_t metadata_pages,
    std::uint32_t keys_per_page,
    bool apply
)
{
    using batches = exclusive_section::staged_batches;
    const exclusive_section section(*this, false, apply ? batches::write : batches::keep);
    require_mutable();
    require(
        !journal_loss_ && store_.healthy() && std::ranges::all_of(devices_, [](const auto& d) { return d != nullptr; }),
        errc::read_only,
        "growth requires a healthy roster"
    );
    require(!rebuild_ && !maintenance_ && !store_.maintenance(), errc::resource, "finish native jobs before growth");
    for (const auto& [name, item] : indexes_)
    {
        (void)name;
        require(item.tree->membership_ready(), errc::resource, "finish metadata repair before growth");
    }
    require(
        lease && volumes_.contains(owner) && index(id).owner == owner && !indexes_.contains("block/" + owner),
        errc::invalid,
        "growth requires the native filesystem owner"
    );
    auto& extents = volumes_.at(owner);
    authorize_zone(extents.front(), lease);
    auto& arena = indexes_.at(id);
    require(!apply || (can_write() && checksum_ready() && arena.tree->writable()), errc::read_only, "read-only array");
    stripe_volume_growth plan;
    plan.pool_zones = zone_count_;
    plan.volume_zones = static_cast<std::uint32_t>(extents.size());
    plan.metadata_pages = arena.pages;
    plan.target_volume_zones = volume_zones ? volume_zones : plan.volume_zones;
    plan.target_metadata_pages = metadata_pages ? metadata_pages : arena.pages;
    require(
        plan.target_volume_zones >= plan.volume_zones && plan.target_volume_zones <= logical_zone_limit()
            && plan.target_metadata_pages >= arena.pages && plan.target_metadata_pages <= paged_index::max_pages,
        errc::bounds,
        "cannot shrink or exceed native growth limits"
    );
    const auto zone_bytes = checked_mul(capacity_blocks(), block_size());
    plan.capacity_bytes = checked_mul(plan.volume_zones, zone_bytes);
    plan.target_capacity_bytes = checked_mul(plan.target_volume_zones, zone_bytes);
    plan.target_pool_zones = zone_count_;
    if (!plan.changed())
    {
        return plan;
    }

    // Never claim unowned raw data, even if another empty entry follows it.
    // A staged append can already have a visible WP while its band is idle.
    auto expanded = extents;
    expanded.reserve(plan.target_volume_zones);
    byte_buffer claimed(zone_count_);
    for (const auto& [name, assigned] : volumes_)
    {
        (void)name;
        for (const auto zone : assigned)
        {
            claimed.at(zone) = 1;
        }
    }
    for (std::uint32_t zone = 0; zone < zone_count_; ++zone)
    {
        require(!zones_[zone].needs_remap, errc::resource, "finish recovery remaps before growth");
        if (expanded.size() < plan.target_volume_zones && !claimed[zone] && zones_[zone].current.band == no_band)
        {
            const auto report = report_zone(zone, 0);
            if (report.state == zone_state::empty && !report.wp)
            {
                expanded.push_back(zone);
            }
        }
    }
    const auto extra = plan.target_volume_zones - static_cast<std::uint32_t>(expanded.size());
    require(extra <= logical_zone_limit() - zone_count_, errc::no_space, "insufficient unowned empty native zones");
    plan.target_pool_zones += extra;
    {
        const std::scoped_lock lock(sync_->pending);
        check_checkpoint_budget(plan.target_pool_zones);
    }
    const auto limit = checked_mul(plan.target_metadata_pages, keys_per_page);
    const auto growing_index = plan.target_metadata_pages != arena.pages;
    if (growing_index)
    {
        check_index_growth(arena, limit, plan.target_metadata_pages);
    }
    if (!apply)
    {
        return plan;
    }
    for (auto zone = zone_count_; zone < plan.target_pool_zones; ++zone)
    {
        expanded.push_back(zone);
    }
    if (growing_index)
    {
        // Drain the old radix height before exposing ANY new geometry.
        publish();
    }
    const auto spares = journal_.reserved_spares;
    if (extra)
    {
        resize_zones(plan.target_pool_zones);
        journal_.reserved_spares = std::min(spares, physical_zones_ - zone_count_);
        bands_.set_reserved_spares(journal_.reserved_spares);
    }
    extents.swap(expanded);
    try
    {
        if (growing_index)
        {
            // grow_arena's root publisher certifies this volume directory,
            // pool size and metadata descriptor in the same checkpoint.
            arena.pages = plan.target_metadata_pages;
            arena.tree->grow_arena(limit, arena.pages);
        }
        else
        {
            publish();
        }
    }
    catch (...)
    {
        if (!store_.writable())
        {
            poison();
        }
        // The larger zone array still has the original prefix. Discard its
        // unused suffix logically without allocating in the exception path.
        zone_count_ = plan.pool_zones;
        journal_.reserved_spares = spares;
        bands_.set_reserved_spares(spares);
        extents.swap(expanded);
        arena.pages = plan.metadata_pages;
        throw;
    }
    if (growing_index && format_version_ == native_format_version_v9)
    {
        try
        {
            configure_overlay_limits();
        }
        catch (...)
        {
            // The new root is already durable. Never let the mounted
            // filesystem continue with stale bounds after an internal error.
            poison();
            throw;
        }
    }
    return plan;
}
} // namespace tau::shora
