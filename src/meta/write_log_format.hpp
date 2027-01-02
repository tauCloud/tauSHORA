#pragma once
#include <tau/shora/meta/write_log.hpp>

namespace tau::shora::write_log::format_v5
{
using frame_index = std::deque<std::pair<anchor, digest>>;

anchor genesis(const binding& config);
digest common_digest(const binding& config, const head& value);
byte_buffer encode_head(const binding& config, const head& value, std::uint32_t leg, std::uint32_t bank);
std::optional<std::uint32_t> head_alignment(const byte_buffer& block);
std::optional<head> decode_head(
    const binding& config,
    const byte_buffer& block,
    std::uint32_t leg,
    std::uint32_t bank,
    unsigned copy = 0
);

std::uint64_t physical(const binding& config, std::uint64_t position);
byte_buffer read_exact(const storage_device& device, std::uint64_t offset, std::size_t length);

// Includes the next segment header and any PAD needed before the frame.
std::uint64_t frame_end(const binding& config, std::uint64_t previous, std::span<const item> items);

// Frames with one metadata item followed by complete pages.
std::uint64_t first_page(const binding& config, std::uint64_t end, std::span<const item> items);
inline constexpr std::size_t page_stride = 44 + block_bytes;

anchor encode(
    const binding& config,
    const head& durable,
    const anchor& previous,
    operation type,
    std::span<const item> items,
    std::vector<byte_buffer>& pending,
    frame_index& retained,
    byte_buffer& spare
);

// Scan from the older floor, if any. This also proves the relationship
// between adjacent generations interrupted during publication.
void scan(
    const binding& config,
    const storage_device& device,
    const head& start,
    const head& selected,
    const recovery_points& points,
    const visitor& visit = {},
    frame_index* retained = nullptr,
    std::optional<anchor> intermediate = {}
);
} // namespace tau::shora::write_log::format_v5
