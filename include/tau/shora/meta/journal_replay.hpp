#pragma once
// Replay of the metadata journal (RFC 0023 4.6 step 4): every entry of a merged group is validated
// against the replay state and then applied through a replay_sink, in LSN and entry order. The core
// validates and sequences; the owner (stripe_array) holds the state and implements the sink. Part of
// the freestanding core (D11): it never throws or allocates, so sink callbacks must not throw either.
#include <tau/shora/meta/journal_format.hpp>

namespace tau::shora::journal_replay
{
inline constexpr std::uint32_t no_band = UINT32_MAX;
inline constexpr std::uint32_t no_owner = UINT32_MAX;

// The geometry entries are checked against.
struct replay_limits
{
    std::uint32_t zones = 0;        // logical zones
    std::uint32_t width = 0;        // members: shard CRCs per stripe
    std::uint32_t bands = 0;        // physical zones of a member
    std::uint32_t stripes = 0;      // stripes of a full zone
    std::uint32_t stripe_bytes = 0; // data bytes of a stripe; a tail is shorter
    std::uint32_t block_size = 0;   // a tail is a multiple of it
    std::uint32_t indexes = 0;      // index directory entries: an index_delta names one by ordinal
    std::uint32_t max_context = 0;  // bytes an index context may hold (paged_index::max_context)
};

// What the replay state holds for one zone before an entry applies.
struct zone_state
{
    std::uint64_t generation = 0;
    std::uint32_t sealed = 0;
    std::uint32_t band = no_band;
    std::uint32_t tail_length = 0;
};

struct replay_sink
{
    status (*state)(void* context, std::uint32_t zone, zone_state& out) = nullptr;
    // The zone owning `band` in the replay state, or no_owner.
    std::uint32_t (*band_owner)(void* context, std::uint32_t band) = nullptr;
    // Applies the fields and the tail of a validated zone_delta; its sums follow. An append patch
    // (tail_offset > 0) extends the replayed tail, and the sink checks tail_crc_after on the result.
    status (*zone)(void* context, const journal_format::zone_delta_view& delta) = nullptr;
    // The shard CRCs of stripes [first, first + sums.size() / width) of `zone`, whole stripes only.
    status (*sums)(void* context, std::uint32_t zone, std::uint32_t first, std::span<const std::uint32_t> sums) =
        nullptr;
    // Applies a validated index_delta (S1-7e): the sink rebuilds the context with
    // journal_format::patch_context, which checks context_crc_after, and checks the keys against the
    // index. Without it an index_delta is errc::unsupported.
    status (*index)(void* context, const journal_format::index_delta_view& delta) = nullptr;
    void* context = nullptr;
};

// The largest zone_delta entry the geometry allows (header included): a full zone's sums and a tail
// one block short of a stripe. It must fit an empty group (S1-7c refuses such geometries).
result<std::uint64_t> max_zone_delta_bytes(const replay_limits& limits) noexcept;

// Applies one group's payload. A zone_delta must name a zone and its width, follow the replay state
// (generation_before and sealed_before), keep within the zone and the band range, take only a band
// that no other zone owns, carry a state that is never open, and a tail below a stripe, in whole
// blocks, either replaced (CRC checked here) or appended at the replayed length. An index_delta must
// name an index of the directory and keep its context within max_context. Violations are
// errc::corrupt; unknown entry types and index deltas without a sink are errc::unsupported. Entries
// before a failure have been applied.
status apply(
    std::span<const std::uint8_t> payload,
    std::uint32_t entry_count,
    const replay_limits& limits,
    const replay_sink& sink
) noexcept;
} // namespace tau::shora::journal_replay
