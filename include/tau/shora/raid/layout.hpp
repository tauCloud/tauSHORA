#pragma once
#include <tau/shora/base/base.hpp>

#include <optional>

namespace tau::shora
{
enum class raid_layout : std::uint8_t
{
    stripe = 0,
    mirror = 1,
    raid5 = 5,
    raid6 = 6,
    raid10 = 10
};

struct raid_config
{
    raid_layout layout = raid_layout::mirror;
    std::uint32_t members = 2;
    void validate() const;
    const char* name() const;
    std::uint32_t parity() const;
    std::uint32_t data_members() const;
};

// GF(2^8) kernels behind the parity layouts (polynomial 0x11d, generator 2; the on-disk format). They
// are public for the property tests and the benchmark.
std::uint8_t gf_mul(std::uint8_t a, std::uint8_t b);
// dest[i] ^= factor * src[i] for every i < src.size(); dest must be at least as long as src.
void gf_add_scaled(std::span<std::uint8_t> dest, std::span<const std::uint8_t> src, std::uint8_t factor);
// p = the XOR of the data shards and, unless q is empty, q = the sum of 2^j * data[j]. Every shard has
// p's length.
void gf_parity(
    std::span<const std::span<const std::uint8_t>> data,
    std::span<std::uint8_t> p,
    std::span<std::uint8_t> q
);

// Splits a payload into data shards (zero-padded) and appends the parity or mirror shards.
std::vector<byte_buffer> encode_shards(const raid_config& config, std::span<const std::uint8_t> payload);
// Rebuilds the payload from the first data_members() shards present, then checks the padding and every
// other shard present against it (errc::corrupt when they disagree); errc::unavailable when too few are
// present.
byte_buffer decode_shards(
    const raid_config& config,
    const std::vector<std::optional<byte_buffer>>& shards,
    std::size_t length
);
} // namespace tau::shora
