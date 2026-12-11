// RFC 0023 S1-14: the table-driven GF(2^8) parity against the old bit-by-bit code (parity_oracle.hpp).
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"
#include "parity_oracle.hpp"

#include <variant>

namespace tau::shora::test
{
namespace
{
using shard_set = std::vector<std::optional<byte_buffer>>;

byte_buffer random_bytes(std::mt19937& rng, std::size_t size)
{
    byte_buffer bytes(size);
    for (auto& b : bytes)
    {
        b = static_cast<std::uint8_t>(rng());
    }
    return bytes;
}

// A decode's result or the error code it failed with.
template <class F>
std::variant<byte_buffer, errc> outcome(F&& decode)
{
    try
    {
        return decode();
    }
    catch (const error& e)
    {
        return e.code;
    }
}

// Every configuration encode_shards accepts.
std::vector<raid_config> every_layout()
{
    std::vector<raid_config> configs{{raid_layout::mirror, 2}};
    for (std::uint32_t n = 1; n <= 10; ++n)
    {
        configs.push_back({raid_layout::stripe, n});
        if (n >= 3)
        {
            configs.push_back({raid_layout::raid5, n});
        }
        if (n >= 4)
        {
            configs.push_back({raid_layout::raid6, n});
        }
        if (n >= 4 && n % 2 == 0)
        {
            configs.push_back({raid_layout::raid10, n});
        }
    }
    return configs;
}
} // namespace

void raid_parity_kernels()
{
    std::mt19937 rng(1414); // NOLINT(bugprone-random-generator-seed): fixed seeds reproduce failures
    for (unsigned a = 0; a < 256; ++a)
    {
        for (unsigned b = 0; b < 256; ++b)
        {
            const auto x = static_cast<std::uint8_t>(a);
            const auto y = static_cast<std::uint8_t>(b);
            if (gf_mul(x, y) != parity_oracle::mul(x, y))
            {
                check(false, "GF multiplication matches the bit-by-bit oracle");
            }
        }
    }
    // Every factor, odd lengths and unaligned source and destination.
    for (unsigned factor = 0; factor < 256; ++factor)
    {
        const auto length = rng() % 300;
        const auto source = random_bytes(rng, length + 16);
        const auto offset = rng() % 16;
        const auto slice = std::span(source).subspan(offset, length);
        const byte_buffer src(slice.begin(), slice.end());
        auto dest = random_bytes(rng, length + 16);
        auto expected = dest;
        const auto at = 1 + rng() % 15;
        gf_add_scaled(std::span(dest).subspan(at, length), slice, factor);
        parity_oracle::add_scaled(std::span(expected).subspan(at, length), src, factor);
        check(dest == expected, "scaled add matches the oracle at every factor and alignment");
    }
    // P and Q of 1..10 unaligned data shards of odd lengths, against the oracle's generator rows.
    for (int round = 0; round < 200; ++round)
    {
        const auto k = 1 + rng() % 10;
        const auto n = round < 4 ? round : rng() % 777;
        std::vector<byte_buffer> storage;
        std::vector<std::span<const std::uint8_t>> data;
        storage.reserve(k);
        data.reserve(k);
        for (std::uint32_t j = 0; j < k; ++j)
        {
            storage.push_back(random_bytes(rng, n + 16));
            data.emplace_back(std::span(storage.back()).subspan(rng() % 16, n));
        }
        auto p = random_bytes(rng, n + 16);
        auto q = random_bytes(rng, n + 16);
        const auto p_at = rng() % 16;
        const auto q_at = rng() % 16;
        gf_parity(data, std::span(p).subspan(p_at, n), std::span(q).subspan(q_at, n));
        for (std::uint32_t m = k; m < k + 2; ++m)
        {
            byte_buffer expected(n);
            const auto r = parity_oracle::row(m, k);
            for (std::uint32_t j = 0; j < k; ++j)
            {
                parity_oracle::add_scaled(expected, byte_buffer(data[j].begin(), data[j].end()), r[j]);
            }
            const auto out = m == k ? std::span(p).subspan(p_at, n) : std::span(q).subspan(q_at, n);
            check(std::ranges::equal(expected, out), "P and Q match the oracle for unaligned shards of every width");
        }
        byte_buffer p_only(n);
        gf_parity(data, p_only, {});
        check(std::ranges::equal(p_only, std::span(p).subspan(p_at, n)), "P alone matches P with Q");
    }
}

void raid_parity_properties()
{
    std::mt19937 rng(2718); // NOLINT(bugprone-random-generator-seed): fixed seeds reproduce failures
    for (const auto& config : every_layout())
    {
        const auto k = config.data_members();
        for (std::size_t length : {std::size_t{0}, std::size_t{1}, std::size_t{k} * 64, std::size_t{rng() % 2048}})
        {
            // An unaligned payload, possibly not a multiple of k, so the last data shard has padding.
            const auto buffer = random_bytes(rng, length + 16);
            const auto payload = std::span(buffer).subspan(1 + rng() % 15, length);
            const byte_buffer expected(payload.begin(), payload.end());
            const auto shards = encode_shards(config, payload);
            const auto oracle = parity_oracle::encode_shards(config, payload);
            check(shards == oracle, "every shard is identical to the oracle's (the on-disk format)");
            // Every pattern of up to parity() erasures (both copies of one RAID10 pair excepted), each
            // also with one byte of a shard still present flipped.
            const auto members = config.members;
            for (std::uint32_t mask = 0; mask < (1U << members); ++mask)
            {
                const auto lost = static_cast<std::uint32_t>(std::popcount(mask));
                if (lost > config.parity() + 1)
                {
                    continue;
                }
                const auto pairs = members / 2;
                const bool sufficient =
                    config.layout == raid_layout::raid10 ? (mask & (mask >> pairs)) == 0 : lost <= config.parity();
                shard_set from_oracle(oracle.begin(), oracle.end());
                shard_set from_new(shards.begin(), shards.end());
                for (std::uint32_t i = 0; i < members; ++i)
                {
                    if (mask & (1U << i))
                    {
                        from_oracle[i].reset();
                        from_new[i].reset();
                    }
                }
                const auto a = outcome([&] { return decode_shards(config, from_oracle, length); });
                const auto b = outcome([&] { return parity_oracle::decode_shards(config, from_new, length); });
                check(a == b, "new and oracle decodes agree on each other's shards");
                const auto* decoded = std::get_if<byte_buffer>(&a);
                check(static_cast<bool>(decoded) == sufficient, "exactly the patterns within the budget decode");
                check(!decoded || *decoded == expected, "erasure reconstruction returns the payload");
                if (!length || lost == members)
                {
                    continue;
                }
                auto damaged = from_new;
                auto victim = static_cast<std::uint32_t>(rng() % members);
                while (!damaged[victim])
                {
                    victim = (victim + 1) % members;
                }
                // Flip a padding byte of the last data shard sometimes; it must stay zero.
                const auto padded = victim == k - 1 && std::size_t{k} * damaged[victim]->size() > length;
                const auto at = padded && rng() % 2 ? damaged[victim]->size() - 1 : rng() % damaged[victim]->size();
                (*damaged[victim])[at] ^= static_cast<std::uint8_t>(1 + rng() % 255);
                check(
                    outcome([&] { return decode_shards(config, damaged, length); })
                        == outcome([&] { return parity_oracle::decode_shards(config, damaged, length); }),
                    "new and oracle decodes classify a damaged shard alike"
                );
            }
        }
    }
}
} // namespace tau::shora::test
