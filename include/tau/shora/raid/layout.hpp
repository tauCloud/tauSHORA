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

std::vector<byte_buffer> encode_shards(const raid_config& config, std::span<const std::uint8_t> payload);
byte_buffer decode_shards(
    const raid_config& config,
    const std::vector<std::optional<byte_buffer>>& shards,
    std::size_t length
);
} // namespace tau::shora
