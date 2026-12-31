#pragma once
#include <tau/shora/device/file_zoned.hpp>
#include <tau/shora/device/member_timing.hpp>

namespace tau::shora
{
// Linux host-managed block-device adapter. Bootstrap and metadata occupy a
// conventional prefix; the data view contains full sequential-required zones.
// Formatting refuses any nonzero conventional bytes or nonempty data zones.
//
// Each band's submitted write pointer (RFC 0023 7.2) is trusted after a successful zone report and
// advanced by every accepted write, synchronous or submitted through direct_access; an error
// invalidates it. Writes check it instead of reporting the zone each time.
class linux_zoned_device final
    : public zoned_device
    , public direct_access
    , public member_io_source
{
public:
    static std::shared_ptr<linux_zoned_device> create_empty(const std::string& path);
    static std::shared_ptr<linux_zoned_device> open(const std::string& path, bool writable = false);

    std::shared_ptr<storage_device> metadata() const
    {
        return metadata_;
    }

    // Optional per-member counters shared by the metadata and data views.
    member_io_timing& io_timing() const noexcept override;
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

    std::size_t queued_write_bytes() const noexcept override
    {
        return 16_MiB;
    }

    bool write_enabled() const override;
    byte_buffer read(std::uint64_t offset, std::size_t count) const override;
    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    void write_durable(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    void write_run(std::uint64_t offset, std::span<const std::uint8_t> bytes, bool durable) override;
    void verify_run(std::uint64_t offset, std::span<const std::uint8_t> expected) const override;
    void flush() override;
    std::vector<physical_zone> report_zones() const override;
    physical_zone report_zone(std::uint32_t index) const override;
    std::map<std::uint32_t, physical_zone> nonempty_zones() const override;
    void merge_inventory(std::span<reclaim_observation> bands, std::uint16_t bit) const override;
    void manage_zone(std::uint32_t index, zone_op operation) override;

    std::uint32_t physical_block_size() const override;
    int descriptor() const override;
    std::uint32_t alignment() const override;
    std::uint32_t write_band(std::uint64_t offset) const override;
    std::uint64_t begin_read(std::uint64_t offset, std::size_t length) const override;
    std::uint64_t begin_write(std::uint64_t offset, std::size_t length) override;
    void end_write(std::uint64_t offset, bool ok) noexcept override;
    std::uint64_t begin_flush() override;
    void end_flush(std::uint64_t token, bool ok) noexcept override;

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
