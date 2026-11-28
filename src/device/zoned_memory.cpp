#include <tau/shora/device/zoned_device.hpp>
#include <algorithm>

namespace tau::shora {
namespace {
constexpr std::size_t member_transfer = 2 * 1024 * 1024;
template<class F>
void for_member_chunks(std::uint64_t address, std::span<const std::uint8_t> bytes, F action) {
    while (!bytes.empty()) {
        const auto chunk = bytes.first(std::min(bytes.size(), member_transfer));
        action(address, chunk);
        bytes = bytes.subspan(chunk.size());
        address += chunk.size();
    }
}
}
void ZonedDevice::write_run(std::uint64_t offset, std::span<const std::uint8_t> bytes, bool durable) {
    for_member_chunks(offset, bytes, [&](auto at, auto chunk) {
        if (durable) write_durable(at, chunk);
        else write(at, chunk);
    });
}
void ZonedDevice::verify_run(std::uint64_t offset, std::span<const std::uint8_t> expected) const {
    for_member_chunks(offset, expected, [&](auto at, auto chunk) {
        require(std::ranges::equal(read(at, chunk.size()), chunk), Errc::corrupt, "native stripe failed readback verification");
    });
}
PhysicalZone ZonedDevice::report_zone(std::uint32_t index) const {
    auto all = report_zones();
    require(index < all.size(), Errc::bounds, "physical zone index out of bounds");
    return all[index];
}
std::map<std::uint32_t, PhysicalZone> ZonedDevice::nonempty_zones() const {
    auto all = report_zones();
    std::map<std::uint32_t, PhysicalZone> result;
    for (std::size_t i = 0; i < all.size(); ++i)
        if (all[i].state != ZoneState::empty || all[i].wp) result.emplace(i, all[i]);
    return result;
}
void PhysicalGeometry::validate() const {
    require(block_size == 512 || block_size == 4096, Errc::invalid, "unsupported physical sector size");
    require(zone_blocks && capacity_blocks && capacity_blocks <= zone_blocks &&
            (zone_blocks & (zone_blocks - 1)) == 0, Errc::invalid, "invalid physical zone geometry");
    require(checked_mul(zone_blocks, block_size) <= (1ULL << 40), Errc::bounds, "physical zone too large");
    require(!max_open || !max_active || max_open <= max_active, Errc::invalid, "invalid physical zone resource limits");
}
ZonedMedia::ZonedMedia(std::string id, PhysicalGeometry g, std::uint32_t count) : geometry(g) {
    g.validate(); require(count > 0, Errc::invalid, "physical device has no zones");
    auto bytes = checked_mul(checked_mul(g.zone_blocks, g.block_size), count);
    require(bytes <= 256ULL * 1024 * 1024, Errc::bounds, "memory zoned device exceeds simulator limit");
    data = std::make_shared<Media>(std::move(id), static_cast<std::size_t>(bytes)); zones.resize(count);
}
ZonedMedia::ZonedMedia(const ZonedMedia& other)
    : data(std::make_shared<Media>(*other.data)), geometry(other.geometry), zones(other.zones) {}
MemoryZonedDevice::MemoryZonedDevice(std::shared_ptr<ZonedMedia> media, std::shared_ptr<Scheduler> scheduler)
    : media_(std::move(media)), scheduler_(std::move(scheduler)), data_(media_ ? media_->data : nullptr, scheduler_) {
    require(media_ && media_->data && scheduler_, Errc::invalid, "missing physical media or scheduler");
}
const std::string& MemoryZonedDevice::identity() const { return data_.identity(); }
std::uint64_t MemoryZonedDevice::size() const { return data_.size(); }
const PhysicalGeometry& MemoryZonedDevice::geometry() const { return media_->geometry; }
void MemoryZonedDevice::check_online() const { require(media_->data->online, Errc::unavailable, "physical device offline"); }
Bytes MemoryZonedDevice::read(std::uint64_t offset, std::size_t length) const {
    // Deliberately retain stale bytes after reset. Logical zeroing belongs to
    // the array's generation/valid-range metadata, never a raw-device promise.
    return data_.read(offset, length);
}
std::vector<PhysicalZone> MemoryZonedDevice::report_zones() const { check_online(); return media_->zones; }
void MemoryZonedDevice::check_limits(std::uint32_t zone, PhysicalZone next) const {
    std::size_t opened = 0, active = 0;
    for (std::size_t i = 0; i < media_->zones.size(); ++i) {
        auto state = i == zone ? next.state : media_->zones[i].state;
        opened += state == ZoneState::implicit_open || state == ZoneState::explicit_open;
        active += state == ZoneState::implicit_open || state == ZoneState::explicit_open || state == ZoneState::closed;
    }
    const auto& g = geometry();
    require(!g.max_open || opened <= g.max_open, Errc::resource, "physical open zone limit");
    require(!g.max_active || active <= g.max_active, Errc::resource, "physical active zone limit");
}
void MemoryZonedDevice::publish_pointer(std::uint32_t zone, PhysicalZone next, const char* operation) {
    auto fault = scheduler_->next(identity() + ":" + operation);
    if (fault) {
        if (fault->fault == Fault::crash_before || fault->fault == Fault::dropped) throw PowerCut();
        if (fault->fault == Fault::io_error) throw Error(Errc::io, "injected physical zone command error");
        if (fault->fault == Fault::torn) {
            const auto& before = media_->zones[zone];
            if (next.wp > before.wp) {
                auto blocks = fault->tear_bytes / geometry().block_size;
                auto partial = std::min(next.wp - before.wp, checked_mul(blocks, geometry().block_size));
                next.wp = before.wp + partial;
                if (next.wp < checked_mul(geometry().capacity_blocks, geometry().block_size))
                    next.state = next.wp ? ZoneState::closed : ZoneState::empty;
                media_->zones[zone] = next;
            }
            // Reset/close/open commands may remain at their old state on power loss.
            throw PowerCut();
        }
    }
    media_->zones[zone] = next;
    if (fault && fault->fault == Fault::crash_after) throw PowerCut();
}
void MemoryZonedDevice::write(std::uint64_t offset, std::span<const std::uint8_t> bytes) {
    check_online(); const auto& g = geometry(); auto zone_bytes = checked_mul(g.zone_blocks, g.block_size);
    require(!bytes.empty() && offset % g.block_size == 0 && bytes.size() % g.block_size == 0,
            Errc::invalid, "unaligned/empty physical write");
    require(offset < size() && bytes.size() <= size() - offset, Errc::bounds, "physical write out of bounds");
    auto index = static_cast<std::uint32_t>(offset / zone_bytes); auto relative = offset % zone_bytes;
    auto next = media_->zones[index]; auto capacity = checked_mul(g.capacity_blocks, g.block_size);
    require(next.state != ZoneState::full && relative == next.wp, Errc::invalid, "physical write pointer mismatch");
    require(relative <= capacity && bytes.size() <= capacity - relative, Errc::bounds, "physical write exceeds zone capacity");
    next.wp += bytes.size();
    next.state = next.wp == capacity ? ZoneState::full :
                 next.state == ZoneState::explicit_open ? ZoneState::explicit_open : ZoneState::implicit_open;
    check_limits(index, next); publish_pointer(index, next, "advance-wp");
    data_.write(offset, bytes);
}
void MemoryZonedDevice::manage_zone(std::uint32_t index, ZoneOp operation) {
    check_online(); require(index < media_->zones.size(), Errc::bounds, "physical zone index out of bounds");
    auto next = media_->zones[index];
    switch (operation) {
        case ZoneOp::open:
            require(next.state != ZoneState::full, Errc::invalid, "cannot open a full physical zone");
            next.state = ZoneState::explicit_open; break;
        case ZoneOp::close:
            if (next.state == ZoneState::implicit_open || next.state == ZoneState::explicit_open)
                next.state = next.wp ? ZoneState::closed : ZoneState::empty;
            break;
        case ZoneOp::finish:
            next.wp = checked_mul(geometry().capacity_blocks, geometry().block_size); next.state = ZoneState::full; break;
        case ZoneOp::reset:
            next = {}; break;
        default: throw Error(Errc::unsupported, "unsupported physical zone operation");
    }
    check_limits(index, next);
    // Drain cached writes before commands that can retire or reuse their zone.
    // This barrier is faultable independently of the physical zone command.
    if (operation == ZoneOp::finish || operation == ZoneOp::reset) data_.flush();
    publish_pointer(index, next, "zone-management");
}
void MemoryZonedDevice::flush() { check_online(); data_.flush(); }
void MemoryZonedDevice::power_cut() { data_.power_cut(); }
void MemoryZonedDevice::persist_pending(std::size_t index, std::size_t prefix) { data_.persist_pending(index, prefix); }
}
