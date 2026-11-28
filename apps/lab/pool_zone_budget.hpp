#pragma once
#include <tau/shora/device/zoned_device.hpp>

namespace tau::shora::lab
{
inline void check_pool_zone_budget(
    const physical_geometry& geometry,
    std::size_t logical_zones,
    bool block_only,
    bool read_only
)
{
    if (!geometry.max_open && !geometry.max_active)
    {
        return;
    }
    require(block_only, errc::unsupported, "zoned pool exports require unlimited zone resources");
    if (read_only)
    {
        return;
    }
    // Count every zone of this group, including catalog and migration extents.
    // Limits apply to each member; RAID width does not multiply the budget.
    require(
        !geometry.max_open || logical_zones <= geometry.max_open,
        errc::resource,
        "pool group exceeds its per-member open-zone budget"
    );
    // Native replacement keeps two active slots outside the logical address space.
    require(
        !geometry.max_active || logical_zones + 2 <= geometry.max_active,
        errc::resource,
        "pool group lacks active-zone reserves for replacement"
    );
}
} // namespace tau::shora::lab
