#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace tau::shora
{
using byte_buffer = std::vector<std::uint8_t>;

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

class error : public std::runtime_error
{
public:
    errc code;

    error(errc c, const std::string& message)
        : std::runtime_error(message)
        , code(c)
    {
    }
};

inline void require(bool condition, errc c, const std::string& message)
{
    if (!condition)
    {
        throw error(c, message);
    }
}

// Returns the contained value, or throws error(code, message) when there is none.
template <class T>
T& require_value(std::optional<T>& value, errc code, const char* message)
{
    if (!value)
    {
        throw error(code, message);
    }
    return *value;
}

template <class T>
const T& require_value(const std::optional<T>& value, errc code, const char* message)
{
    if (!value)
    {
        throw error(code, message);
    }
    return *value;
}

// A temporary optional yields its value by move, so the result cannot dangle.
template <class T>
T require_value(std::optional<T>&& value, errc code, const char* message)
{
    if (!value)
    {
        throw error(code, message);
    }
    return *std::move(value);
}

// Runs `f` and returns its result, or no value when it throws tau::shora::error.
// Replica scans use it: an unreadable or invalid copy is simply not a candidate.
template <class F>
auto try_or_none(F&& f) -> std::optional<std::invoke_result_t<F>>
{
    try
    {
        return std::forward<F>(f)();
    }
    catch (const error&)
    {
        return std::nullopt;
    }
}

std::uint64_t checked_add(std::uint64_t a, std::uint64_t b);
std::uint64_t checked_mul(std::uint64_t a, std::uint64_t b);
std::uint32_t crc32c(std::span<const std::uint8_t> data);

struct encoder
{
    byte_buffer bytes;
    void u8(std::uint8_t v);
    void u32(std::uint32_t v);
    void u64(std::uint64_t v);
    void blob(std::span<const std::uint8_t> v);
    void string(const std::string& v);
};

struct decoder
{
    std::span<const std::uint8_t> bytes;
    std::size_t pos = 0;
    std::uint8_t u8();
    std::uint32_t u32();
    std::uint64_t u64();
    byte_buffer blob(std::size_t maximum = 1_MiB);
    std::string string();
    void end() const;
};

byte_buffer frame(std::span<const std::uint8_t> payload);
byte_buffer unframe(std::span<const std::uint8_t> record);
std::string json_quote(const std::string& s);
} // namespace tau::shora
