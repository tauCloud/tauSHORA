#include <tau/shora/device/file_zoned.hpp>

#include <algorithm>

namespace tau::shora
{
namespace
{
constexpr std::uint64_t page = 4096, label_bytes = 2 * page;

class metadata_slice final : public storage_device
{
    std::shared_ptr<file_device> file_;
    std::uint64_t size_;
    bool scheduled_;

    void check(std::uint64_t offset, std::size_t count) const
    {
        require(offset <= size_ && count <= size_ - offset, errc::bounds, "conventional slice out of bounds");
    }

public:
    metadata_slice(std::shared_ptr<file_device> file, std::uint64_t size, bool scheduled)
        : file_(std::move(file))
        , size_(size)
        , scheduled_(scheduled)
    {
    }

    const std::string& identity() const override
    {
        return file_->identity();
    }

    std::uint64_t size() const override
    {
        return size_;
    }

    bool write_enabled() const override
    {
        return file_->write_enabled();
    }

    bool is_zero(std::uint64_t offset, std::uint64_t length) const override
    {
        require(offset <= size_ && length <= size_ - offset, errc::bounds, "conventional slice out of bounds");
        return file_->is_zero(label_bytes + offset, length);
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const override
    {
        check(offset, length);
        return file_->read(label_bytes + offset, length);
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        check(offset, bytes.size());
        file_->write(label_bytes + offset, bytes);
    }

    // Distinct member files can prepare and certify a checkpoint in
    // parallel. A metadata fsync also drains the same file's data view.
    bool independent_member_io() const override
    {
        return scheduled_ || !write_enabled();
    }

    const void* flush_domain() const override
    {
        return scheduled_ ? file_.get() : nullptr;
    }

    void write_fua(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        check(offset, bytes.size());
        if (scheduled_)
        {
            file_->write_data_sync(label_bytes + offset, bytes);
            return;
        }
        write_durable(offset, bytes);
    }

    void flush() override
    {
        file_->flush();
    }
};

void validate_layout(const physical_geometry& g, std::uint32_t count, std::uint64_t metadata_bytes)
{
    g.validate();
    require(count && count <= 65536, errc::bounds, "invalid persistent zone count");
    require(
        metadata_bytes >= checkpoint_reservation_bytes && metadata_bytes % page == 0 && metadata_bytes <= (1ULL << 38),
        errc::bounds,
        "invalid conventional metadata reservation"
    );
}

std::uint64_t data_start(std::uint32_t count, std::uint64_t metadata_bytes)
{
    return checked_add(checked_add(label_bytes, metadata_bytes), checked_mul(count, 2 * page));
}

byte_buffer label(
    const file_device& file,
    const physical_geometry& g,
    std::uint32_t count,
    std::uint64_t metadata_bytes
)
{
    encoder e;
    e.string("tauSHORA-zoned-file");
    e.u32(1);
    e.string(file.identity());
    e.u32(g.block_size);
    e.u64(g.zone_blocks);
    e.u64(g.capacity_blocks);
    e.u32(g.max_open);
    e.u32(g.max_active);
    e.u32(count);
    e.u64(metadata_bytes);
    e.u64(data_start(count, metadata_bytes));
    auto bytes = frame(e.bytes);
    bytes.resize(page);
    return bytes;
}
} // namespace

file_zoned_device::file_zoned_device(
    std::shared_ptr<file_device> file,
    physical_geometry geometry,
    std::uint32_t count,
    std::uint64_t metadata_bytes,
    bool scheduled,
    bool merge
)
    : file_(std::move(file))
    , metadata_(std::make_shared<metadata_slice>(file_, metadata_bytes, scheduled))
    , geometry_(geometry)
    , merge_(merge)
    , zones_(count)
    , versions_(count)
    , unflushed_(count)
    , records_offset_(label_bytes + metadata_bytes)
    , data_offset_(data_start(count, metadata_bytes))
{
}

std::shared_ptr<file_zoned_device> file_zoned_device::create(
    const std::string& path,
    physical_geometry g,
    std::uint32_t count,
    std::uint64_t metadata_bytes
)
{
    validate_layout(g, count, metadata_bytes);
    auto size =
        checked_add(data_start(count, metadata_bytes), checked_mul(checked_mul(g.zone_blocks, g.block_size), count));
    auto file = file_device::create(path, size);
    auto result = std::shared_ptr<file_zoned_device>(new file_zoned_device(file, g, count, metadata_bytes));
    for (std::uint32_t i = 0; i < count; ++i)
    {
        for (std::uint64_t version : {1, 2})
        {
            auto offset = checked_add(result->records_offset_, checked_mul(2ULL * i + version % 2, page));
            file->write(offset, result->pointer_record(i, {}, version));
            result->versions_[i] = version;
        }
    }
    file->flush();
    auto bytes = label(*file, g, count, metadata_bytes);
    file->write(0, bytes);
    file->flush();
    file->write(page, bytes);
    file->flush();
    return result;
}

std::shared_ptr<file_zoned_device> file_zoned_device::open(
    const std::string& path,
    bool writable,
    bool scheduled,
    bool merge,
    file_writeback_options writeback
)
{
    require(writable || (!writeback.early && !writeback.probe), errc::read_only, "writeback requires writable members");
    auto file = file_device::open(path, writable);
    std::optional<byte_buffer> selected;
    for (std::uint64_t offset : {std::uint64_t{0}, page})
    {
        auto raw = try_or_none([&] { return unframe(file->read(offset, page)); });
        if (!raw)
        {
            continue;
        }
        decoder d{*raw};
        require(d.string() == "tauSHORA-zoned-file" && d.u32() == 1, errc::unsupported, "unsupported zoned file label");
        require(!selected || *selected == *raw, errc::corrupt, "conflicting zoned file labels");
        selected = std::move(raw);
    }
    decoder d{require_value(selected, errc::corrupt, "both zoned file labels invalid")};
    (void)d.string();
    (void)d.u32();
    require(d.string() == file->identity(), errc::corrupt, "zoned file identity mismatch");
    physical_geometry g;
    g.block_size = d.u32();
    g.zone_blocks = d.u64();
    g.capacity_blocks = d.u64();
    g.max_open = d.u32();
    g.max_active = d.u32();
    auto count = d.u32();
    auto metadata_bytes = d.u64();
    validate_layout(g, count, metadata_bytes);
    require(d.u64() == data_start(count, metadata_bytes), errc::corrupt, "invalid zoned data offset");
    d.end();
    auto result =
        std::shared_ptr<file_zoned_device>(new file_zoned_device(file, g, count, metadata_bytes, scheduled, merge));
    require(
        checked_add(result->data_offset_, result->size()) == file->size(),
        errc::corrupt,
        "zoned file length mismatch"
    );
    result->load_pointers();
    result->probe_ = writeback.probe;
    if (writable)
    {
        // A previous process may have left unflushed pointer records in the page
        // cache. Make the loaded state durable before the slot rule relies on it.
        file->flush();
        if (writeback.early)
        {
            file->start_writeback();
        }
    }
    return result;
}

std::uint64_t file_zoned_device::size() const
{
    return checked_mul(checked_mul(geometry_.zone_blocks, geometry_.block_size), zones_.size());
}

byte_buffer file_zoned_device::pointer_record(std::uint32_t index, physical_zone next, std::uint64_t version) const
{
    encoder e;
    e.string("tauSHORA-zone-pointer");
    e.string(identity());
    e.u32(index);
    e.u64(version);
    e.u64(next.wp);
    e.u8(static_cast<std::uint8_t>(next.state));
    auto bytes = frame(e.bytes);
    bytes.resize(page);
    return bytes;
}

void file_zoned_device::load_pointers()
{
    for (std::uint32_t index = 0; index < zones_.size(); ++index)
    {
        for (std::uint64_t slot = 0; slot < 2; ++slot)
        {
            auto record = try_or_none(
                [&]
                {
                    auto raw = unframe(file_->read(records_offset_ + (2ULL * index + slot) * page, page));
                    decoder d{raw};
                    require(
                        d.string() == "tauSHORA-zone-pointer" && d.string() == identity() && d.u32() == index,
                        errc::corrupt,
                        "misdirected zone pointer"
                    );
                    auto version = d.u64();
                    physical_zone next;
                    next.wp = d.u64();
                    next.state = static_cast<zone_state>(d.u8());
                    d.end();
                    require(
                        version && version % 2 == slot && next.state <= zone_state::full
                            && next.wp % geometry_.block_size == 0
                            && next.wp <= checked_mul(geometry_.capacity_blocks, geometry_.block_size)
                            && (next.state != zone_state::empty || next.wp == 0)
                            && (next.state != zone_state::full
                                || next.wp == checked_mul(geometry_.capacity_blocks, geometry_.block_size)),
                        errc::corrupt,
                        "invalid persistent zone pointer"
                    );
                    return std::pair{version, next};
                }
            );
            if (record && record->first > versions_[index])
            {
                versions_[index] = record->first;
                zones_[index] = record->second;
            }
        }
        require(versions_[index], errc::corrupt, "both zone pointer copies invalid");
        // Write records can name open zones long after CLOSE. Open state
        // is volatile, as on a ZBC drive at power-on. Restoring it could
        // exceed max_open and refuse unrelated zone commands.
        auto& zone = zones_[index];
        if (zone.state == zone_state::implicit_open || zone.state == zone_state::explicit_open)
        {
            zone.state = zone.wp ? zone_state::closed : zone_state::empty;
        }
    }
}

// Slot rule: a record never overwrites the newest durable one. While the newest
// record is unflushed, later records reuse its slot (version + 2), so the other
// slot keeps the last durable record if a power cut tears or loses them.
std::uint64_t file_zoned_device::publish(std::uint32_t index, physical_zone next)
{
    const auto& mark = unflushed_[index];
    const bool covered = !mark || file_->flushed_since(*mark);
    auto version = checked_add(versions_[index], covered ? 1 : 2);
    auto offset = records_offset_ + (2ULL * index + version % 2) * page;
    file_->write(offset, pointer_record(index, next, version));
    zones_[index] = next;
    versions_[index] = version;
    unflushed_[index] = file_->flush_mark();
    return version;
}

void file_zoned_device::check_limits(std::uint32_t index, physical_zone next) const
{
    std::uint32_t open = 0;
    std::uint32_t active = 0;
    for (std::uint32_t i = 0; i < zones_.size(); ++i)
    {
        auto state = i == index ? next.state : zones_[i].state;
        open += state == zone_state::implicit_open || state == zone_state::explicit_open;
        active +=
            state == zone_state::implicit_open || state == zone_state::explicit_open || state == zone_state::closed;
    }
    require(!geometry_.max_open || open <= geometry_.max_open, errc::resource, "persistent physical open zone limit");
    require(
        !geometry_.max_active || active <= geometry_.max_active,
        errc::resource,
        "persistent physical active zone limit"
    );
}

byte_buffer file_zoned_device::read(std::uint64_t offset, std::size_t length) const
{
    require(offset <= size() && length <= size() - offset, errc::bounds, "persistent zoned read out of bounds");
    return file_->read(data_offset_ + offset, length);
}

std::vector<physical_zone> file_zoned_device::report_zones() const
{
    require(!poisoned_, errc::io, "persistent zoned device requires reopen");
    const std::scoped_lock lock(mutex_);
    return zones_;
}

void file_zoned_device::write(std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    require(write_enabled(), errc::read_only, "persistent zoned device is read-only");
    require(
        !bytes.empty() && offset % geometry_.block_size == 0 && bytes.size() % geometry_.block_size == 0,
        errc::invalid,
        "unaligned persistent zoned write"
    );
    require(
        bytes.size() <= member_transfer && offset < size() && bytes.size() <= size() - offset,
        errc::bounds,
        "persistent zoned write out of bounds"
    );
    auto zone_bytes = checked_mul(geometry_.zone_blocks, geometry_.block_size);
    auto index = static_cast<std::uint32_t>(offset / zone_bytes);
    auto relative = offset % zone_bytes;
    auto capacity = checked_mul(geometry_.capacity_blocks, geometry_.block_size);
    write_sample sample;
    if (observe_)
    {
        sample.begin = write_sample::clock::now();
    }
    std::unique_lock lock(mutex_);
    if (observe_)
    {
        sample.locked = write_sample::clock::now();
    }
    auto next = zones_[index];
    require(
        next.state != zone_state::full && relative == next.wp,
        errc::invalid,
        "persistent physical write pointer mismatch"
    );
    require(
        relative <= capacity && bytes.size() <= capacity - relative,
        errc::bounds,
        "persistent physical zone capacity exceeded"
    );
    next.wp += bytes.size();
    next.state = next.wp == capacity                       ? zone_state::full
                 : next.state == zone_state::explicit_open ? zone_state::explicit_open
                                                           : zone_state::implicit_open;
    check_limits(index, next);
    try
    {
        // The pointer is reserved under the lock, before the data, as before: a later write to the zone
        // starts at the new pointer, so the data writes never overlap, and a power cut can leave the record
        // ahead of the data, which recovery tolerates (pointer_model). The data write needs no lock.
        publish(index, next);
        lock.unlock();
        if (observe_)
        {
            sample.published = write_sample::clock::now();
        }
        file_->write(data_offset_ + offset, bytes);
        if (observe_)
        {
            sample.written = write_sample::clock::now();
        }
        file_->hint_writeback(data_offset_ + offset, bytes.size());
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
    if (observe_)
    {
        observe_(sample);
    }
}

void file_zoned_device::flush()
{
    flush_impl(nullptr);
}

void file_zoned_device::measure_flush(flush_sample& sample)
{
    flush_impl(&sample);
}

void file_zoned_device::flush_impl(flush_sample* sample)
{
    require(write_enabled(), errc::read_only, "persistent zoned device is read-only");
    try
    {
        file_->flush_data(merge_, probe_ && sample, sample);
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

void file_zoned_device::manage_zone(std::uint32_t index, zone_op operation)
{
    require(write_enabled(), errc::read_only, "persistent zoned device is read-only");
    require(index < zones_.size(), errc::bounds, "persistent zone index out of bounds");
    // The zone's next pointer, checked against the limits; `mutex_` is held. False when nothing changes.
    auto next_of = [&](physical_zone& next)
    {
        next = zones_[index];
        switch (operation)
        {
            case zone_op::open:
                require(next.state != zone_state::full, errc::invalid, "cannot open full persistent zone");
                next.state = zone_state::explicit_open;
                break;
            case zone_op::close:
                if (next.state == zone_state::implicit_open || next.state == zone_state::explicit_open)
                {
                    next.state = next.wp ? zone_state::closed : zone_state::empty;
                }
                break;
            case zone_op::finish:
                next.wp = checked_mul(geometry_.capacity_blocks, geometry_.block_size);
                next.state = zone_state::full;
                break;
            case zone_op::reset:
                next = {};
                break;
            default:
                throw error(errc::unsupported, "unsupported persistent zone operation");
        }
        check_limits(index, next);
        return next.wp != zones_[index].wp || next.state != zones_[index].state;
    };
    const bool retires = operation == zone_op::reset || operation == zone_op::finish;
    physical_zone next;
    {
        const std::scoped_lock lock(mutex_);
        if (!next_of(next))
        {
            return;
        }
        if (!retires)
        {
            // OPEN and CLOSE only change volatile resource accounting.
            // load_pointers() already recovers an open pointer as closed
            // or empty. Keep the last write's slot and flush mark intact.
            zones_[index] = next;
            return;
        }
    }
    // A reset or finish is durable on completion: everything written before it is flushed first, then its
    // record. Both fsyncs run without the lock, which only covers the pointers and the record's write.
    try
    {
        flush();
        std::uint64_t version = 0;
        {
            const std::scoped_lock lock(mutex_);
            if (!next_of(next))
            {
                return; // another command got there first
            }
            version = publish(index, next);
        }
        file_->flush();
        // Durable now, unless a later record of the zone replaced it meanwhile.
        const std::scoped_lock lock(mutex_);
        if (versions_[index] == version)
        {
            unflushed_[index].reset();
        }
    }
    catch (const error& e)
    {
        // A command refused on the second check wrote nothing; any other failure poisons the device.
        if (e.code != errc::invalid && e.code != errc::resource)
        {
            poisoned_ = true;
        }
        throw;
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

// The B1 claim held by the array keeps all these bands private. One
// data barrier precedes every pointer record and one flush covers the
// group. Partial completion is safe: no member is reusable on failure.
void file_zoned_device::reset_zones(std::span<const std::uint32_t> zones)
{
    require(write_enabled(), errc::read_only, "persistent zoned device is read-only");
    require(!zones.empty(), errc::invalid, "empty reset batch");
    for (auto it = zones.begin(); it != zones.end(); ++it)
    {
        require(*it < zones_.size(), errc::bounds, "reset outside member");
        require(std::find(zones.begin(), it, *it) == it, errc::invalid, "duplicate physical reset");
    }
    try
    {
        flush();
        {
            const std::scoped_lock lock(mutex_);
            for (auto index : zones)
            {
                if (zones_[index].wp || zones_[index].state != zone_state::empty)
                {
                    publish(index, {});
                }
            }
        }
        // publish() records a flush mark for each pointer, so a later
        // writer can determine which slot is durable without clearing it.
        file_->flush();
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

zoned_file_set open_zoned_files(
    std::span<const std::string> paths,
    bool writable,
    bool scheduled,
    bool merge,
    file_writeback_options writeback
)
{
    zoned_file_set out;
    for (const auto& path : paths)
    {
        auto file = file_zoned_device::open(path, writable, scheduled, merge, writeback);
        out.metadata.push_back(file->metadata());
        out.data.push_back(std::move(file));
    }
    return out;
}
} // namespace tau::shora
