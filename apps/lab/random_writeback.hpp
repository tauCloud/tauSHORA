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
    explicit random_writeback(block_volume& block)
        : block_(block)
    {
        require(!per_request_durability, errc::unsupported, "volatile write-back disabled in durable builds");
        addresses_.reserve(capacity);
        data_.reserve(capacity * page);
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
            // A zone boundary or GC can prevent an atomic joined append.
            for (std::size_t i = 0; i < addresses_.size(); ++i)
            {
                block_.write(addresses_[i], std::span(data_).subspan(i * page, page));
            }
        }
        addresses_.clear();
        data_.clear();
        failed_ = false;
    }

    void poll(clock::time_point now = clock::now())
    {
        if (pending() && now >= deadline_)
        {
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
        if (addresses_.size() == capacity || now >= deadline_)
        {
            drain();
        }
    }
};
} // namespace tau::shora::lab
