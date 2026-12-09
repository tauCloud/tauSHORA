#pragma once
// Non-throwing little-endian readers and writers over caller-provided buffers, for shared-core codecs
// (RFC 0023 section 9). They use the encoding of encoder and decoder in base.hpp: integers are
// little-endian and a blob is a u32 length followed by that many bytes. A call that fails leaves the
// position unchanged. Part of the freestanding core.
#include <tau/shora/base/core.hpp>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

namespace tau::shora
{
class byte_reader
{
    // Defined before its callers: clang cannot constant-evaluate a member template defined later in
    // the class.
    template <class T>
    constexpr result<T> little_endian() noexcept
    {
        if (sizeof(T) > remaining())
        {
            return fail(errc::corrupt, "truncated record");
        }
        T value = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i)
        {
            value |= static_cast<T>(static_cast<T>(bytes_[position_ + i]) << (8 * i));
        }
        position_ += sizeof(T);
        return value;
    }

public:
    constexpr byte_reader() noexcept = default;

    constexpr explicit byte_reader(std::span<const std::uint8_t> bytes) noexcept
        : bytes_(bytes)
    {
    }

    constexpr std::size_t position() const noexcept
    {
        return position_;
    }

    constexpr std::size_t remaining() const noexcept
    {
        return bytes_.size() - position_;
    }

    constexpr result<std::uint8_t> u8() noexcept
    {
        return little_endian<std::uint8_t>();
    }

    constexpr result<std::uint16_t> u16() noexcept
    {
        return little_endian<std::uint16_t>();
    }

    constexpr result<std::uint32_t> u32() noexcept
    {
        return little_endian<std::uint32_t>();
    }

    constexpr result<std::uint64_t> u64() noexcept
    {
        return little_endian<std::uint64_t>();
    }

    // The next `count` bytes, as a view into the input.
    constexpr result<std::span<const std::uint8_t>> bytes(std::size_t count) noexcept
    {
        if (count > remaining())
        {
            return fail(errc::corrupt, "truncated record");
        }
        auto out = bytes_.subspan(position_, count);
        position_ += count;
        return out;
    }

    // A u32 length and that many bytes, as a view into the input. A length above `maximum` is corrupt.
    constexpr result<std::span<const std::uint8_t>> blob(std::size_t maximum) noexcept
    {
        auto start = position_;
        auto length = u32();
        if (!length)
        {
            return length.error();
        }
        if (*length > maximum || *length > remaining())
        {
            position_ = start;
            return fail(errc::corrupt, "invalid blob length");
        }
        return bytes(*length);
    }

    constexpr status skip(std::size_t count) noexcept
    {
        if (count > remaining())
        {
            return fail(errc::corrupt, "truncated record");
        }
        position_ += count;
        return {};
    }

    // Fails when bytes are left over.
    constexpr status end() const noexcept
    {
        if (remaining() != 0)
        {
            return fail(errc::corrupt, "trailing record bytes");
        }
        return {};
    }

private:
    std::span<const std::uint8_t> bytes_;
    std::size_t position_ = 0;
};

class byte_writer
{
    // Defined before its callers: clang cannot constant-evaluate a member template defined later in
    // the class.
    template <class T>
    constexpr status little_endian(T v) noexcept
    {
        if (sizeof(T) > remaining())
        {
            return fail(errc::bounds, "output buffer too small");
        }
        for (std::size_t i = 0; i < sizeof(T); ++i)
        {
            buffer_[position_++] = static_cast<std::uint8_t>(v >> (8 * i));
        }
        return {};
    }

public:
    constexpr byte_writer() noexcept = default;

    constexpr explicit byte_writer(std::span<std::uint8_t> buffer) noexcept
        : buffer_(buffer)
    {
    }

    constexpr std::size_t position() const noexcept
    {
        return position_;
    }

    constexpr std::size_t remaining() const noexcept
    {
        return buffer_.size() - position_;
    }

    // The bytes written so far.
    constexpr std::span<const std::uint8_t> written() const noexcept
    {
        return buffer_.first(position_);
    }

    constexpr status u8(std::uint8_t v) noexcept
    {
        return little_endian(v);
    }

    constexpr status u16(std::uint16_t v) noexcept
    {
        return little_endian(v);
    }

    constexpr status u32(std::uint32_t v) noexcept
    {
        return little_endian(v);
    }

    constexpr status u64(std::uint64_t v) noexcept
    {
        return little_endian(v);
    }

    constexpr status bytes(std::span<const std::uint8_t> v) noexcept
    {
        if (v.size() > remaining())
        {
            return fail(errc::bounds, "output buffer too small");
        }
        for (auto byte : v)
        {
            buffer_[position_++] = byte;
        }
        return {};
    }

    // A u32 length and the bytes, as decoder::blob and byte_reader::blob read them.
    constexpr status blob(std::span<const std::uint8_t> v) noexcept
    {
        if (v.size() > std::numeric_limits<std::uint32_t>::max())
        {
            return fail(errc::bounds, "blob too large");
        }
        if (remaining() < sizeof(std::uint32_t) || v.size() > remaining() - sizeof(std::uint32_t))
        {
            return fail(errc::bounds, "output buffer too small");
        }
        TAU_SHORA_TRY(u32(static_cast<std::uint32_t>(v.size())));
        return bytes(v);
    }

    constexpr status zeros(std::size_t count) noexcept
    {
        if (count > remaining())
        {
            return fail(errc::bounds, "output buffer too small");
        }
        for (std::size_t i = 0; i < count; ++i)
        {
            buffer_[position_++] = 0;
        }
        return {};
    }

private:
    std::span<std::uint8_t> buffer_;
    std::size_t position_ = 0;
};
} // namespace tau::shora
