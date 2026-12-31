#pragma once
#include <tau/shora/device/zoned_device.hpp>

#include <chrono>
#include <mutex>
#include <optional>

namespace tau::shora
{
// Parameters of the RFC 0023 10.4 disk model. Times are in nanoseconds.
struct timing_parameters
{
    std::uint64_t transfer_bytes_per_second = 240 * 1_MiB;
    std::uint64_t seek_ns = 8'000'000;     // CMR<->SMR switch or non-sequential access
    std::uint64_t rotation_ns = 4'200'000; // FUA write, or flush with dirty data
    std::uint64_t command_ns = 100'000;    // every command
    // Optional short seek including settling and rotational latency. Forward
    // data reads can instead stream across the gap. Zero keeps the fixed seek.
    std::uint64_t forward_read_ns = 0;
    // Additional service for zone management, e.g. one rotation on CLOSE.
    std::uint64_t zone_management_ns = 0;
    // Advertise larger single-zone commands on adapters like Linux.
    std::size_t queued_write_bytes = member_transfer;
    // For threaded latency tests, sleep for actual service time on each
    // disk, charge clean flushes too and allow independent member I/O.
    // Requires thread-safe backing devices. Measure elapsed wall time.
    bool realtime = false;
    // Explicit flush cost. Zero uses the FUA rotation cost.
    std::uint64_t flush_ns = 0;
};

// Command counts of one member disk, counted once the forwarded call succeeds.
// For a given adapter transfer limit, only seeks and busy_ns depend on
// the timing model.
struct member_io_counters
{
    std::uint64_t commands = 0; // drive commands, hidden zone reports included
    std::uint64_t reads = 0, read_bytes = 0;
    // Data reads excluding verification of recent member writes.
    std::uint64_t data_reads = 0, data_read_seeks = 0, data_read_ns = 0;
    std::uint64_t metadata_writes = 0, metadata_write_bytes = 0; // CMR view, FUA included
    std::uint64_t data_writes = 0, data_write_bytes = 0;         // SMR view, FUA included
    std::uint64_t fua_writes = 0;
    std::uint64_t flushes = 0, dirty_flushes = 0;
    std::uint64_t zone_commands = 0;
    // Zone report calls the engine makes (report_zones, report_zone, nonempty_zones, merge_inventory).
    std::uint64_t engine_zone_report_calls = 0;
    // Zone reports the Linux adapter would send to the drive: one per report_zones,
    // report_zone and write_run, none per inventory query, two per manage_zone.
    std::uint64_t drive_zone_reports = 0;
    // Seeks of reads that read back one of the disk's last few writes, and all others.
    std::uint64_t readback_seeks = 0, other_seeks = 0;
    std::uint64_t busy_ns = 0;

    member_io_counters& operator+=(const member_io_counters& other);
    member_io_counters operator-(const member_io_counters& other) const;
};

// A deterministic virtual clock per member disk (RFC 0023 10.4). It is a model for
// trends and relative comparisons, not a measurement: it ignores drive caches,
// firmware and the HBA, and is calibrated only against a single disk's 231 MiB/s.
//
// Commands on one disk run one at a time. In the default virtual mode
// the host issues commands in program order
// and overlaps commands on different members: commands with increasing member
// indices form one phase that starts together, as member_phase runs them on
// independent members. A command for a lower member index than the previous one
// starts a new phase, after every issued command has completed, and sync() waits
// for everything. Timed devices report no independent member I/O, so the engine
// issues every command from one thread and the model is deterministic.
//
// Known biases (benchmarks/README.md): serial member loops outside member_phase are
// modelled as parallel (optimistic), and every read-after-write readback pays a full
// seek (pessimistic). Only the exact counters support before/after claims.
class timing_model
{
public:
    enum class region : std::uint8_t
    {
        metadata, // conventional (CMR) view
        data      // sequential-write-required (SMR) view
    };
    enum class command : std::uint8_t
    {
        read,
        write,
        write_fua,
        flush,
        zone_management,
        zone_report
    };

    explicit timing_model(std::uint32_t members, timing_parameters parameters = {});

    // Accounts one drive command and advances the member's clock.
    void issue(
        std::uint32_t member,
        command kind,
        region where = region::metadata,
        std::uint64_t offset = 0,
        std::uint64_t bytes = 0
    );
    // Counts one engine zone report call; costs nothing by itself.
    void count_engine_report(std::uint32_t member);
    // The host waits for every issued command. Returns the virtual time afterwards.
    std::uint64_t sync();
    // Queued mode (S1-12a), for a host that keeps several requests in flight: a command starts once the
    // host has issued it and its disk has finished the commands issued before it; the host waits only for
    // reads and zone reports, whose results it needs, and in wait_until() and sync(). Off: the phases
    // above, for a host that waits for each request.
    void set_queued(bool queued);
    // The host's current virtual time, and when every command issued so far has completed.
    std::uint64_t now() const;
    std::uint64_t horizon() const;
    // The host waits until virtual time `ns` (a request it waits for completes then).
    void wait_until(std::uint64_t ns);
    std::vector<member_io_counters> counters() const;
    member_io_counters totals() const;
    // Token shared by both views of one member: a flush on either drains both.
    const void* flush_domain(std::uint32_t member) const;

    std::uint32_t members() const
    {
        return static_cast<std::uint32_t>(disks_.size());
    }

    const timing_parameters& parameters() const
    {
        return parameters_;
    }

private:
    struct extent
    {
        region where = region::metadata;
        std::uint64_t begin = 0, end = 0;
    };

    // Writes remembered per disk to classify readback seeks.
    static constexpr std::size_t remembered_writes = 64;

    struct disk
    {
        std::uint64_t free_at = 0;
        std::chrono::steady_clock::time_point available{};
        region head_region = region::metadata;
        std::uint64_t head = 0;
        bool dirty = false;
        std::vector<extent> recent; // ring of the last remembered_writes writes
        std::size_t next_recent = 0;
        member_io_counters counters;
        bool reads_back(region where, std::uint64_t offset, std::uint64_t bytes) const;
    };

    mutable std::mutex mutex_;
    timing_parameters parameters_;
    std::vector<disk> disks_;
    std::uint64_t issue_at_ = 0, horizon_ = 0;
    std::optional<std::uint32_t> last_member_;
    bool queued_ = false;
    std::uint64_t transfer_ns(std::uint64_t bytes) const;
};

// The two simulated views of one member disk that the timed devices forward to.
struct timed_member_views
{
    std::shared_ptr<storage_device> metadata;
    std::shared_ptr<zoned_device> data;
};

// CMR view of a timed member. It forwards every operation and accounts it in the model.
class timed_device final : public storage_device
{
public:
    timed_device(std::shared_ptr<timing_model> model, std::uint32_t member, std::shared_ptr<timed_member_views> views);
    const std::string& identity() const override;
    std::uint64_t size() const override;
    byte_buffer read(std::uint64_t offset, std::size_t length) const override;
    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    void write_durable(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    void write_fua(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    void flush() override;
    const void* flush_domain() const override;
    bool write_enabled() const override;

    bool independent_member_io() const override
    {
        return model_->parameters().realtime;
    }

private:
    std::shared_ptr<timing_model> model_;
    std::uint32_t member_;
    std::shared_ptr<timed_member_views> views_;
};

// SMR view of a timed member. Like the Linux adapter, a run is one write command (plus
// a flush when durable) and a verification is one read, whatever their size.
class timed_zoned_device final : public zoned_device
{
public:
    timed_zoned_device(
        std::shared_ptr<timing_model> model,
        std::uint32_t member,
        std::shared_ptr<timed_member_views> views
    );
    const std::string& identity() const override;
    std::uint64_t size() const override;
    byte_buffer read(std::uint64_t offset, std::size_t length) const override;
    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    void write_durable(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    void write_fua(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    void flush() override;
    const void* flush_domain() const override;
    bool write_enabled() const override;

    bool independent_member_io() const override
    {
        return model_->parameters().realtime;
    }

    const physical_geometry& geometry() const override;

    std::size_t queued_write_bytes() const noexcept override
    {
        return model_->parameters().queued_write_bytes;
    }

    void write_run(std::uint64_t offset, std::span<const std::uint8_t> bytes, bool durable) override;
    void verify_run(std::uint64_t offset, std::span<const std::uint8_t> expected) const override;
    std::vector<physical_zone> report_zones() const override;
    physical_zone report_zone(std::uint32_t index) const override;
    std::map<std::uint32_t, physical_zone> nonempty_zones() const override;
    void merge_inventory(std::span<reclaim_observation> bands, std::uint16_t bit) const override;
    void manage_zone(std::uint32_t zone, zone_op operation) override;

private:
    std::shared_ptr<timing_model> model_;
    std::uint32_t member_;
    std::shared_ptr<timed_member_views> views_;
};

struct timed_member
{
    std::shared_ptr<timed_device> metadata;
    std::shared_ptr<timed_zoned_device> data;
};

// Wraps both views of member `member`; they share one clock, head and flush domain.
timed_member make_timed_member(
    std::shared_ptr<timing_model> model,
    std::uint32_t member,
    std::shared_ptr<storage_device> metadata,
    std::shared_ptr<zoned_device> data
);
} // namespace tau::shora
