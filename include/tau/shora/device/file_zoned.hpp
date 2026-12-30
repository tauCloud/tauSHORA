#pragma once
#include <tau/shora/device/file_device.hpp>
#include <tau/shora/device/zoned_device.hpp>

#include <atomic>
#include <chrono>
#include <mutex>

namespace tau::shora
{
struct file_writeback_options
{
    bool early = false;
    bool probe = false; // active diagnostic only
};

// Persistent, regular-file-backed physical-zone emulator. One file contains
// member identity, conventional metadata/log space, pointer journals and data.
// Writes buffer pointer records until flush. Explicit open and close are
// volatile. Reset and finish are durable on completion.
class file_zoned_device final : public zoned_device
{
public:
    static std::shared_ptr<file_zoned_device> create(
        const std::string& path,
        physical_geometry geometry,
        std::uint32_t count,
        std::uint64_t metadata_bytes = 64_MiB
    );
    static std::shared_ptr<file_zoned_device> open(
        const std::string& path,
        bool writable = false,
        bool scheduled = false,
        bool merge = false,
        file_writeback_options writeback = {}
    );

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

    // Payload reads use pread on the open file with immutable bounds.
    bool concurrent_reads() const override
    {
        return true;
    }

    bool concurrent_reset() const noexcept override
    {
        return true;
    }

    bool write_enabled() const override
    {
        return file_->write_enabled() && !poisoned_;
    }

    struct write_sample
    {
        using clock = std::chrono::steady_clock;
        clock::time_point begin, locked, published, written;
    };

    // Set before sharing. Runs after a successful payload write, outside
    // the pointer lock, on the issuing thread. Do not throw or reenter.
    void observe_writes(std::function<void(const write_sample&)> sink)
    {
        observe_ = std::move(sink);
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const override;
    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    void flush() override;
    void measure_flush(flush_sample& sample) override;

    file_device::writeback_stats writeback_counters() const
    {
        return file_->writeback_counters();
    }

    std::vector<physical_zone> report_zones() const override;
    void manage_zone(std::uint32_t index, zone_op operation) override;

    void reset_zones(std::span<const std::uint32_t> zones) override;

    const void* flush_domain() const override
    {
        return file_.get();
    }

    std::uint64_t range_writes() const
    {
        return file_->range_writes();
    }

    std::uint64_t merged_flushes() const
    {
        return file_->merged_flushes();
    }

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
        std::uint64_t metadata_bytes,
        bool scheduled = false,
        bool merge = false
    );
    std::shared_ptr<file_device> file_;
    std::shared_ptr<storage_device> metadata_;
    physical_geometry geometry_;
    bool merge_;
    bool probe_ = false;
    std::function<void(const write_sample&)> observe_;
    void flush_impl(flush_sample* sample);
    // Guards the zone pointers, their versions and flush marks: a member's writes, zone commands and
    // reports may come from several threads (the array's queues, its commit thread, a foreground reclaim).
    // A leaf, held only for those fields and a pointer record's small write, never across data writes or
    // fsyncs.
    mutable std::mutex mutex_;
    std::vector<physical_zone> zones_;
    std::vector<std::uint64_t> versions_;
    // Flush mark taken after each zone's newest pointer record, until a flush covers it.
    std::vector<std::optional<std::uint64_t>> unflushed_;
    std::uint64_t records_offset_, data_offset_;
    std::atomic<bool> poisoned_{false};
    void check_limits(std::uint32_t index, physical_zone next) const;
    // Writes the zone's next pointer record and installs it; returns its version. `mutex_` is held; the
    // record becomes durable with the next flush.
    std::uint64_t publish(std::uint32_t index, physical_zone next);
    byte_buffer pointer_record(std::uint32_t index, physical_zone next, std::uint64_t version) const;
    void load_pointers();
};

struct zoned_file_set
{
    std::vector<std::shared_ptr<storage_device>> metadata;
    std::vector<std::shared_ptr<zoned_device>> data;
};

zoned_file_set open_zoned_files(
    std::span<const std::string> paths,
    bool writable = false,
    bool scheduled = false,
    bool merge = false,
    file_writeback_options writeback = {}
);
} // namespace tau::shora
