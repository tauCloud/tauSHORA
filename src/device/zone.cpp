#include <tau/shora/device/device.hpp>

namespace tau::shora {
void Geometry::validate() const {
    require(block_size == 512 || block_size == 4096, Errc::invalid, "unsupported block size");
    require(zone_blocks && capacity_blocks && capacity_blocks <= zone_blocks, Errc::invalid, "invalid zone capacity");
    require((zone_blocks & (zone_blocks - 1)) == 0, Errc::invalid, "zone length must be a power of two");
    require(checked_mul(capacity_blocks, block_size) <= 1024 * 1024, Errc::resource, "experimental zone size limit");
    require(max_open && max_active >= max_open, Errc::invalid, "invalid zone resource limits");
}
void zone_write(Zone& z, const Geometry& g, std::uint64_t block, std::span<const std::uint8_t> data) {
    require(!data.empty() && data.size() % g.block_size == 0, Errc::invalid, "unaligned or empty write");
    require(z.state != ZoneState::full && block == z.wp, Errc::invalid, "write must start at the committed write pointer");
    auto n = data.size() / g.block_size;
    require(block <= g.capacity_blocks && n <= g.capacity_blocks - block, Errc::bounds, "write exceeds zone capacity");
    z.data.insert(z.data.end(), data.begin(), data.end()); z.wp += n;
    if (z.wp == g.capacity_blocks) z.state = ZoneState::full;
    else if (z.state != ZoneState::explicit_open) z.state = ZoneState::implicit_open;
}
void zone_manage(Zone& z, const Geometry& g, ZoneOp op) {
    switch (op) {
    case ZoneOp::reset:
        z.generation = checked_add(z.generation, 1); z.wp = 0; z.state = ZoneState::empty; z.data.clear(); break;
    case ZoneOp::finish: z.wp = g.capacity_blocks; z.state = ZoneState::full; break;
    case ZoneOp::open:
        require(z.state != ZoneState::full, Errc::invalid, "cannot open a full zone"); z.state = ZoneState::explicit_open; break;
    case ZoneOp::close:
        if (z.state == ZoneState::implicit_open || z.state == ZoneState::explicit_open)
            z.state = z.data.empty() ? ZoneState::empty : ZoneState::closed;
        break;
    }
}
void check_zone_limits(std::span<const Zone> zones, const Geometry& g) {
    std::size_t open = 0, active = 0;
    for (const auto& z : zones) {
        open += z.state == ZoneState::implicit_open || z.state == ZoneState::explicit_open;
        active += z.state != ZoneState::empty && z.state != ZoneState::full;
    }
    require(open <= g.max_open && active <= g.max_active, Errc::resource, "zone resource limit exceeded");
}
}
