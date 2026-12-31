#include <tau/shora/device/timed_device.hpp>

#include <algorithm>
#include <bit>
#include <thread>

namespace tau::shora
{
member_io_counters& member_io_counters::operator+=(const member_io_counters& other)
{
    commands += other.commands;
    reads += other.reads;
    read_bytes += other.read_bytes;
    data_reads += other.data_reads;
    data_read_seeks += other.data_read_seeks;
    data_read_ns += other.data_read_ns;
    metadata_writes += other.metadata_writes;
    metadata_write_bytes += other.metadata_write_bytes;
    data_writes += other.data_writes;
    data_write_bytes += other.data_write_bytes;
    fua_writes += other.fua_writes;
    flushes += other.flushes;
    dirty_flushes += other.dirty_flushes;
    zone_commands += other.zone_commands;
    engine_zone_report_calls += other.engine_zone_report_calls;
    drive_zone_reports += other.drive_zone_reports;
    readback_seeks += other.readback_seeks;
    other_seeks += other.other_seeks;
    busy_ns += other.busy_ns;
    return *this;
}

member_io_counters member_io_counters::operator-(const member_io_counters& other) const
{
    auto out = *this;
    out.commands -= other.commands;
    out.reads -= other.reads;
    out.read_bytes -= other.read_bytes;
    out.data_reads -= other.data_reads;
    out.data_read_seeks -= other.data_read_seeks;
    out.data_read_ns -= other.data_read_ns;
    out.metadata_writes -= other.metadata_writes;
    out.metadata_write_bytes -= other.metadata_write_bytes;
    out.data_writes -= other.data_writes;
    out.data_write_bytes -= other.data_write_bytes;
    out.fua_writes -= other.fua_writes;
    out.flushes -= other.flushes;
    out.dirty_flushes -= other.dirty_flushes;
    out.zone_commands -= other.zone_commands;
    out.engine_zone_report_calls -= other.engine_zone_report_calls;
    out.drive_zone_reports -= other.drive_zone_reports;
    out.readback_seeks -= other.readback_seeks;
    out.other_seeks -= other.other_seeks;
    out.busy_ns -= other.busy_ns;
    return out;
}

timing_model::timing_model(std::uint32_t members, timing_parameters parameters)
    : parameters_(parameters)
    , disks_(members)
{
    require(members > 0 && members <= 64, errc::bounds, "timing model needs 1 to 64 members");
    require(
        std::has_single_bit(parameters.queued_write_bytes) && parameters.queued_write_bytes >= member_transfer
            && parameters.queued_write_bytes <= max_member_run,
        errc::bounds,
        "invalid queued write size"
    );
    require(parameters.transfer_bytes_per_second > 0, errc::invalid, "timing model needs a transfer rate");
}

bool timing_model::disk::reads_back(region where, std::uint64_t offset, std::uint64_t bytes) const
{
    const auto end = offset + bytes;
    return std::ranges::any_of(
        recent,
        [&](const extent& e) { return e.where == where && e.begin < end && offset < e.end; }
    );
}

std::uint64_t timing_model::transfer_ns(std::uint64_t bytes) const
{
    const auto rate = parameters_.transfer_bytes_per_second;
    return checked_add(checked_mul(bytes, 1'000'000'000ULL), rate - 1) / rate;
}

void timing_model::issue(std::uint32_t member, command kind, region where, std::uint64_t offset, std::uint64_t bytes)
{
    std::unique_lock lock(mutex_);
    require(member < disks_.size(), errc::bounds, "timed member out of range");
    if (!queued_ && last_member_ && member < *last_member_)
    {
        issue_at_ = std::max(issue_at_, horizon_);
    }
    last_member_ = member;
    auto& d = disks_[member];
    auto& c = d.counters;
    auto service = parameters_.command_ns;
    ++c.commands;
    switch (kind)
    {
        case command::read:
        case command::write:
        case command::write_fua:
        {
            const bool readback = kind == command::read && d.reads_back(where, offset, bytes);
            const auto seeks = c.other_seeks;
            if (d.head_region != where || d.head != offset)
            {
                auto delay = parameters_.seek_ns;
                bool seek = true;
                if (parameters_.forward_read_ns && kind == command::read && where == region::data
                    && d.head_region == where && offset > d.head)
                {
                    delay = parameters_.forward_read_ns;
                    // Compare in bytes first. A multi-terabyte gap could overflow transfer_ns.
                    if (offset - d.head <= checked_mul(delay, parameters_.transfer_bytes_per_second) / 1'000'000'000)
                    {
                        delay = transfer_ns(offset - d.head);
                        seek = false;
                    }
                }
                service = checked_add(service, delay);
                if (seek)
                {
                    ++(readback ? c.readback_seeks : c.other_seeks);
                }
            }
            service = checked_add(service, transfer_ns(bytes));
            d.head_region = where;
            d.head = checked_add(offset, bytes);
            if (kind == command::read)
            {
                if (where == region::data && !readback)
                {
                    ++c.data_reads;
                    c.data_read_seeks += c.other_seeks - seeks;
                    c.data_read_ns += service;
                }
                ++c.reads;
                c.read_bytes += bytes;
                break;
            }
            const extent written{where, offset, d.head};
            if (d.recent.size() < remembered_writes)
            {
                d.recent.push_back(written);
            }
            else
            {
                d.recent[d.next_recent] = written;
            }
            d.next_recent = (d.next_recent + 1) % remembered_writes;
            if (where == region::metadata)
            {
                ++c.metadata_writes;
                c.metadata_write_bytes += bytes;
            }
            else
            {
                ++c.data_writes;
                c.data_write_bytes += bytes;
            }
            if (kind == command::write_fua)
            {
                ++c.fua_writes;
                service = checked_add(service, parameters_.rotation_ns);
            }
            else
            {
                d.dirty = true;
            }
            break;
        }
        case command::flush:
            ++c.flushes;
            if (d.dirty || parameters_.realtime || parameters_.flush_ns)
            {
                service = checked_add(service, parameters_.flush_ns ? parameters_.flush_ns : parameters_.rotation_ns);
            }
            if (d.dirty)
            {
                ++c.dirty_flushes;
                d.dirty = false;
            }
            break;
        case command::zone_management:
            ++c.zone_commands;
            service = checked_add(service, parameters_.zone_management_ns);
            break;
        case command::zone_report:
            ++c.drive_zone_reports;
            break;
    }
    if (parameters_.realtime)
    {
        d.available = std::max(d.available, std::chrono::steady_clock::now()) + std::chrono::nanoseconds(service);
        const auto done = d.available;
        c.busy_ns += service;
        lock.unlock();
        std::this_thread::sleep_until(done);
        return;
    }
    const auto start = std::max(issue_at_, d.free_at);
    d.free_at = checked_add(start, service);
    c.busy_ns += service;
    horizon_ = std::max(horizon_, d.free_at);
    if (queued_ && (kind == command::read || kind == command::zone_report))
    {
        issue_at_ = d.free_at; // the host needs the result
    }
}

void timing_model::set_queued(bool queued)
{
    std::scoped_lock lock(mutex_);
    queued_ = queued;
    last_member_.reset();
}

std::uint64_t timing_model::now() const
{
    std::scoped_lock lock(mutex_);
    return issue_at_;
}

std::uint64_t timing_model::horizon() const
{
    std::scoped_lock lock(mutex_);
    return horizon_;
}

void timing_model::wait_until(std::uint64_t ns)
{
    std::scoped_lock lock(mutex_);
    issue_at_ = std::max(issue_at_, ns);
}

std::uint64_t timing_model::sync()
{
    std::scoped_lock lock(mutex_);
    issue_at_ = std::max(issue_at_, horizon_);
    last_member_.reset();
    return issue_at_;
}

void timing_model::count_engine_report(std::uint32_t member)
{
    std::scoped_lock lock(mutex_);
    require(member < disks_.size(), errc::bounds, "timed member out of range");
    ++disks_[member].counters.engine_zone_report_calls;
}

std::vector<member_io_counters> timing_model::counters() const
{
    std::scoped_lock lock(mutex_);
    std::vector<member_io_counters> out;
    out.reserve(disks_.size());
    for (const auto& d : disks_)
    {
        out.push_back(d.counters);
    }
    return out;
}

member_io_counters timing_model::totals() const
{
    member_io_counters out;
    for (const auto& c : counters())
    {
        out += c;
    }
    return out;
}

const void* timing_model::flush_domain(std::uint32_t member) const
{
    require(member < disks_.size(), errc::bounds, "timed member out of range");
    return &disks_[member];
}

namespace
{
using region = timing_model::region;
using command = timing_model::command;

// One accounted flush drains both simulated views of the member.
void flush_views(timing_model& model, std::uint32_t member, timed_member_views& views)
{
    views.metadata->flush();
    views.data->flush();
    model.issue(member, command::flush);
}
} // namespace

timed_device::timed_device(
    std::shared_ptr<timing_model> model,
    std::uint32_t member,
    std::shared_ptr<timed_member_views> views
)
    : model_(std::move(model))
    , member_(member)
    , views_(std::move(views))
{
}

const std::string& timed_device::identity() const
{
    return views_->metadata->identity();
}

std::uint64_t timed_device::size() const
{
    return views_->metadata->size();
}

byte_buffer timed_device::read(std::uint64_t offset, std::size_t length) const
{
    auto bytes = views_->metadata->read(offset, length);
    model_->issue(member_, command::read, region::metadata, offset, length);
    return bytes;
}

void timed_device::write(std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    views_->metadata->write(offset, bytes);
    model_->issue(member_, command::write, region::metadata, offset, bytes.size());
}

void timed_device::write_durable(std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    write(offset, bytes);
    flush();
}

void timed_device::write_fua(std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    views_->metadata->write_fua(offset, bytes);
    model_->issue(member_, command::write_fua, region::metadata, offset, bytes.size());
}

void timed_device::flush()
{
    flush_views(*model_, member_, *views_);
}

const void* timed_device::flush_domain() const
{
    return model_->flush_domain(member_);
}

bool timed_device::write_enabled() const
{
    return views_->metadata->write_enabled();
}

timed_zoned_device::timed_zoned_device(
    std::shared_ptr<timing_model> model,
    std::uint32_t member,
    std::shared_ptr<timed_member_views> views
)
    : model_(std::move(model))
    , member_(member)
    , views_(std::move(views))
{
}

const std::string& timed_zoned_device::identity() const
{
    return views_->data->identity();
}

std::uint64_t timed_zoned_device::size() const
{
    return views_->data->size();
}

byte_buffer timed_zoned_device::read(std::uint64_t offset, std::size_t length) const
{
    auto bytes = views_->data->read(offset, length);
    model_->issue(member_, command::read, region::data, offset, length);
    return bytes;
}

void timed_zoned_device::write(std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    views_->data->write(offset, bytes);
    model_->issue(member_, command::write, region::data, offset, bytes.size());
}

void timed_zoned_device::write_durable(std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    write(offset, bytes);
    flush();
}

void timed_zoned_device::write_fua(std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    views_->data->write_fua(offset, bytes);
    model_->issue(member_, command::write_fua, region::data, offset, bytes.size());
}

void timed_zoned_device::flush()
{
    flush_views(*model_, member_, *views_);
}

const void* timed_zoned_device::flush_domain() const
{
    return model_->flush_domain(member_);
}

bool timed_zoned_device::write_enabled() const
{
    return views_->data->write_enabled();
}

const physical_geometry& timed_zoned_device::geometry() const
{
    return views_->data->geometry();
}

void timed_zoned_device::write_run(std::uint64_t offset, std::span<const std::uint8_t> bytes, bool durable)
{
    // The run is one command. The model also charges the zone report the Linux adapter issued before every
    // run until S1-10; the adapter now trusts its submitted write pointer, so this overstates reports.
    views_->data->write_run(offset, bytes, false);
    model_->issue(member_, command::zone_report);
    model_->issue(member_, command::write, region::data, offset, bytes.size());
    if (durable)
    {
        flush();
    }
}

void timed_zoned_device::verify_run(std::uint64_t offset, std::span<const std::uint8_t> expected) const
{
    views_->data->verify_run(offset, expected);
    model_->issue(member_, command::read, region::data, offset, expected.size());
}

std::vector<physical_zone> timed_zoned_device::report_zones() const
{
    auto zones = views_->data->report_zones();
    model_->count_engine_report(member_);
    model_->issue(member_, command::zone_report);
    return zones;
}

physical_zone timed_zoned_device::report_zone(std::uint32_t index) const
{
    auto zone = views_->data->report_zone(index);
    model_->count_engine_report(member_);
    model_->issue(member_, command::zone_report);
    return zone;
}

// The Linux adapter answers from its cached zone inventory without drive I/O.
std::map<std::uint32_t, physical_zone> timed_zoned_device::nonempty_zones() const
{
    auto zones = views_->data->nonempty_zones();
    model_->count_engine_report(member_);
    return zones;
}

void timed_zoned_device::merge_inventory(std::span<reclaim_observation> bands, std::uint16_t bit) const
{
    views_->data->merge_inventory(bands, bit);
    model_->count_engine_report(member_);
}

void timed_zoned_device::manage_zone(std::uint32_t zone, zone_op operation)
{
    // The Linux adapter observes the zone before and after the command.
    views_->data->manage_zone(zone, operation);
    model_->issue(member_, command::zone_report);
    model_->issue(member_, command::zone_management);
    model_->issue(member_, command::zone_report);
}

timed_member make_timed_member(
    std::shared_ptr<timing_model> model,
    std::uint32_t member,
    std::shared_ptr<storage_device> metadata,
    std::shared_ptr<zoned_device> data
)
{
    require(model && metadata && data, errc::invalid, "timed member needs a model and both views");
    require(member < model->members(), errc::bounds, "timed member out of range");
    auto views = std::make_shared<timed_member_views>(timed_member_views{std::move(metadata), std::move(data)});
    return {
        std::make_shared<timed_device>(model, member, views),
        std::make_shared<timed_zoned_device>(std::move(model), member, std::move(views))
    };
}
} // namespace tau::shora
