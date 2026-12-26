#pragma once

#include <tau/shora/base/base.hpp>

#include <algorithm>
#include <new>

namespace tau::shora
{
// One forward stream for the entire mount, protected by the same guard as
// reads and writes. The consumer uses its view before the guard is dropped.
class fs_read_ahead
{
public:
    struct statistics
    {
        std::uint64_t fills = 0, hits = 0, served = 0, fallbacks = 0;
        std::size_t peak = 0;
    };

    explicit fs_read_ahead(std::size_t limit)
        : limit_(limit)
    {
    }

    statistics stats() const noexcept
    {
        return stats_;
    }

    void invalidate(std::uint64_t ino)
    {
        if (ino_ == ino)
        {
            reset();
        }
    }

    template <class Load, class Consume>
    void read(
        std::uint64_t ino,
        std::uint64_t handle,
        std::uint64_t offset,
        std::size_t length,
        Load load,
        Consume consume
    )
    {
        if (!limit_ || !length)
        {
            consume(load(length));
            return;
        }
        const bool sequential = ino_ == ino && handle_ == handle && next_ == offset;
        if (sequential && length <= data_.size() - used_)
        {
            auto hit = std::span<const std::uint8_t>(data_).subspan(used_, length);
            used_ += length;
            next_ += length;
            ++stats_.hits;
            stats_.served += length;
            consume(hit);
            return;
        }
        reset();
        byte_buffer bytes;
        // Fetch a whole number of requests. A corrupt or unreadable future
        // extent must not make a valid demand read fail.
        if (sequential && length <= limit_ / 2)
        {
            try
            {
                bytes = load(limit_ / length * length);
            }
            catch (const error&)
            {
                ++stats_.fallbacks;
                bytes = load(length);
            }
            catch (const std::bad_alloc&)
            {
                ++stats_.fallbacks;
                bytes = load(length);
            }
        }
        else
        {
            bytes = load(length);
        }

        auto count = std::min(bytes.size(), length);
        if (count == length)
        {
            ino_ = ino;
            handle_ = handle;
            next_ = offset + count;
        }
        // The staging overlay can grow a vector geometrically. Only retain
        // a buffer when its allocation, including unused capacity, fits.
        if (bytes.size() > count && bytes.capacity() <= limit_)
        {
            data_ = std::move(bytes);
            used_ = count;
            ++stats_.fills;
            stats_.peak = std::max(stats_.peak, data_.capacity());
            consume(std::span<const std::uint8_t>(data_).first(count));
            return;
        }
        consume(std::span<const std::uint8_t>(bytes).first(count));
    }

private:
    std::size_t limit_, used_ = 0;
    std::uint64_t ino_ = 0, handle_ = 0, next_ = 0;
    byte_buffer data_;
    statistics stats_;

    void reset()
    {
        ino_ = handle_ = next_ = used_ = 0;
        byte_buffer{}.swap(data_);
    }
};
} // namespace tau::shora
