#include <tau/shora/device/zoned_device.hpp>

#include <algorithm>
#include <string_view>

namespace tau::shora
{
namespace
{
template <class F>
void for_member_chunks(std::uint64_t address, std::span<const std::uint8_t> bytes, F action)
{
    require(bytes.size() <= max_member_run, errc::bounds, "member run too large");
    while (!bytes.empty())
    {
        const auto chunk = bytes.first(std::min(bytes.size(), member_transfer));
        action(address, chunk);
        bytes = bytes.subspan(chunk.size());
        address += chunk.size();
    }
}
} // namespace

void zoned_device::write_run(std::uint64_t offset, std::span<const std::uint8_t> bytes, bool durable)
{
    for_member_chunks(
        offset,
        bytes,
        [&](auto at, auto chunk)
        {
            if (durable)
            {
                write_durable(at, chunk);
            }
            else
            {
                write(at, chunk);
            }
        }
    );
}

void zoned_device::verify_run(std::uint64_t offset, std::span<const std::uint8_t> expected) const
{
    for_member_chunks(
        offset,
        expected,
        [&](auto at, auto chunk)
        {
            require(
                std::ranges::equal(read(at, chunk.size()), chunk),
                errc::corrupt,
                "native stripe failed readback verification"
            );
        }
    );
}

physical_zone zoned_device::report_zone(std::uint32_t index) const
{
    auto all = report_zones();
    require(index < all.size(), errc::bounds, "physical zone index out of bounds");
    return all[index];
}

std::map<std::uint32_t, physical_zone> zoned_device::nonempty_zones() const
{
    auto all = report_zones();
    std::map<std::uint32_t, physical_zone> result;
    for (std::size_t i = 0; i < all.size(); ++i)
    {
        if (all[i].state != zone_state::empty || all[i].wp)
        {
            result.emplace_hint(result.end(), i, all[i]);
        }
    }
    return result;
}

void zoned_device::merge_inventory(std::span<reclaim_observation> bands, std::uint16_t bit) const
{
    const auto zones = report_zones();
    require(zones.size() >= bands.size(), errc::io, "short physical inventory");
    for (std::size_t i = 0; i < bands.size(); ++i)
    {
        bands[i].merge(zones[i], bit);
    }
}

void physical_geometry::validate() const
{
    require(block_size == 512 || block_size == 4096, errc::invalid, "unsupported physical sector size");
    require(
        zone_blocks && capacity_blocks && capacity_blocks <= zone_blocks && (zone_blocks & (zone_blocks - 1)) == 0,
        errc::invalid,
        "invalid physical zone geometry"
    );
    require(checked_mul(zone_blocks, block_size) <= (1ULL << 40), errc::bounds, "physical zone too large");
    require(!max_open || !max_active || max_open <= max_active, errc::invalid, "invalid physical zone resource limits");
}

zoned_media_image::zoned_media_image(std::string id, physical_geometry g, std::uint32_t count)
    : geometry(g)
{
    g.validate();
    require(count > 0, errc::invalid, "physical device has no zones");
    auto bytes = checked_mul(checked_mul(g.zone_blocks, g.block_size), count);
    require(bytes <= 256_MiB, errc::bounds, "memory zoned device exceeds simulator limit");
    data = std::make_shared<media_image>(std::move(id), static_cast<std::size_t>(bytes));
    zones.resize(count);
}

zoned_media_image::zoned_media_image(const zoned_media_image& other)
    : data(std::make_shared<media_image>(*other.data))
    , geometry(other.geometry)
    , zones(other.zones)
{
}

memory_zoned_device::memory_zoned_device(
    std::shared_ptr<zoned_media_image> media,
    std::shared_ptr<simulation_scheduler> scheduler,
    pointer_model pointers
)
    : media_(std::move(media))
    , scheduler_(std::move(scheduler))
    , data_(media_ ? media_->data : nullptr, scheduler_)
    , pointers_(pointers)
{
    require(media_ && media_->data && scheduler_, errc::invalid, "missing physical media or scheduler");
    if (pointers_ == pointer_model::follows_data)
    {
        live_ = media_->zones;
    }
}

const std::string& memory_zoned_device::identity() const
{
    return data_.identity();
}

std::uint64_t memory_zoned_device::size() const
{
    return data_.size();
}

const physical_geometry& memory_zoned_device::geometry() const
{
    return media_->geometry;
}

std::vector<physical_zone>& memory_zoned_device::zones()
{
    return pointers_ == pointer_model::follows_data ? live_ : media_->zones;
}

const std::vector<physical_zone>& memory_zoned_device::zones() const
{
    return pointers_ == pointer_model::follows_data ? live_ : media_->zones;
}

std::vector<physical_zone> memory_zoned_device::durable_zones(std::vector<std::uint64_t> unpersisted) const
{
    auto out = live_;
    unpersisted.insert(unpersisted.end(), failed_.begin(), failed_.end());
    const auto zone_bytes = checked_mul(geometry().zone_blocks, geometry().block_size);
    for (auto offset : unpersisted)
    {
        auto& zone = out.at(static_cast<std::size_t>(offset / zone_bytes));
        auto relative = offset % zone_bytes;
        if (relative < zone.wp)
        {
            zone.wp = relative;
            zone.state = relative ? zone_state::closed : zone_state::empty;
        }
    }
    return out;
}

void memory_zoned_device::settle()
{
    if (pointers_ == pointer_model::follows_data)
    {
        media_->zones = durable_zones(data_.unpersisted());
    }
}

void memory_zoned_device::check_online() const
{
    require(media_->data->online, errc::unavailable, "physical device offline");
}

byte_buffer memory_zoned_device::read(std::uint64_t offset, std::size_t length) const
{
    const std::scoped_lock lock(scheduler_->mutex);
    // Deliberately retain stale bytes after reset. Logical zeroing belongs to
    // the array's generation/valid-range metadata, never a raw-device promise.
    return data_.read(offset, length);
}

std::vector<physical_zone> memory_zoned_device::report_zones() const
{
    const std::scoped_lock lock(scheduler_->mutex);
    check_online();
    return zones();
}

void memory_zoned_device::check_limits(std::uint32_t zone, physical_zone next) const
{
    std::size_t opened = 0;
    std::size_t active = 0;
    const auto& current = zones();
    for (std::size_t i = 0; i < current.size(); ++i)
    {
        auto state = i == zone ? next.state : current[i].state;
        opened += state == zone_state::implicit_open || state == zone_state::explicit_open;
        active +=
            state == zone_state::implicit_open || state == zone_state::explicit_open || state == zone_state::closed;
    }
    const auto& g = geometry();
    require(!g.max_open || opened <= g.max_open, errc::resource, "physical open zone limit");
    require(!g.max_active || active <= g.max_active, errc::resource, "physical active zone limit");
}

void memory_zoned_device::publish_pointer(std::uint32_t zone, physical_zone next, const char* operation)
{
    // Under follows_data a data pointer only becomes durable with its data (settle).
    const bool data_pointer = pointers_ == pointer_model::follows_data && std::string_view(operation) == "advance-wp";
    auto fault = scheduler_->next(identity() + ":" + operation);
    if (fault)
    {
        if (fault->fault == fault_kind::io_error)
        {
            throw error(errc::io, "injected physical zone command error");
        }
        if (fault->fault == fault_kind::crash_before || fault->fault == fault_kind::dropped || data_pointer)
        {
            throw power_cut_event();
        }
        if (fault->fault == fault_kind::torn)
        {
            const auto& before = zones()[zone];
            if (next.wp > before.wp)
            {
                auto blocks = fault->tear_bytes / geometry().block_size;
                auto partial = std::min(next.wp - before.wp, checked_mul(blocks, geometry().block_size));
                next.wp = before.wp + partial;
                if (next.wp < checked_mul(geometry().capacity_blocks, geometry().block_size))
                {
                    next.state = next.wp ? zone_state::closed : zone_state::empty;
                }
                zones()[zone] = next;
            }
            // Reset/close/open commands may remain at their old state on power loss.
            throw power_cut_event();
        }
    }
    zones()[zone] = next;
    if (fault && fault->fault == fault_kind::crash_after)
    {
        throw power_cut_event();
    }
}

void memory_zoned_device::write(std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    const std::scoped_lock lock(scheduler_->mutex);
    submit(offset, bytes, false);
}

void memory_zoned_device::write_fua(std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    const std::scoped_lock lock(scheduler_->mutex);
    submit(offset, bytes, true);
}

void memory_zoned_device::submit(std::uint64_t offset, std::span<const std::uint8_t> bytes, bool fua)
{
    check_online();
    const auto& g = geometry();
    auto zone_bytes = checked_mul(g.zone_blocks, g.block_size);
    require(
        !bytes.empty() && offset % g.block_size == 0 && bytes.size() % g.block_size == 0,
        errc::invalid,
        "unaligned/empty physical write"
    );
    require(
        bytes.size() <= member_transfer && offset < size() && bytes.size() <= size() - offset,
        errc::bounds,
        "physical write out of bounds"
    );
    auto index = static_cast<std::uint32_t>(offset / zone_bytes);
    auto relative = offset % zone_bytes;
    auto next = zones()[index];
    auto capacity = checked_mul(g.capacity_blocks, g.block_size);
    require(next.state != zone_state::full && relative == next.wp, errc::invalid, "physical write pointer mismatch");
    require(
        relative <= capacity && bytes.size() <= capacity - relative,
        errc::bounds,
        "physical write exceeds zone capacity"
    );
    next.wp += bytes.size();
    next.state = next.wp == capacity                       ? zone_state::full
                 : next.state == zone_state::explicit_open ? zone_state::explicit_open
                                                           : zone_state::implicit_open;
    check_limits(index, next);
    // follows_data: a clean zone (durable == live) stays clean only through a FUA
    // write; a cached write leaves its durable pointer behind at this offset.
    const bool clean = pointers_ == pointer_model::follows_data && media_->zones[index].wp == relative;
    publish_pointer(index, next, "advance-wp");
    auto landed = [&]
    {
        if (!clean)
        {
            return;
        }
        if (fua)
        {
            media_->zones[index] = next;
        }
        else
        {
            media_->zones[index].state = relative ? zone_state::closed : zone_state::empty;
        }
    };
    try
    {
        if (fua)
        {
            data_.write_fua(offset, bytes);
        }
        else
        {
            data_.write(offset, bytes);
        }
    }
    catch (...)
    {
        if (pointers_ == pointer_model::follows_data)
        {
            if (data_.last_write_completed())
            {
                landed();
            }
            else
            {
                failed_.push_back(offset);
                if (clean)
                {
                    media_->zones[index].state = relative ? zone_state::closed : zone_state::empty;
                }
            }
        }
        throw;
    }
    landed();
}

void memory_zoned_device::manage_zone(std::uint32_t index, zone_op operation)
{
    const std::scoped_lock lock(scheduler_->mutex);
    check_online();
    require(index < zones().size(), errc::bounds, "physical zone index out of bounds");
    auto next = zones()[index];
    switch (operation)
    {
        case zone_op::open:
            require(next.state != zone_state::full, errc::invalid, "cannot open a full physical zone");
            next.state = zone_state::explicit_open;
            break;
        case zone_op::close:
            if (next.state == zone_state::implicit_open || next.state == zone_state::explicit_open)
            {
                next.state = next.wp ? zone_state::closed : zone_state::empty;
            }
            break;
        case zone_op::finish:
            next.wp = checked_mul(geometry().capacity_blocks, geometry().block_size);
            next.state = zone_state::full;
            break;
        case zone_op::reset:
            next = {};
            break;
        default:
            throw error(errc::unsupported, "unsupported physical zone operation");
    }
    check_limits(index, next);
    // Drain cached writes before commands that can retire or reuse their zone.
    // This barrier is faultable independently of the physical zone command.
    const bool retires = operation == zone_op::finish || operation == zone_op::reset;
    const bool clean = media_->zones[index].wp == zones()[index].wp;
    try
    {
        if (retires)
        {
            data_.flush();
        }
        publish_pointer(index, next, "zone-management");
    }
    catch (...)
    {
        settle();
        throw;
    }
    if (pointers_ != pointer_model::follows_data)
    {
        return;
    }
    if (retires)
    {
        const auto zone_bytes = checked_mul(geometry().zone_blocks, geometry().block_size);
        std::erase_if(failed_, [&](auto offset) { return offset / zone_bytes == index; });
        settle();
    }
    else if (clean)
    {
        // The command persists at submit; a zone with unflushed writes keeps its
        // durable pointer, which already reads closed or empty.
        media_->zones[index] = next;
    }
}

void memory_zoned_device::flush()
{
    const std::scoped_lock lock(scheduler_->mutex);
    check_online();
    try
    {
        data_.flush();
    }
    catch (...)
    {
        settle();
        throw;
    }
    settle();
}

void memory_zoned_device::persist_pending(std::size_t index, std::size_t prefix)
{
    const std::scoped_lock lock(scheduler_->mutex);
    data_.persist_pending(index, prefix);
    settle();
}

std::shared_ptr<zoned_media_image> memory_zoned_device::crash_image(power_cut_policy policy, std::uint64_t seed) const
{
    const std::scoped_lock lock(scheduler_->mutex);
    auto image = std::make_shared<zoned_media_image>(*media_);
    auto lost = data_.cut_into(*image->data, policy, seed);
    if (pointers_ == pointer_model::follows_data)
    {
        image->zones = durable_zones(std::move(lost));
    }
    return image;
}

void memory_zoned_device::power_cut(power_cut_policy policy, std::uint64_t seed)
{
    const std::scoped_lock lock(scheduler_->mutex);
    auto lost = data_.power_cut(policy, seed);
    if (pointers_ == pointer_model::follows_data)
    {
        media_->zones = durable_zones(std::move(lost));
        live_ = media_->zones;
        failed_.clear();
    }
}
} // namespace tau::shora
