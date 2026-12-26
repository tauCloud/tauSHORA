#pragma once

#include <tau/shora/base/base.hpp>

#include <array>
#include <memory>

namespace tau::shora::detail
{
// Disposable, direct-mapped CRC32C hints. The key is a page in this
// particular volume view, qualified by the native zone generation.
// A logical checksum interval can span two physical cache lines.
class split_cache
{
    static constexpr std::size_t page = 4_KiB, width = 16;

    struct line
    {
        std::uint64_t block = 0, generation = 0;
        std::array<std::uint32_t, width> crc{};
        std::uint16_t valid = 0;
    };

    std::unique_ptr<line[]> lines_;
    std::size_t count_ = 0;

public:
    enum class result
    {
        hit,
        miss,
        rejected
    };

    bool enabled() const
    {
        return count_ != 0;
    }

    std::size_t configure(std::size_t bytes)
    {
        const auto count = bytes / sizeof(line);
        require(!bytes || (count && bytes <= 1024_MiB), errc::bounds, "invalid split cache size");
        lines_ = count ? std::make_unique<line[]>(count) : nullptr;
        count_ = count;
        return count * sizeof(line);
    }

    // No allocations after successful publication. A collision evicts
    // only hints. Incomplete pages never provide a proof.
    void put(std::uint64_t first, std::uint64_t generation, std::uint32_t crc) const noexcept
    {
        if (!count_)
        {
            return;
        }
        const auto block = first / width;
        auto& item = lines_[block % count_];
        if (item.block != block || item.generation != generation)
        {
            item.block = block;
            item.generation = generation;
            item.valid = 0;
        }
        const auto slot = first % width;
        item.crc[slot] = crc;
        item.valid |= 1U << slot;
    }

    void remember(std::uint64_t first, std::uint64_t generation, std::span<const std::uint8_t> bytes) const noexcept
    {
        if (!count_)
        {
            return;
        }
        while (bytes.size() >= page)
        {
            put(first++, generation, crc32c(bytes.first(page)));
            bytes = bytes.subspan(page);
        }
    }

    // states.front() and expected are the two existing extent checkpoints.
    // No intermediate checkpoint is trusted before the entire interval folds
    // back to expected. The caller must discard all output on miss/rejection.
    template <class Advance>
    result resolve(
        std::uint64_t first,
        std::uint64_t generation,
        std::span<std::uint32_t> states,
        std::uint32_t expected,
        Advance advance
    ) const
    {
        if (!count_ || states.size() < 2 || states.size() > width + 1)
        {
            return result::miss;
        }
        for (std::size_t i = 1; i < states.size(); ++i, ++first)
        {
            const auto block = first / width;
            const auto slot = first % width;
            const auto& item = lines_[block % count_];
            if (item.block != block || item.generation != generation || !(item.valid & (1U << slot)))
            {
                return result::miss;
            }
            states[i] = advance(states[i - 1], page) ^ item.crc[slot];
        }
        return states.back() == expected ? result::hit : result::rejected;
    }
};
} // namespace tau::shora::detail
