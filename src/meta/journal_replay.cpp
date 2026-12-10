// Journal replay validation and sequencing (RFC 0023 4.6 step 4). Part of the freestanding core;
// scripts/check_core.py builds it with -fno-exceptions -fno-rtti.
#include <tau/shora/meta/journal_replay.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace tau::shora::journal_replay
{
namespace jf = journal_format;

namespace
{
// zone u32, generations 2 x u64, state u8, band u32, sealed 2 x u32, width u32, tail fields 4 x u32.
constexpr std::uint64_t zone_delta_fixed_bytes = 53;
constexpr std::uint8_t state_closed = 3; // zone_state::closed
constexpr std::uint8_t state_full = 4;   // zone_state::full
// Sums are handed to the sink in whole stripes through this buffer.
constexpr std::size_t sum_chunk = 256;

status apply_zone(std::span<const std::uint8_t> body, const replay_limits& limits, const replay_sink& sink) noexcept
{
    TAU_SHORA_TRY_ASSIGN(const auto delta, jf::decode_zone_delta(body));
    const auto& f = delta.fields;
    if (f.zone >= limits.zones || f.width != limits.width)
    {
        return fail(errc::corrupt, "zone_delta names no zone of this array");
    }
    // Open states are journaled as closed (4.3).
    if (f.state_after > state_full || (f.state_after != 0 && f.state_after < state_closed))
    {
        return fail(errc::corrupt, "zone_delta state is invalid");
    }
    zone_state before;
    TAU_SHORA_TRY(sink.state(sink.context, f.zone, before));
    if (f.generation_before != before.generation || f.sealed_before != before.sealed)
    {
        return fail(errc::corrupt, "zone_delta does not follow the replayed zone");
    }
    if (f.sealed_after > limits.stripes || (f.sealed_after != 0 && f.band_after == no_band))
    {
        return fail(errc::corrupt, "zone_delta seals stripes outside its zone");
    }
    // Ownership is the sink's to check once the transaction ends (S1-8a1).
    if (f.band_after != no_band && f.band_after >= limits.bands)
    {
        return fail(errc::corrupt, "zone_delta band is out of range");
    }
    if (f.tail_length_after >= limits.stripe_bytes || f.tail_length_after % limits.block_size != 0
        || f.tail_offset % limits.block_size != 0)
    {
        return fail(errc::corrupt, "zone_delta tail is not whole blocks below a stripe");
    }
    if (f.state_after == 0 && (f.sealed_after != 0 || f.tail_length_after != 0))
    {
        return fail(errc::corrupt, "zone_delta leaves data in an empty zone");
    }
    if (f.tail_offset == 0)
    {
        if (crc32c(delta.tail_patch) != f.tail_crc_after)
        {
            return fail(errc::corrupt, "zone_delta tail checksum mismatch");
        }
    }
    else if (f.tail_offset != before.tail_length)
    {
        // The codec already refuses an append to a tail that the same delta replaces.
        return fail(errc::corrupt, "zone_delta appends at a different tail length");
    }
    TAU_SHORA_TRY(sink.zone(sink.context, delta));
    std::array<std::uint32_t, sum_chunk> buffer{};
    const std::size_t per_call = sum_chunk / f.width * f.width;
    auto stripe = f.sealed_base();
    for (std::size_t at = 0; at < delta.sums.size();)
    {
        const auto n = delta.sums.size() - at < per_call ? delta.sums.size() - at : per_call;
        for (std::size_t i = 0; i < n; ++i)
        {
            buffer[i] = delta.sums[at + i];
        }
        TAU_SHORA_TRY(sink.sums(sink.context, f.zone, stripe, std::span(buffer).first(n)));
        stripe += static_cast<std::uint32_t>(n / f.width);
        at += n;
    }
    return {};
}
} // namespace

result<std::uint64_t> max_zone_delta_bytes(const replay_limits& limits) noexcept
{
    if (limits.stripe_bytes < limits.block_size || limits.block_size == 0)
    {
        return fail(errc::invalid, "invalid replay geometry");
    }
    TAU_SHORA_TRY_ASSIGN(const auto shards, try_mul(limits.stripes, limits.width));
    TAU_SHORA_TRY_ASSIGN(const auto sums, try_mul(shards, sizeof(std::uint32_t)));
    TAU_SHORA_TRY_ASSIGN(const auto fixed, try_add(jf::entry_header_bytes + zone_delta_fixed_bytes, sums));
    return try_add(fixed, limits.stripe_bytes - limits.block_size);
}

status apply(
    std::span<const std::uint8_t> payload,
    std::uint32_t entry_count,
    const replay_limits& limits,
    const replay_sink& sink,
    bool transaction_end
) noexcept
{
    if (limits.width == 0 || limits.width > jf::max_members || limits.block_size == 0)
    {
        return fail(errc::invalid, "invalid replay geometry");
    }
    if (sink.state == nullptr || sink.zone == nullptr || sink.sums == nullptr || sink.end_transaction == nullptr)
    {
        return fail(errc::invalid, "incomplete replay sink");
    }
    jf::entry_reader reader(payload, entry_count);
    while (!reader.done())
    {
        TAU_SHORA_TRY_ASSIGN(const auto entry, reader.next());
        if (entry.type == jf::entry_type::zone_delta)
        {
            TAU_SHORA_TRY(apply_zone(entry.body, limits, sink));
            continue;
        }
        TAU_SHORA_TRY_ASSIGN(const auto delta, jf::decode_index_delta(entry.body));
        if (sink.index == nullptr)
        {
            return fail(errc::unsupported, "index_delta replay is not supported by this array");
        }
        if (delta.index_slot >= limits.indexes)
        {
            return fail(errc::corrupt, "index_delta names no index of this array");
        }
        if (delta.context_length_after > limits.max_context)
        {
            return fail(errc::corrupt, "index_delta context exceeds its bound");
        }
        TAU_SHORA_TRY(sink.index(sink.context, delta));
    }
    TAU_SHORA_TRY(reader.finish());
    if (transaction_end)
    {
        return sink.end_transaction(sink.context);
    }
    return {};
}
} // namespace tau::shora::journal_replay
