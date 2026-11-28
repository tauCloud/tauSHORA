#pragma once
#include <tau/shora/device/file_device.hpp>
#include <tau/shora/device/zoned_device.hpp>

namespace tau::shora {
// Persistent, regular-file-backed physical-zone emulator. One file contains
// member identity, conventional metadata/log space, pointer journals and data.
class FileZonedDevice final : public ZonedDevice {
public:
    static std::shared_ptr<FileZonedDevice> create(const std::string& path, PhysicalGeometry geometry,
                                                 std::uint32_t zones, std::uint64_t metadata_bytes = 64ULL * 1024 * 1024);
    static std::shared_ptr<FileZonedDevice> open(const std::string& path, bool writable = false);
    std::shared_ptr<Device> metadata() const { return metadata_; }
    const std::string& identity() const override { return file_->identity(); }
    std::uint64_t size() const override;
    const PhysicalGeometry& geometry() const override { return geometry_; }
    bool write_enabled() const override { return file_->write_enabled() && !poisoned_; }
    Bytes read(std::uint64_t offset, std::size_t length) const override;
    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    void flush() override;
    std::vector<PhysicalZone> report_zones() const override;
    void manage_zone(std::uint32_t zone, ZoneOp operation) override;
private:
    FileZonedDevice(std::shared_ptr<FileDevice> file, PhysicalGeometry geometry,
                    std::uint32_t count, std::uint64_t metadata_bytes);
    std::shared_ptr<FileDevice> file_;
    std::shared_ptr<Device> metadata_;
    PhysicalGeometry geometry_;
    std::vector<PhysicalZone> zones_;
    std::vector<std::uint64_t> versions_;
    std::uint64_t records_offset_, data_offset_;
    bool poisoned_ = false;
    void check_limits(std::uint32_t zone, PhysicalZone next) const;
    void publish(std::uint32_t zone, PhysicalZone next);
    Bytes pointer_record(std::uint32_t zone, PhysicalZone next, std::uint64_t version) const;
    void load_pointers();
};
struct ZonedFileSet {
    std::vector<std::shared_ptr<Device>> metadata;
    std::vector<std::shared_ptr<ZonedDevice>> data;
};
ZonedFileSet open_zoned_files(std::span<const std::string> paths, bool writable = false);
}
