#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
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

std::uint64_t checked_add(std::uint64_t a, std::uint64_t b);
std::uint64_t checked_mul(std::uint64_t a, std::uint64_t b);
std::uint32_t crc32c(std::span<const std::uint8_t> bytes);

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
std::string json_quote(const std::string& text);
} // namespace tau::shora
