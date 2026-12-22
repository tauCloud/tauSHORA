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
#if defined(__x86_64__)
__attribute__((
    target("sse4.2")
)) static std::uint32_t hardware_crc32c(std::uint32_t previous, std::span<const std::uint8_t> bytes)
{
    std::uint64_t crc = ~previous;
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
    std::uint32_t crc = ~previous;
    for (auto byte : data)
    {
        crc = (crc >> 8) ^ table[(crc ^ byte) & 255U];
    }
    return ~crc;
}
} // namespace tau::shora
