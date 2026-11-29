#include <tau/shora/device/device.hpp>

namespace tau::shora
{
void device_geometry::validate() const
{
    require(block_size == 512 || block_size == 4096, errc::invalid, "unsupported block size");
    require(zone_blocks && capacity_blocks && capacity_blocks <= zone_blocks, errc::invalid, "invalid zone capacity");
    require((zone_blocks & (zone_blocks - 1)) == 0, errc::invalid, "zone length must be a power of two");
    require(checked_mul(capacity_blocks, block_size) <= 1_MiB, errc::resource, "experimental zone size limit");
    require(max_open && max_active >= max_open, errc::invalid, "invalid zone resource limits");
}

void zone_write(zone_descriptor& z, const device_geometry& g, std::uint64_t block, std::span<const std::uint8_t> data)
{
    require(!data.empty() && data.size() % g.block_size == 0, errc::invalid, "unaligned or empty write");
    require(
        z.state != zone_state::full && block == z.wp,
        errc::invalid,
        "write must start at the committed write pointer"
    );
    auto n = data.size() / g.block_size;
    require(block <= g.capacity_blocks && n <= g.capacity_blocks - block, errc::bounds, "write exceeds zone capacity");
    z.data.insert(z.data.end(), data.begin(), data.end());
    z.wp += n;
    if (z.wp == g.capacity_blocks)
    {
        z.state = zone_state::full;
    }
    else if (z.state != zone_state::explicit_open)
    {
        z.state = zone_state::implicit_open;
    }
}

void zone_manage(zone_descriptor& z, const device_geometry& g, zone_op op)
{
    switch (op)
    {
        case zone_op::reset:
            z.generation = checked_add(z.generation, 1);
            z.wp = 0;
            z.state = zone_state::empty;
            z.data.clear();
            break;
        case zone_op::finish:
            z.wp = g.capacity_blocks;
            z.state = zone_state::full;
            break;
        case zone_op::open:
            require(z.state != zone_state::full, errc::invalid, "cannot open a full zone");
            z.state = zone_state::explicit_open;
            break;
        case zone_op::close:
            if (z.state == zone_state::implicit_open || z.state == zone_state::explicit_open)
            {
                z.state = z.data.empty() ? zone_state::empty : zone_state::closed;
            }
            break;
    }
}

void check_zone_limits(std::span<const zone_descriptor> zones, const device_geometry& g)
{
    std::size_t open = 0;
    std::size_t active = 0;
    for (const auto& z : zones)
    {
        open += z.state == zone_state::implicit_open || z.state == zone_state::explicit_open;
        active += z.state != zone_state::empty && z.state != zone_state::full;
    }
    require(open <= g.max_open && active <= g.max_active, errc::resource, "zone resource limit exceeded");
}
} // namespace tau::shora
