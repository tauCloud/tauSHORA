#pragma once
// Single-queue, standalone conventional export only. Completion accepts an
// ordinary 4 KiB write into bounded volatile RAM. Only the volume can persist it.
#include <tau/shora/block/block_volume.hpp>

#include <algorithm>
#include <chrono>

namespace tau::shora::lab
{
class random_writeback
{
    using clock = std::chrono::steady_clock;
    static constexpr auto capacity = block_volume::max_scattered_blocks;
    static constexpr auto page = block_volume::block_size;

    block_volume& block_;
    std::vector<std::uint64_t> addresses_;
    byte_buffer data_;
    clock::time_point deadline_{};
    bool failed_ = false;

public:
    struct counters
    {
        std::uint64_t staged = 0, drains = 0, timed = 0, full = 0, fallback = 0;
        std::uint64_t gc_steps = 0, gc_copies = 0, gc_reclaimed = 0;
    };

private:
    counters counts_;

public:
    counters stats() const
    {
        return counts_;
    }

    explicit random_writeback(block_volume& block)
        : block_(block)
    {
        require(!per_request_durability, errc::unsupported, "volatile write-back disabled in durable builds");
        addresses_.reserve(capacity);
        data_.reserve(static_cast<std::size_t>(capacity) * page);
    }

    bool pending() const
    {
        return !addresses_.empty();
    }

    bool failed() const
    {
        return failed_;
    }

    void drain()
    {
        require(!failed_, errc::io, "earlier translated write-back failed");
        if (!pending())
        {
            return;
        }
        // Never retry an ambiguous publication. A failed acknowledged write
        // fails the export and every later barrier, including clean shutdown.
        failed_ = true;
        if (!block_.try_join_write(addresses_.front(), data_, addresses_))
        {
            ++counts_.fallback;
            // A zone boundary or GC can prevent an atomic joined append.
            for (std::size_t i = 0; i < addresses_.size(); ++i)
            {
                while (!block_.try_write(addresses_[i], std::span(data_).subspan(i * page, page)))
                {
                    const auto step = block_.step_gc();
                    ++counts_.gc_steps;
                    counts_.gc_copies += step.copied;
                    counts_.gc_reclaimed += step.reclaimed;
                }
            }
        }
        ++counts_.drains;
        addresses_.clear();
        data_.clear();
        failed_ = false;
    }

    void poll(clock::time_point now = clock::now())
    {
        if (pending() && now >= deadline_)
        {
            ++counts_.timed;
            drain();
        }
    }

    void stage(std::uint64_t lba, std::span<const std::uint8_t> bytes, clock::time_point now = clock::now())
    {
        require(!failed_ && block_.writable(), errc::io, "write-back unavailable");
        require(lba < block_.blocks() && bytes.size() == page, errc::bounds, "invalid write-back block");
        if (std::ranges::find(addresses_, lba) != addresses_.end())
        {
            drain();
        }
        if (!pending())
        {
            deadline_ = now + std::chrono::milliseconds(2);
        }
        addresses_.push_back(lba);
        data_.insert(data_.end(), bytes.begin(), bytes.end());
        ++counts_.staged;
        if (addresses_.size() == capacity || now >= deadline_)
        {
            if (addresses_.size() == capacity)
            {
                ++counts_.full;
            }
            else
            {
                ++counts_.timed;
            }
            drain();
        }
    }
};
} // namespace tau::shora::lab
