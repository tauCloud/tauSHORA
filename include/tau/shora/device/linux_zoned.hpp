#pragma once
#include <tau/shora/device/file_zoned.hpp>

namespace tau::shora
{
// Linux host-managed block-device adapter. Bootstrap and metadata occupy a
// conventional prefix; the data view contains full sequential-required zones.
// Formatting refuses any nonzero conventional bytes or nonempty data zones.
class linux_zoned_device final : public zoned_device
{
public:
    static std::shared_ptr<linux_zoned_device> create_empty(const std::string& path);
    static std::shared_ptr<linux_zoned_device> open(const std::string& path, bool writable = false);

    std::shared_ptr<storage_device> metadata() const
    {
        return metadata_;
    }

    const std::string& identity() const override;
    std::uint64_t size() const override;
    const physical_geometry& geometry() const override;

    const void* flush_domain() const override
    {
        return state_.get();
    }

    bool concurrent_reads() const override
    {
        return true;
    }

    bool independent_member_io() const override
    {
        return true;
    }

    bool write_enabled() const override;
    byte_buffer read(std::uint64_t offset, std::size_t length) const override;
    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    void write_durable(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    void write_run(std::uint64_t offset, std::span<const std::uint8_t> bytes, bool durable) override;
    void verify_run(std::uint64_t offset, std::span<const std::uint8_t> expected) const override;
    void flush() override;
    std::vector<physical_zone> report_zones() const override;
    physical_zone report_zone(std::uint32_t index) const override;
    std::map<std::uint32_t, physical_zone> nonempty_zones() const override;
    void manage_zone(std::uint32_t zone, zone_op operation) override;

private:
    struct state_data;
    class metadata_impl;
    explicit linux_zoned_device(std::shared_ptr<state_data> state);
    std::shared_ptr<state_data> state_;
    std::shared_ptr<storage_device> metadata_;
};

// Members may be labelled regular-file emulators or labelled Linux block devices.
// Each concrete adapter revalidates the opened descriptor after path dispatch.
zoned_file_set open_zoned_members(std::span<const std::string> paths, bool writable = false);
} // namespace tau::shora
