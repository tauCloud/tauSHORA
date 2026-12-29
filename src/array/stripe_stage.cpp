// RAID journal patch staging (RFC 0040). No persistent layout and no replay.
#include "stripe_internal.hpp"

#include <array>
#include <ranges>

namespace tau::shora
{
namespace
{
constexpr std::size_t page = 4_KiB;

// direct_cache_file accepts at most 64 KiB per operation. First-fit reuse
// may fragment a patch, so coalesce only adjacent physical pages.
std::size_t run_length(std::span<const std::size_t> slots, std::size_t first)
{
    std::size_t n = 1;
    while (n * page < 64_KiB && first + n < slots.size() && slots[first + n] == slots[first] + n)
    {
        ++n;
    }
    return n;
}
} // namespace

stripe_array::stripe_spool::stripe_spool(std::shared_ptr<storage_device> device)
    : device_(std::move(device))
    , writer_(device_->try_acquire_writer())
    , capacity_(device_->size() / page)
{
    require(capacity_ && device_->size() % page == 0, errc::invalid, "invalid native stripe staging size");
    require(writer_ != nullptr, errc::resource, "native stripe staging device unavailable for exclusive use");
}

stripe_array::stripe_spool::patch::~patch()
{
    const std::scoped_lock lock(owner.gate_);
    for (auto slot : std::views::reverse(slots))
    {
        owner.next_[slot] = std::exchange(owner.free_, slot);
    }
    owner.used_ -= slots.size();
}

stripe_array::stripe_spool::result stripe_array::stripe_spool::reserve(
    std::shared_ptr<patch>& target,
    std::size_t length
)
{
    const std::scoped_lock lock(gate_);
    if (error_ || corrupt_)
    {
        return result::offline;
    }
    if (!target)
    {
        target = std::make_shared<patch>(*this);
    }
    auto& p = *target;
    const auto count = (length + page - 1) / page;
    require(p.length <= length, errc::invalid, "native stripe patch shrank without replacement");
    if (count - p.slots.size() > capacity_ - used_)
    {
        return result::full;
    }
    p.slots.reserve(count);
    while (p.slots.size() < count)
    {
        auto slot = free_;
        if (slot == SIZE_MAX)
        {
            slot = next_.size();
            next_.push_back(SIZE_MAX);
        }
        else
        {
            free_ = next_[slot];
        }
        p.slots.push_back(slot);
        ++used_;
    }
    peak_ = std::max(used_, peak_);
    p.length = length;
    return used_ >= capacity_ - capacity_ / 4 ? result::pressure : result::staged;
}

void stripe_array::stripe_spool::write(patch& p, std::span<const std::uint8_t> bytes)
{
    // A busy scratch device must not serialize unrelated writes. A later
    // append can catch up the whole missing suffix. Until then a racing
    // capture has the identical bytes in its immutable read view.
    std::unique_lock io(io_, std::try_to_lock);
    if (!io)
    {
        ++busy_;
        return;
    }
    if (error_ || corrupt_ || p.written >= bytes.size())
    {
        return;
    }
    // A newer transfer can extend p.slots in parallel with this one. Copy
    // only this version's slot IDs while the allocator is locked.
    constexpr std::size_t max_pages = 512_KiB / page; // native stripe limit
    std::array<std::size_t, max_pages> slots{};
    const auto count = (bytes.size() + page - 1) / page;
    {
        const std::scoped_lock lock(gate_);
        require(count <= slots.size() && count <= p.slots.size(), errc::invalid, "invalid stripe stage reservation");
        std::copy_n(p.slots.begin(), count, slots.begin());
    }

    // Rewrite the last incomplete page from the current read view on
    // sub-page appends. No read-modify-write of untrusted scratch data.
    for (auto first = p.written / page; first < count;)
    {
        const auto n = run_length(std::span(slots).first(count), first);
        auto data = bytes.subspan(first * page);
        const auto length = n * page;
        byte_buffer padded(data.size() < length ? length : 0);
        if (!padded.empty())
        {
            std::ranges::copy(data, padded.begin());
            data = padded;
        }
        try
        {
            ++writes_;
            device_->write(slots[first] * page, data.first(length));
        }
        catch (...)
        {
            error_ = true;
            return;
        }
        first += n;
    }
    staged_ += bytes.size() - p.written;
    p.written = bytes.size();
}

byte_buffer stripe_array::stripe_spool::load(const patch& source, std::span<const std::uint8_t> expected)
{
    require(source.length == expected.size(), errc::corrupt, "native staged journal patch length mismatch");
    std::unique_lock io(io_, std::try_to_lock);
    if (!io || source.written != source.length)
    {
        busy_ += !io ? 1 : 0;
        return {expected.begin(), expected.end()};
    }
    byte_buffer bytes;
    bytes.reserve(source.length);
    for (std::size_t first = 0; first < source.slots.size() && !error_ && !corrupt_;)
    {
        const auto n = run_length(source.slots, first);
        byte_buffer part;
        try
        {
            ++reads_;
            part = device_->read(source.slots[first] * page, n * page);
        }
        catch (...)
        {
            error_ = true;
            break;
        }
        const auto count = std::min(n * page, source.length - first * page);
        if (part.size() != n * page
            || !std::ranges::equal(std::span(part).first(count), expected.subspan(first * page, count)))
        {
            corrupt_ = true;
            break;
        }
        bytes.insert(bytes.end(), part.begin(), part.begin() + static_cast<std::ptrdiff_t>(count));
        first += n;
    }
    if (error_ || corrupt_)
    {
        // Never combine a trusted prefix with an unverified suffix.
        bytes.assign(expected.begin(), expected.end());
    }
    return bytes;
}

void stripe_array::stripe_spool::sample(stripe_concurrency_stats& stats) const
{
    const std::scoped_lock lock(gate_);
    stats.stripe_stage_used_bytes = used_ * page;
    stats.stripe_stage_peak_bytes = peak_ * page;
    stats.stripe_staged_bytes = staged_;
    stats.stripe_stage_reads = reads_;
    stats.stripe_stage_writes = writes_;
    stats.stripe_stage_errors = error_;
    stats.stripe_stage_corrupt = corrupt_;
    stats.stripe_stage_busy = busy_;
}
} // namespace tau::shora
