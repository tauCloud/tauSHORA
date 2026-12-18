#pragma once
#include <tau/shora/array/stripe_array.hpp>

namespace tau::shora::lab
{
struct zone_usage
{
    std::uint32_t open = 0, active = 0;
};

// v8 enforces the persisted caps even on unlimited members. The usual active reserve already
// fits under that cap. A rebuild needs a second physical slot on small geometries.
inline stripe_zone_limits export_zone_budget(
    const physical_geometry& geometry,
    const stripe_journal_layout& layout,
    bool rebuilding,
    zone_usage reserved = {}
)
{
    const auto open = layout.logical_max_open;
    auto active = layout.logical_max_active;
    if (geometry.max_active)
    {
        const auto slots = rebuilding ? 2U : 1U;
        require(geometry.max_active > slots, errc::resource, "no physical active zones left for export");
        active = std::min(active, geometry.max_active - slots);
    }
    // Linux treats zero as unlimited. Reject an exhausted share before subtracting, and never
    // advertise more simultaneously open zones than can be active.
    require(open > reserved.open && active > reserved.active, errc::resource, "no logical zones left for export");
    active -= reserved.active;
    return {.max_open = std::min(open - reserved.open, active), .max_active = active};
}

inline void check_pool_zone_budget(
    const physical_geometry& geometry,
    const stripe_journal_layout& layout,
    std::size_t logical_zones,
    bool block_only,
    bool read_only
)
{
    require(
        block_only || (!geometry.max_open && !geometry.max_active),
        errc::unsupported,
        "zoned pool exports require unlimited physical zone resources"
    );
    if (read_only)
    {
        return;
    }
    // Pool exports have no per-group throttling. Every zone, including catalog and migration
    // extents, must fit even during replacement. RAID width does not multiply the budget.
    const auto budget = export_zone_budget(geometry, layout, true);
    require(
        logical_zones <= budget.max_open,
        errc::resource,
        "pool group exceeds its logical open or active zone budget"
    );
}
} // namespace tau::shora::lab
