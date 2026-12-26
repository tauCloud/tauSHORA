#pragma once
// The hosted part of the base module: exceptions, allocating codecs and the bridge from results.
// Shared-core code includes core.hpp, result.hpp and byte_io.hpp instead (RFC 0023 section 9).
#include <tau/shora/base/core.hpp>
#include <tau/shora/base/result.hpp>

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

// Successful checks on long literals should not allocate a temporary
// string. Keep the same error construction and dynamic-string overload.
template <std::size_t length>
inline void require(bool condition, errc c, const char (&message)[length])
{
    if (!condition)
    {
        throw error(c, message);
    }
}

// Converts a core result at the boundary of code that still throws: returns the value, or throws
// error(code, message) for a failure.
template <class T>
T value_or_throw(result<T> r)
{
    if (!r)
    {
        throw error(r.code(), r.message());
    }
    if constexpr (!std::is_void_v<T>)
    {
        return std::move(r).value();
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

// Throwing forms of try_add and try_mul.
std::uint64_t checked_add(std::uint64_t a, std::uint64_t b);
std::uint64_t checked_mul(std::uint64_t a, std::uint64_t b);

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
