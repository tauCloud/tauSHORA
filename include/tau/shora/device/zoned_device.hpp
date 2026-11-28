#pragma once
#include <tau/shora/device/device.hpp>
#include <map>

namespace tau::shora {
// Physical offsets and write pointers use bytes. A physical reset does not
// promise zero-filled media, and a reported pointer does not prove data durability.
struct PhysicalZone {
    std::uint64_t wp = 0; // Relative to this zone's start.
    ZoneState state = ZoneState::empty;
};
struct PhysicalGeometry {
    std::uint32_t block_size = 512;
    std::uint64_t zone_blocks = 128;
    std::uint64_t capacity_blocks = 120;
    std::uint32_t max_open = 4;
    std::uint32_t max_active = 8;
    void validate() const;
};
class ZonedDevice : public Device {
public:
    // Contiguous member data for one zone. Verification precedes publication
    // of the new array root, including when a barrier is shared with metadata.
    virtual void write_run(std::uint64_t offset, std::span<const std::uint8_t> bytes, bool durable);
    virtual void verify_run(std::uint64_t offset, std::span<const std::uint8_t> expected) const;
    virtual const PhysicalGeometry& geometry() const = 0;
    virtual std::vector<PhysicalZone> report_zones() const = 0;
    virtual PhysicalZone report_zone(std::uint32_t index) const;
    // Physical zones requiring ownership/resource reconciliation, indexed by band.
    virtual std::map<std::uint32_t, PhysicalZone> nonempty_zones() const;
    virtual void manage_zone(std::uint32_t zone, ZoneOp operation) = 0;
};
struct ZonedMedia {
    std::shared_ptr<Media> data;
    PhysicalGeometry geometry;
    std::vector<PhysicalZone> zones;
    ZonedMedia(std::string identity, PhysicalGeometry geometry, std::uint32_t zones);
    ZonedMedia(const ZonedMedia& other);
};
// Separate durable device write pointers from cached data writes. Pointer
// persistence is an independently faultable event before each data command.
class MemoryZonedDevice final : public ZonedDevice {
public:
    MemoryZonedDevice(std::shared_ptr<ZonedMedia> media, std::shared_ptr<Scheduler> scheduler);
    const std::string& identity() const override;
    std::uint64_t size() const override;
    Bytes read(std::uint64_t offset, std::size_t length) const override;
    void write(std::uint64_t offset, std::span<const std::uint8_t> data) override;
    void flush() override;
    const PhysicalGeometry& geometry() const override;
    std::vector<PhysicalZone> report_zones() const override;
    void manage_zone(std::uint32_t zone, ZoneOp operation) override;
    void power_cut();
    void persist_pending(std::size_t index, std::size_t prefix = SIZE_MAX);
private:
    std::shared_ptr<ZonedMedia> media_;
    std::shared_ptr<Scheduler> scheduler_;
    MemoryDevice data_;
    void check_online() const;
    void publish_pointer(std::uint32_t zone, PhysicalZone next, const char* operation);
    void check_limits(std::uint32_t zone, PhysicalZone next) const;
};
}
