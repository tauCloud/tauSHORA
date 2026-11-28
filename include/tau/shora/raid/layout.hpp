#pragma once
#include <tau/shora/base/base.hpp>
#include <optional>

namespace tau::shora {
enum class Layout : std::uint8_t { stripe = 0, mirror = 1, raid5 = 5, raid6 = 6, raid10 = 10 };
struct RaidConfig {
    Layout layout = Layout::mirror;
    std::uint32_t members = 2;
    void validate() const;
    const char* name() const;
    std::uint32_t parity() const;
    std::uint32_t data_members() const;
};
std::vector<Bytes> encode_shards(const RaidConfig& config, std::span<const std::uint8_t> payload);
Bytes decode_shards(const RaidConfig& config, const std::vector<std::optional<Bytes>>& shards, std::size_t length);
}
