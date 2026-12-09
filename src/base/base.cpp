#include <tau/shora/base/base.hpp>

#include <cstdint>

namespace tau::shora
{
std::uint64_t checked_add(std::uint64_t a, std::uint64_t b)
{
    return value_or_throw(try_add(a, b));
}

std::uint64_t checked_mul(std::uint64_t a, std::uint64_t b)
{
    return value_or_throw(try_mul(a, b));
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
