#pragma once
// The freestanding part of the base module (decision D11, RFC 0023 section 9): byte-size literals,
// error codes, CRC32C and overflow-checked arithmetic that returns a result. Shared-core code includes
// this header, result.hpp and byte_io.hpp instead of base.hpp. They never throw, never allocate, and
// scripts/check_core.py builds them with -fno-exceptions -fno-rtti.
#include <tau/shora/base/result.hpp>

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <type_traits>
#include <utility>

namespace tau::shora
{
// Byte-size literals such as 64_KiB and 1_MiB. They are std::size_t, so size
// arithmetic never runs in int first.
consteval std::size_t operator""_KiB(unsigned long long n)
{
    return static_cast<std::size_t>(n) * 1024U;
}

consteval std::size_t operator""_MiB(unsigned long long n)
{
    return static_cast<std::size_t>(n) * 1024U * 1024U;
}

consteval std::size_t operator""_GiB(unsigned long long n)
{
    return static_cast<std::size_t>(n) * 1024U * 1024U * 1024U;
}

enum class errc
{
    invalid,
    bounds,
    corrupt,
    unavailable,
    no_space,
    resource,
    read_only,
    unsupported,
    io
};

// Extend a finalized CRC32C with another span. Pass zero for an empty prefix.
std::uint32_t extend_crc32c(std::uint32_t previous, std::span<const std::uint8_t> data);
std::uint32_t crc32c(std::span<const std::uint8_t> data);

constexpr result<std::uint64_t> try_add(std::uint64_t a, std::uint64_t b) noexcept
{
    if (b > std::numeric_limits<std::uint64_t>::max() - a)
    {
        return fail(errc::bounds, "integer addition overflow");
    }
    return a + b;
}

constexpr result<std::uint64_t> try_sub(std::uint64_t a, std::uint64_t b) noexcept
{
    if (b > a)
    {
        return fail(errc::bounds, "integer subtraction underflow");
    }
    return a - b;
}

constexpr result<std::uint64_t> try_mul(std::uint64_t a, std::uint64_t b) noexcept
{
    if (a != 0 && b > std::numeric_limits<std::uint64_t>::max() / a)
    {
        return fail(errc::bounds, "integer multiplication overflow");
    }
    return a * b;
}

namespace detail
{
// The signed and unsigned integer types std::in_range accepts: not bool and not the character types.
template <class T>
concept standard_integer =
    std::integral<T> && !std::is_same_v<std::remove_cv_t<T>, bool> && !std::is_same_v<std::remove_cv_t<T>, char>
    && !std::is_same_v<std::remove_cv_t<T>, wchar_t> && !std::is_same_v<std::remove_cv_t<T>, char8_t>
    && !std::is_same_v<std::remove_cv_t<T>, char16_t> && !std::is_same_v<std::remove_cv_t<T>, char32_t>;
} // namespace detail

// Converts between integer types, failing instead of wrapping or truncating.
template <detail::standard_integer To, detail::standard_integer From>
constexpr result<To> try_narrow(From value) noexcept
{
    if (!std::in_range<To>(value))
    {
        return fail(errc::bounds, "integer conversion out of range");
    }
    return static_cast<To>(value);
}
} // namespace tau::shora
