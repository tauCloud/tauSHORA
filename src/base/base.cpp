#include <tau/shora/base/base.hpp>

#include <array>
#include <limits>
#if defined(__x86_64__)
#include <cstring>

#include <nmmintrin.h>
#endif

namespace tau::shora
{
std::uint64_t checked_add(std::uint64_t a, std::uint64_t b)
{
    require(b <= UINT64_MAX - a, errc::bounds, "integer addition overflow");
    return a + b;
}

std::uint64_t checked_mul(std::uint64_t a, std::uint64_t b)
{
    require(a == 0 || b <= UINT64_MAX / a, errc::bounds, "integer multiplication overflow");
    return a * b;
}
#if defined(__x86_64__)
__attribute__((target("sse4.2"))) static std::uint32_t hardware_crc32c(std::span<const std::uint8_t> bytes)
{
    std::uint64_t crc = UINT32_MAX;
    while (bytes.size() >= sizeof(std::uint64_t))
    {
        std::uint64_t word;
        std::memcpy(&word, bytes.data(), sizeof(word));
        crc = _mm_crc32_u64(crc, word);
        bytes = bytes.subspan(sizeof(word));
    }
    for (auto b : bytes)
    {
        crc = _mm_crc32_u8(static_cast<std::uint32_t>(crc), b);
    }
    return ~static_cast<std::uint32_t>(crc);
}
#endif
std::uint32_t crc32c(std::span<const std::uint8_t> data)
{
#if defined(__x86_64__)
    if (__builtin_cpu_supports("sse4.2"))
    {
        return hardware_crc32c(data);
    }
#endif
    static constexpr auto table = []
    {
        std::array<std::uint32_t, 256> values{};
        for (std::uint32_t i = 0; i < values.size(); ++i)
        {
            auto v = i;
            for (unsigned bit = 0; bit < 8; ++bit)
            {
                v = (v >> 1) ^ ((v & 1) ? 0x82f63b78U : 0U);
            }
            values[i] = v;
        }
        return values;
    }();
    std::uint32_t crc = ~0U;
    for (auto byte : data)
    {
        crc = (crc >> 8) ^ table[(crc ^ byte) & 255U];
    }
    return ~crc;
}

void encoder::u8(std::uint8_t v)
{
    bytes.push_back(v);
}

void encoder::u32(std::uint32_t v)
{
    for (int i = 0; i < 4; ++i)
    {
        u8(static_cast<std::uint8_t>(v >> (8 * i)));
    }
}

void encoder::u64(std::uint64_t v)
{
    for (int i = 0; i < 8; ++i)
    {
        u8(static_cast<std::uint8_t>(v >> (8 * i)));
    }
}

void encoder::blob(std::span<const std::uint8_t> v)
{
    require(v.size() <= UINT32_MAX, errc::bounds, "blob too large");
    u32(static_cast<std::uint32_t>(v.size()));
    bytes.insert(bytes.end(), v.begin(), v.end());
}

void encoder::string(const std::string& v)
{
    blob({reinterpret_cast<const std::uint8_t*>(v.data()), v.size()});
}

std::uint8_t decoder::u8()
{
    require(pos < bytes.size(), errc::corrupt, "truncated record");
    return bytes[pos++];
}

std::uint32_t decoder::u32()
{
    std::uint32_t v = 0;
    for (int i = 0; i < 4; ++i)
    {
        v |= static_cast<std::uint32_t>(u8()) << (8 * i);
    }
    return v;
}

std::uint64_t decoder::u64()
{
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i)
    {
        v |= static_cast<std::uint64_t>(u8()) << (8 * i);
    }
    return v;
}

byte_buffer decoder::blob(std::size_t max)
{
    auto n = u32();
    require(n <= max && n <= bytes.size() - pos, errc::corrupt, "invalid blob length");
    byte_buffer out(bytes.begin() + pos, bytes.begin() + pos + n);
    pos += n;
    return out;
}

std::string decoder::string()
{
    auto b = blob(256);
    return {b.begin(), b.end()};
}

void decoder::end() const
{
    require(pos == bytes.size(), errc::corrupt, "trailing record bytes");
}

byte_buffer frame(std::span<const std::uint8_t> payload)
{
    encoder e;
    e.u32(0x54415553);
    e.u32(1);
    e.blob(payload);
    e.u32(crc32c(e.bytes));
    return e.bytes;
}

byte_buffer unframe(std::span<const std::uint8_t> record)
{
    decoder d{record};
    require(d.u32() == 0x54415553 && d.u32() == 1, errc::corrupt, "unknown record format");
    auto b = d.blob();
    auto end = d.pos;
    require(d.u32() == crc32c(record.first(end)), errc::corrupt, "record checksum mismatch");
    return b;
}

std::string json_quote(const std::string& s)
{
    const char* hex = "0123456789abcdef";
    std::string out = "\"";
    for (unsigned char c : s)
    {
        if (c == '"' || c == '\\')
        {
            out += '\\';
            out += static_cast<char>(c);
        }
        else if (c < 32)
        {
            out += "\\u00";
            out += hex[c >> 4];
            out += hex[c & 15];
        }
        else
        {
            out += static_cast<char>(c);
        }
    }
    return out + '"';
}
} // namespace tau::shora
