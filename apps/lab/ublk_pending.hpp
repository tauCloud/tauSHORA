#pragma once
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <span>
#include <vector>

#include <linux/ublk_cmd.h>

namespace tau::shora::lab
{
inline constexpr int deferred_io = INT32_MIN;

struct completion
{
    int result = 0;
    std::uint64_t append = 0;
};

inline bool block_conflicts(const ublksrv_io_desc& earlier, const ublksrv_io_desc& later)
{
    auto mutates = [](const auto& io)
    {
        auto op = io.op_flags & 0xff;
        return op == UBLK_IO_OP_WRITE || op == UBLK_IO_OP_DISCARD || op == UBLK_IO_OP_WRITE_ZEROES;
    };
    // Do not let a stream of small writes consume every freed slot while an
    // earlier large mutation waits for its complete reservation.
    if (mutates(earlier) && mutates(later))
    {
        return true;
    }
    if (!mutates(earlier) && !mutates(later))
    {
        return false;
    }
    if (!earlier.nr_sectors || !later.nr_sectors)
    {
        return false;
    }
    return earlier.start_sector <= later.start_sector ? later.start_sector - earlier.start_sector < earlier.nr_sectors
                                                      : earlier.start_sector - later.start_sector < later.nr_sectors;
}

// Indices into the ready prefix, in physical append order. Only disjoint
// writes can move; every returned tag completes after the same durable root.
inline std::vector<std::size_t> plan_block_writes(
    std::span<const unsigned> tags,
    const ublksrv_io_desc* descriptors,
    unsigned request_blocks,
    unsigned join_blocks,
    unsigned scatter_blocks
)
{
    const auto flags = descriptors[tags.front()].op_flags;
    std::vector<std::size_t> order;
    std::size_t best = 0;
    std::uint64_t total = 0;
    std::uint64_t first = UINT64_MAX;
    std::uint64_t end = 0;
    for (std::size_t i = 0; i < tags.size(); ++i)
    {
        const auto& io = descriptors[tags[i]];
        if ((io.op_flags & 0xff) != UBLK_IO_OP_WRITE || ((io.op_flags ^ flags) & ~UBLK_IO_F_FUA) || !io.nr_sectors
            || io.start_sector % 8 || io.nr_sectors % 8 || io.nr_sectors / 8 > request_blocks
            || io.start_sector > UINT64_MAX - io.nr_sectors
            || total + io.nr_sectors > static_cast<std::uint64_t>(join_blocks) * 8)
        {
            break;
        }
        auto overlaps = [&](std::size_t j)
        {
            const auto& prior = descriptors[tags[j]];
            return io.start_sector < prior.start_sector + prior.nr_sectors
                   && prior.start_sector < io.start_sector + io.nr_sectors;
        };
        if (std::any_of(order.begin(), order.end(), overlaps))
        {
            break;
        }
        order.push_back(i);
        first = std::min<std::uint64_t>(first, io.start_sector);
        end = std::max<std::uint64_t>(end, io.start_sector + io.nr_sectors);
        total += io.nr_sectors;
        if (end - first == total || total <= static_cast<std::uint64_t>(scatter_blocks) * 8)
        {
            best = order.size();
        }
    }
    order.resize(best);
    std::sort(
        order.begin(),
        order.end(),
        [&](auto a, auto b) { return descriptors[tags[a]].start_sector < descriptors[tags[b]].start_sector; }
    );
    return order;
}

// One observed fetch-order pass. Retain owned deferred requests; let disjoint
// operations pass, but never a conflicting operation or a following flush.
// Stop must fail all owned requests before the caller asks Linux to stop a device.
template <class Stop, class Ready, class Conflict, class Execute, class Complete>
bool drain_pending(
    std::vector<unsigned>& pending,
    const ublksrv_io_desc* descriptors,
    Stop stop,
    Ready ready,
    Conflict conflict,
    Execute execute,
    Complete complete,
    bool* replan = nullptr
)
{
    if (replan)
    {
        *replan = false;
    }
    bool submitted = false;
    std::vector<unsigned> deferred;
    for (auto it = pending.begin(); it != pending.end();)
    {
        auto tag = *it;
        const auto& io = descriptors[tag];
        auto stopping = stop();
        if (!stopping && (io.op_flags & 0xff) == UBLK_IO_OP_FLUSH && !deferred.empty())
        {
            break;
        }
        bool overlaps =
            std::any_of(deferred.begin(), deferred.end(), [&](auto prior) { return conflict(descriptors[prior], io); });
        if (!stopping && (overlaps || !ready(io)))
        {
            deferred.push_back(tag);
            ++it;
            continue;
        }
        auto result = stopping ? completion{-EIO, 0} : execute(tag, io);
        if (result.result == deferred_io)
        {
            deferred.push_back(tag);
            ++it;
            continue;
        }
        // A scatter batch can straddle a packed segment. Return the head
        // write promptly and let the next prefix try joining again. Never
        // split a pass with deferred predecessors, or the stop drain.
        const bool split = replan && !stopping && !submitted && deferred.empty() && pending.size() > 1
                           && (io.op_flags & 0xff) == UBLK_IO_OP_WRITE && io.nr_sectors >= 128;
        complete(tag, io, result);
        submitted = true;
        it = pending.erase(it);
        if (split)
        {
            *replan = true;
            break;
        }
    }
    return submitted;
}
} // namespace tau::shora::lab
