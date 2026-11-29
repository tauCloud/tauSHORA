#include <tau/shora/device/device.hpp>

#include <algorithm>
#include <fstream>
#include <iterator>

namespace tau::shora
{
std::optional<fault_plan> simulation_scheduler::next(const std::string& operation)
{
    trace.push_back(operation);
    auto current = events++;
    if (plan && plan->event == current)
    {
        return plan;
    }
    return {};
}

memory_device::memory_device(std::shared_ptr<media_image> m, std::shared_ptr<simulation_scheduler> s)
    : media_(std::move(m))
    , scheduler_(std::move(s))
{
}

const std::string& memory_device::identity() const
{
    return media_->identity;
}

std::uint64_t memory_device::size() const
{
    return media_->bytes.size();
}

void memory_device::check(std::uint64_t offset, std::size_t length) const
{
    require(media_->online, errc::unavailable, "member offline");
    require(offset <= size() && length <= size() - offset, errc::bounds, "device range out of bounds");
}

byte_buffer memory_device::read(std::uint64_t offset, std::size_t length) const
{
    check(offset, length);
    const auto durable = std::span(media_->bytes).subspan(offset, length);
    byte_buffer out(durable.begin(), durable.end());
    for (const auto& p : pending_)
    {
        auto begin = std::max(offset, p.offset);
        auto end = std::min(offset + length, p.offset + p.bytes.size());
        if (begin < end)
        {
            const auto pending = std::span(p.bytes).subspan(begin - p.offset, end - begin);
            std::copy(pending.begin(), pending.end(), out.begin() + static_cast<std::ptrdiff_t>(begin - offset));
        }
    }
    return out;
}

void memory_device::write(std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    check(offset, bytes.size());
    auto f = scheduler_->next(identity() + ":write:" + std::to_string(offset));
    if (f && f->fault == fault_kind::crash_before)
    {
        throw power_cut_event();
    }
    if (f && f->fault == fault_kind::io_error)
    {
        throw error(errc::io, "injected write error");
    }
    pending_.push_back({offset, {bytes.begin(), bytes.end()}});
    if (f && (f->fault == fault_kind::torn || f->fault == fault_kind::dropped))
    {
        persist_pending(pending_.size() - 1, f->fault == fault_kind::torn ? f->tear_bytes : 0);
        throw power_cut_event();
    }
    if (f && f->fault == fault_kind::crash_after)
    {
        throw power_cut_event();
    }
}

void memory_device::persist_pending(std::size_t index, std::size_t prefix)
{
    require(index < pending_.size(), errc::bounds, "pending index out of bounds");
    const auto& p = pending_[index];
    auto n = std::min(prefix, p.bytes.size());
    std::copy_n(p.bytes.begin(), n, std::span(media_->bytes).subspan(p.offset).begin());
    pending_.erase(pending_.begin() + index);
}

void memory_device::flush()
{
    check(0, 0);
    auto f = scheduler_->next(identity() + ":flush");
    if (f && f->fault == fault_kind::crash_before)
    {
        throw power_cut_event();
    }
    if (f && f->fault == fault_kind::io_error)
    {
        throw error(errc::io, "injected flush error");
    }
    if (f && (f->fault == fault_kind::torn || f->fault == fault_kind::dropped))
    {
        if (!pending_.empty())
        {
            persist_pending(0, f->fault == fault_kind::torn ? f->tear_bytes : 0);
        }
        throw power_cut_event();
    }
    while (!pending_.empty())
    {
        persist_pending(0);
    }
    if (f && f->fault == fault_kind::crash_after)
    {
        throw power_cut_event();
    }
}

void memory_device::power_cut()
{
    pending_.clear();
}

void save_media(const media_image& media, const std::string& path)
{
    encoder e;
    e.string(media.identity);
    e.blob(media.bytes);
    auto b = frame(e.bytes);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
    out.close();
    require(static_cast<bool>(out), errc::io, "cannot save media image");
}

std::shared_ptr<media_image> load_media(const std::string& path)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    require(static_cast<bool>(in), errc::io, "cannot open media image");
    auto length = in.tellg();
    require(length >= 0 && static_cast<std::size_t>(length) <= 1_MiB, errc::corrupt, "media image too large");
    in.seekg(0);
    byte_buffer raw(static_cast<std::size_t>(length));
    in.read(reinterpret_cast<char*>(raw.data()), length);
    require(static_cast<bool>(in), errc::io, "short media image");
    auto payload = unframe(raw);
    decoder d{payload};
    auto id = d.string();
    auto bytes = d.blob();
    d.end();
    auto result = std::make_shared<media_image>(id, 0);
    result->bytes = std::move(bytes);
    return result;
}
} // namespace tau::shora
