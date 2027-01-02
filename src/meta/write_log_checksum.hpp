#pragma once

#include <tau/shora/meta/write_log.hpp>

#include <algorithm>
#include <bit>
#include <cstring>
#include <initializer_list>
#ifdef __x86_64__
#include <wmmintrin.h>
#endif

namespace tau::shora::write_log::format_v5
{
namespace polynomial
{
using block = std::array<std::uint8_t, 16>;
using input = std::span<const std::uint8_t>;
using parts = std::initializer_list<input>;

struct lane
{
    std::uint64_t low, high;
};

inline lane load(input data)
{
    lane value{};
    if constexpr (std::endian::native == std::endian::little)
    {
        std::memcpy(&value, data.data(), 16);
    }
    else
    {
        for (unsigned i = 0; i < 8; ++i)
        {
            value.low |= std::uint64_t{data[i]} << (8 * i);
            value.high |= std::uint64_t{data[8 + i]} << (8 * i);
        }
    }
    return value;
}

// Multiply by x^128 modulo x^128 + x^a + x^b + x^c + 1, then add
// the next block. a second fold consumes at most ten overflow bits.
template <unsigned a, unsigned b, unsigned c>
inline lane fold(lane value, lane next)
{
    auto product = [](std::uint64_t x) { return x ^ (x << a) ^ (x << b) ^ (x << c); };
    auto carry = [](std::uint64_t x) { return (x >> (64 - a)) ^ (x >> (64 - b)) ^ (x >> (64 - c)); };
    return {
        product(value.low) ^ product(carry(value.high)) ^ next.low,
        product(value.high) ^ carry(value.low) ^ next.high
    };
}

struct state
{
    lane first{1, 0}, second{1, 0};

    void portable(input data)
    {
        while (!data.empty())
        {
            auto word = load(data);
            first = fold<7, 2, 1>(first, word);
            second = fold<10, 5, 2>(second, word);
            data = data.subspan(16);
        }
    }

#ifdef __x86_64__
    __attribute__((target("pclmul"))) static __m128i step(__m128i x, __m128i k, __m128i next)
    {
        const auto high = _mm_clmulepi64_si128(x, k, 1);
        const auto low = _mm_clmulepi64_si128(x, k, 0);
        return _mm_xor_si128(
            _mm_xor_si128(low, _mm_slli_si128(high, 8)),
            _mm_xor_si128(next, _mm_clmulepi64_si128(high, k, 1))
        );
    }

    __attribute__((target("pclmul"))) void accelerated(input data)
    {
        auto a = std::bit_cast<__m128i>(first);
        auto b = std::bit_cast<__m128i>(second);
        while (!data.empty())
        {
            __m128i word;
            std::memcpy(&word, data.data(), 16);
            a = step(a, _mm_cvtsi64_si128(0x87), word);
            b = step(b, _mm_cvtsi64_si128(0x425), word);
            data = data.subspan(16);
        }
        first = std::bit_cast<lane>(a);
        second = std::bit_cast<lane>(b);
    }
#endif
};

template <auto consume>
inline digest sum(parts pieces)
{
    state value;
    block tail{};
    std::size_t used = 0;
    for (auto data : pieces)
    {
        if (used)
        {
            auto n = std::min(16 - used, data.size());
            std::copy_n(data.begin(), n, tail.begin() + used);
            data = data.subspan(n);
            used += n;
            if (used < 16)
            {
                continue;
            }
            (value.*consume)(tail);
            used = 0;
        }
        auto n = data.size() / 16 * 16;
        if (n)
        {
            (value.*consume)(data.first(n));
        }
        data = data.subspan(n);
        std::ranges::copy(data, tail.begin());
        used = data.size() % 16;
    }
    tail[used] = 0x80;
    std::fill(tail.begin() + used + 1, tail.end(), 0);
    (value.*consume)(tail);
    digest result{};
    auto* out = result.data();
    for (auto word : {value.first.low, value.first.high, value.second.low, value.second.high})
    {
        for (unsigned i = 0; i < 8; ++i)
        {
            *out++ = static_cast<std::uint8_t>(word >> (8 * i));
        }
    }
    return result;
}
} // namespace polynomial

inline digest checksum(polynomial::parts pieces)
{
#ifdef __x86_64__
    if (__builtin_cpu_supports("pclmul"))
    {
        return polynomial::sum<&polynomial::state::accelerated>(pieces);
    }
#endif
    return polynomial::sum<&polynomial::state::portable>(pieces);
}
} // namespace tau::shora::write_log::format_v5
