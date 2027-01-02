#pragma once
#include <tau/shora/device/device.hpp>

#include <algorithm>
#include <array>
#include <vector>

namespace tau::shora::detail
{
// RAID10 shards in (primary, member byte offset) order. Keep a short
// run on one head. Split a long run once, then queue consecutive pieces
// on each copy. The caller issues at most one piece per drive per wave.
struct scan_piece
{
    std::size_t first, count;
};

template <class Shard>
auto scan_plan(
    const std::vector<Shard>& shards,
    std::size_t pairs,
    std::size_t unit,
    std::uint64_t band_bytes = UINT64_MAX
)
{
    std::array<std::vector<scan_piece>, 10> lanes;
    std::array<std::size_t, 10> cost{};
    const auto limit = member_transfer / unit;
    const auto append = [&](std::size_t member, std::size_t pos, std::size_t count)
    {
        // Approximate one seek as 2.5 MiB at 250 MiB/s.
        cost[member] += count * unit + 2560_KiB;
        while (count)
        {
            const auto n = std::min(limit, count);
            lanes[member].push_back({pos, n});
            pos += n;
            count -= n;
        }
    };
    for (std::size_t i = 0; i < shards.size();)
    {
        const auto m = shards[i].primary;
        auto stop = i + 1;
        while (stop < shards.size() && shards[stop].primary == m && shards[stop].at == shards[stop - 1].at + unit
               && shards[stop].at / band_bytes == shards[i].at / band_bytes)
        {
            ++stop;
        }
        const auto n = stop - i;
        if (n > limit)
        {
            append(m, i, n / 2);
            append(m + pairs, i + n / 2, n - n / 2);
        }
        else
        {
            append(cost[m] <= cost[m + pairs] ? m : m + pairs, i, n);
        }
        i = stop;
    }
    return lanes;
}
} // namespace tau::shora::detail
