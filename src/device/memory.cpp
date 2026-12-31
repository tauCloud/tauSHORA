#include <tau/shora/device/device.hpp>

#include <algorithm>
#include <fstream>
#include <iterator>

namespace tau::shora
{
namespace
{
constexpr std::size_t cut_sector = 512;

// splitmix64: a small deterministic generator, independent of the standard library.
struct cut_random
{
    std::uint64_t state;

    std::uint64_t next()
    {
        auto z = state += 0x9e3779b97f4a7c15ULL;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }

    std::uint64_t below(std::uint64_t bound)
    {
        return next() % bound;
    }
};

// Bytes of each cached write, in submission order, that a power cut persists.
std::vector<std::size_t> cut_survivors(std::span<const std::size_t> sizes, power_cut_policy policy, std::uint64_t seed)
{
    std::vector<std::size_t> kept(sizes.size());
    cut_random random{seed};
    switch (policy)
    {
        case power_cut_policy::drop_all:
            break;
        case power_cut_policy::persist_all:
            std::ranges::copy(sizes, kept.begin());
            break;
        case power_cut_policy::prefix:
        {
            auto whole = static_cast<std::size_t>(random.below(sizes.size() + 1));
            std::copy_n(sizes.begin(), whole, kept.begin());
            if (whole < sizes.size())
            {
                auto sectors = random.below(sizes[whole] / cut_sector + 1);
                kept[whole] = static_cast<std::size_t>(sectors) * cut_sector;
            }
            break;
        }
        case power_cut_policy::random_subset:
            for (std::size_t i = 0; i < sizes.size(); ++i)
            {
                kept[i] = random.below(2) ? sizes[i] : 0;
            }
            break;
        default:
            throw error(errc::invalid, "unknown power-cut policy");
    }
    return kept;
}
} // namespace

std::optional<fault_plan> simulation_scheduler::next(const std::string& operation)
{
    const std::scoped_lock lock(mutex);
    trace.push_back(operation);
    auto current = events++;
    if (plan && plan->event == current)
    {
        return plan;
    }
    return {};
}

memory_device::memory_device(
    std::shared_ptr<media_image> m,
    std::shared_ptr<simulation_scheduler> s,
    std::uint32_t physical_block_size
)
    : media_(std::move(m))
    , scheduler_(std::move(s))
    , physical_block_size_(physical_block_size)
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
    require(
        length <= member_transfer && offset <= size() && length <= size() - offset,
        errc::bounds,
        "device range or transfer limit exceeded"
    );
}

byte_buffer memory_device::read(std::uint64_t offset, std::size_t length) const
{
    const std::scoped_lock lock(scheduler_->mutex);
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
    const std::scoped_lock lock(scheduler_->mutex);
    check(offset, bytes.size());
    last_completed_ = false;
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
        auto n = f->fault == fault_kind::torn ? f->tear_bytes : 0;
        last_completed_ = n >= bytes.size();
        persist_pending(pending_.size() - 1, n);
        throw power_cut_event();
    }
    last_completed_ = true;
    if (f && f->fault == fault_kind::crash_after)
    {
        throw power_cut_event();
    }
}

void memory_device::discard_cached(std::uint64_t offset, std::size_t length)
{
    std::vector<pending_write> kept;
    kept.reserve(pending_.size());
    for (auto& p : pending_)
    {
        auto end = p.offset + p.bytes.size();
        if (end <= offset || p.offset >= offset + length)
        {
            kept.push_back(std::move(p));
            continue;
        }
        if (p.offset < offset)
        {
            kept.push_back(
                {p.offset, {p.bytes.begin(), p.bytes.begin() + static_cast<std::ptrdiff_t>(offset - p.offset)}}
            );
        }
        if (end > offset + length)
        {
            auto skip = static_cast<std::ptrdiff_t>(offset + length - p.offset);
            kept.push_back({offset + length, {p.bytes.begin() + skip, p.bytes.end()}});
        }
    }
    pending_ = std::move(kept);
}

void memory_device::write_fua(std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    const std::scoped_lock lock(scheduler_->mutex);
    check(offset, bytes.size());
    last_completed_ = false;
    auto f = scheduler_->next(identity() + ":fua:" + std::to_string(offset));
    if (f && f->fault == fault_kind::crash_before)
    {
        throw power_cut_event();
    }
    if (f && f->fault == fault_kind::io_error)
    {
        throw error(errc::io, "injected FUA write error");
    }
    discard_cached(offset, bytes.size());
    auto media = std::span(media_->bytes).subspan(offset);
    if (f && (f->fault == fault_kind::torn || f->fault == fault_kind::dropped))
    {
        auto n = f->fault == fault_kind::torn ? std::min(f->tear_bytes, bytes.size()) : 0;
        std::copy_n(bytes.begin(), n, media.begin());
        last_completed_ = n == bytes.size();
        if (!last_completed_)
        {
            torn_.push_back(offset);
        }
        throw power_cut_event();
    }
    std::ranges::copy(bytes, media.begin());
    last_completed_ = true;
    if (f && f->fault == fault_kind::crash_after)
    {
        throw power_cut_event();
    }
}

void memory_device::persist_pending(std::size_t index, std::size_t prefix)
{
    const std::scoped_lock lock(scheduler_->mutex);
    require(index < pending_.size(), errc::bounds, "pending index out of bounds");
    const auto& p = pending_[index];
    auto n = std::min(prefix, p.bytes.size());
    std::copy_n(p.bytes.begin(), n, std::span(media_->bytes).subspan(p.offset).begin());
    if (n < p.bytes.size())
    {
        torn_.push_back(p.offset);
    }
    pending_.erase(pending_.begin() + static_cast<std::ptrdiff_t>(index));
}

std::vector<std::uint64_t> memory_device::unpersisted() const
{
    const std::scoped_lock lock(scheduler_->mutex);
    auto out = torn_;
    for (const auto& p : pending_)
    {
        out.push_back(p.offset);
    }
    return out;
}

std::vector<std::uint64_t> memory_device::cut_into(
    media_image& target,
    power_cut_policy policy,
    std::uint64_t seed
) const
{
    const std::scoped_lock lock(scheduler_->mutex);
    require(target.bytes.size() == media_->bytes.size(), errc::invalid, "power-cut target size differs");
    std::vector<std::size_t> sizes;
    sizes.reserve(pending_.size());
    for (const auto& p : pending_)
    {
        sizes.push_back(p.bytes.size());
    }
    auto kept = cut_survivors(sizes, policy, seed);
    auto lost = torn_;
    for (std::size_t i = 0; i < pending_.size(); ++i)
    {
        const auto& p = pending_[i];
        std::copy_n(p.bytes.begin(), kept[i], std::span(target.bytes).subspan(p.offset).begin());
        if (kept[i] < p.bytes.size())
        {
            lost.push_back(p.offset);
        }
    }
    return lost;
}

std::shared_ptr<media_image> memory_device::crash_image(power_cut_policy policy, std::uint64_t seed) const
{
    const std::scoped_lock lock(scheduler_->mutex);
    auto image = std::make_shared<media_image>(*media_);
    cut_into(*image, policy, seed);
    return image;
}

void memory_device::flush()
{
    const std::scoped_lock lock(scheduler_->mutex);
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
    torn_.clear();
    if (f && f->fault == fault_kind::crash_after)
    {
        throw power_cut_event();
    }
}

std::vector<std::uint64_t> memory_device::power_cut(power_cut_policy policy, std::uint64_t seed)
{
    const std::scoped_lock lock(scheduler_->mutex);
    auto lost = cut_into(*media_, policy, seed);
    pending_.clear();
    torn_.clear();
    return lost;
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
