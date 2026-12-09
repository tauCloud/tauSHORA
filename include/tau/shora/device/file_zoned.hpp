#pragma once
#include <tau/shora/device/file_device.hpp>
#include <tau/shora/device/zoned_device.hpp>

namespace tau::shora
{
// Persistent, regular-file-backed physical-zone emulator. One file contains
// member identity, conventional metadata/log space, pointer journals and data.
// Writes and explicit open/close issue no fsync: their pointer records become
// durable with the next flush. Reset and finish are durable on completion.
class file_zoned_device final : public zoned_device
{
public:
    static std::shared_ptr<file_zoned_device> create(
        const std::string& path,
        physical_geometry geometry,
        std::uint32_t count,
        std::uint64_t metadata_bytes = 64_MiB
    );
    static std::shared_ptr<file_zoned_device> open(const std::string& path, bool writable = false);

    std::shared_ptr<storage_device> metadata() const
    {
        return metadata_;
    }

    const std::string& identity() const override
    {
        return file_->identity();
    }

    std::uint64_t size() const override;

    const physical_geometry& geometry() const override
    {
        return geometry_;
    }

    bool write_enabled() const override
    {
        return file_->write_enabled() && !poisoned_;
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const override;
    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    void flush() override;
    std::vector<physical_zone> report_zones() const override;
    void manage_zone(std::uint32_t index, zone_op operation) override;

    // Completed fsyncs on the backing file, data and metadata views included.
    std::uint64_t flush_count() const
    {
        return file_->flush_count();
    }

private:
    file_zoned_device(
        std::shared_ptr<file_device> file,
        physical_geometry geometry,
        std::uint32_t count,
        std::uint64_t metadata_bytes
    );
    std::shared_ptr<file_device> file_;
    std::shared_ptr<storage_device> metadata_;
    physical_geometry geometry_;
    std::vector<physical_zone> zones_;
    std::vector<std::uint64_t> versions_;
    // Flush mark taken after each zone's newest pointer record, until a flush covers it.
    std::vector<std::optional<std::uint64_t>> unflushed_;
    std::uint64_t records_offset_, data_offset_;
    bool poisoned_ = false;
    void check_limits(std::uint32_t index, physical_zone next) const;
    void publish(std::uint32_t index, physical_zone next, bool durable);
    byte_buffer pointer_record(std::uint32_t index, physical_zone next, std::uint64_t version) const;
    void load_pointers();
};

struct zoned_file_set
{
    std::vector<std::shared_ptr<storage_device>> metadata;
    std::vector<std::shared_ptr<zoned_device>> data;
};

zoned_file_set open_zoned_files(std::span<const std::string> paths, bool writable = false);
} // namespace tau::shora
