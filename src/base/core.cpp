// The freestanding part of the base module; scripts/check_core.py builds it with -fno-exceptions -fno-rtti.
#include <tau/shora/base/core.hpp>

#include <array>
#include <cstdint>
#include <span>
#if defined(__x86_64__)
#include <cstring>

#include <nmmintrin.h>
#endif

namespace tau::shora
{
namespace
{
constexpr auto table = []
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

#if defined(__x86_64__)
// Three independent CRC instructions can be in flight. Leave just
// two words of a 4 KiB page for the serial loop.
constexpr std::size_t lane = 1360;

// Advance an uncomplemented CRC by one lane of zeros. CRC32C is
// linear, so tabulate the contribution from each byte of the state.
constexpr auto advance = []
{
    std::array<std::array<std::uint32_t, 256>, 4> result{};
    for (unsigned bit = 0; bit < 32; ++bit)
    {
        auto crc = 1U << bit;
        for (std::size_t i = 0; i < lane; ++i)
        {
            crc = (crc >> 8) ^ table[crc & 255U];
        }
        auto& row = result[bit / 8];
        const auto mask = 1U << (bit % 8);
        for (unsigned i = 0; i < mask; ++i)
        {
            row[i + mask] = row[i] ^ crc;
        }
    }
    return result;
}();

std::uint32_t shift(std::uint64_t crc)
{
    return advance[0][crc & 255U] ^ advance[1][(crc >> 8) & 255U] ^ advance[2][(crc >> 16) & 255U]
           ^ advance[3][(crc >> 24) & 255U];
}

__attribute__((target("sse4.2"))) std::uint32_t hardware_crc32c(
    std::uint32_t previous,
    std::span<const std::uint8_t> bytes
)
{
    std::uint64_t crc = ~previous;
    while (bytes.size() >= 3 * lane)
    {
        std::uint64_t second = 0;
        std::uint64_t third = 0;
        for (std::size_t i = 0; i < lane; i += sizeof(std::uint64_t))
        {
            std::uint64_t a;
            std::uint64_t b;
            std::uint64_t c;
            std::memcpy(&a, bytes.data() + i, sizeof(a));
            std::memcpy(&b, bytes.data() + lane + i, sizeof(b));
            std::memcpy(&c, bytes.data() + 2 * lane + i, sizeof(c));
            crc = _mm_crc32_u64(crc, a);
            second = _mm_crc32_u64(second, b);
            third = _mm_crc32_u64(third, c);
        }
        crc = shift(shift(crc) ^ second) ^ third;
        bytes = bytes.subspan(3 * lane);
    }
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
} // namespace

std::uint32_t crc32c(std::span<const std::uint8_t> data)
{
    return extend_crc32c(0, data);
}

std::uint32_t extend_crc32c(std::uint32_t previous, std::span<const std::uint8_t> data)
{
#if defined(__x86_64__)
    if (__builtin_cpu_supports("sse4.2"))
    {
        return hardware_crc32c(previous, data);
    }
#endif
    std::uint32_t crc = ~previous;
    for (auto byte : data)
    {
        crc = (crc >> 8) ^ table[(crc ^ byte) & 255U];
    }
    return ~crc;
}
} // namespace tau::shora
