#include <tau/shora/fs/shora_fs.hpp>

#include <algorithm>
#include <chrono>

namespace tau::shora
{
namespace
{
std::uint64_t used(const stripe_zone_report& zone)
{
    return zone.wp - zone.start;
}

std::uint64_t available(const stripe_zone_report& zone)
{
    return zone.capacity - used(zone);
}

// Even if every unwritten sector becomes live between turns, dead
// sectors cannot be reused until reset. Charge the entire tail.
bool half_dead(const stripe_zone_report& zone, std::uint64_t live)
{
    return live + available(zone) <= zone.capacity / 2;
}
} // namespace

// Update only after index publication. Rebuild on mount and verify the
// entire graph independently before every destructive operation.
void shora_fs::account(const extent& run, bool add)
{
    auto& sectors = live_.at(run.lba / zone_length_);
    auto bytes = run.physical();
    if (add)
    {
        proof_bytes_ += run.prefixes.capacity() * sizeof(std::uint32_t);
        sectors += bytes / array_.block_size();
        counters_.live += bytes;
    }
    else
    {
        proof_bytes_ -= run.prefixes.capacity() * sizeof(std::uint32_t);
        sectors -= bytes / array_.block_size();
        counters_.live -= bytes;
    }
}

std::vector<std::uint64_t> shora_fs::live_sectors() const
{
    std::vector<std::uint64_t> live(streams_.size());
    for (const auto& entry : nodes_)
    {
        for (const auto& part : entry.second.data)
        {
            const auto& run = part.second;
            live.at(run.lba / zone_length_) += run.physical() / array_.block_size();
        }
    }
    return live;
}

std::size_t shora_fs::reserve_zones(std::uint64_t free, std::uint64_t zone) const
{
    // Leave at least half the unallocated space for ordinary appends.
    // The last evacuation zone is protected even at high occupancy.
    if (streams_.size() < 4)
    {
        return 0;
    }
    return std::max<std::uint64_t>(1, std::min<std::uint64_t>({4, streams_.size() / 10, free / zone / 2}));
}

shora_fs::statistics shora_fs::stats() const
{
    auto result = counters_;
    auto zones = array_.report_volume(volume_);
    for (const auto& z : zones)
    {
        result.capacity += z.capacity * array_.block_size();
        result.written += used(z) * array_.block_size();
    }
    if (zones.size() >= 4)
    {
        auto zone = zones.front().capacity * array_.block_size();
        result.reserve =
            std::min(result.capacity - result.written, zone * reserve_zones(result.capacity - result.live, zone));
    }
    return result;
}

// Never lend more than half a zone, split the loan, or rely on garbage
// created by the incoming edit. The source must differ from the loan
// destination and fit even if the edit fails to publish.
std::optional<shora_fs::append> shora_fs::borrow(
    std::span<const std::uint8_t> bytes,
    const std::vector<stripe_zone_report>& zones
)
{
    if (zones.size() < 20 || bytes.size() > std::max(run_bytes, append_limit_))
    {
        return {};
    }
    auto dest = std::ranges::max_element(zones, {}, available);
    auto sectors = bytes.size() / array_.block_size();
    if (sectors + dest->capacity / 2 > available(*dest))
    {
        return {};
    }
    for (std::size_t i = 0; i < zones.size(); ++i)
    {
        const auto& source = zones[i];
        if (&source == &*dest)
        {
            continue;
        }
        if (available(source))
        {
            if (!incremental_gc() || !half_dead(source, live_[i]))
            {
                continue;
            }
            ++counters_.partial_loans;
        }
        else if (live_[i] > available(*dest) - sectors)
        {
            continue;
        }
        return append{dest->wp, bytes};
    }
    return {};
}

std::vector<shora_fs::append> shora_fs::place(std::span<const std::uint8_t> bytes, stream kind)
{
    const auto limits = array_.journal_layout();
    const auto floor = streams_.size() >= 4 ? 1U : 0U;
    std::size_t keep = floor;
    const auto active_limit = std::min(limits.logical_max_open, limits.logical_max_active);
    for (std::size_t attempt = 0; attempt <= streams_.size(); ++attempt)
    {
        auto zones = array_.report_volume(volume_);
        if (!attempt && streams_.size() >= 20)
        {
            auto zone = zones.front().capacity * array_.block_size();
            auto free = zone * zones.size() - counters_.live;
            keep = reserve_zones(free - std::min<std::uint64_t>(bytes.size(), free), zone);
        }
        std::vector<std::size_t> same;
        std::vector<std::size_t> other;
        std::vector<std::size_t> empty;
        for (std::size_t i = 0; i < zones.size(); ++i)
        {
            if (!used(zones[i]))
            {
                empty.push_back(i);
            }
            else if (available(zones[i]))
            {
                (streams_[i] == kind || streams_[i] == stream::unknown ? same : other).push_back(i);
            }
        }
        // Leave a complete evacuation target. Under pressure let either
        // stream use the other's tail before refusing a foreground write.
        if (empty.size() >= keep)
        {
            empty.resize(empty.size() - keep);
            if (!keep || active_limit < 3 || other.size() > 1)
            {
                same.insert(same.end(), other.begin(), other.end());
                other.clear();
            }
            same.insert(same.end(), empty.begin(), empty.end());
            same.insert(same.end(), other.begin(), other.end());
            auto left = bytes;
            std::vector<append> plan;
            for (auto i : same)
            {
                auto zone = zones[i];
                while (!left.empty() && available(zone))
                {
                    auto n = std::min<std::uint64_t>({left.size(), run_bytes, available(zone) * array_.block_size()});
                    plan.push_back({zone.wp, left.first(n)});
                    zone.wp += n / array_.block_size();
                    left = left.subspan(n);
                }
                if (left.empty())
                {
                    return plan;
                }
            }
        }
        if (!attempt)
        {
            ++counters_.pressure;
            auto space = stats();
            const auto budget = space.capacity - floor * (space.capacity / streams_.size());
            if (bytes.size() > budget || space.live > budget - bytes.size())
            {
                break;
            }
        }
        if (keep == floor)
        {
            // Charge at most one slice to the first placement attempt.
            // Replan from the new write pointers before considering a loan.
            if (!attempt && incremental_gc() && streams_.size() >= 20 && maintain_for(bytes.size()))
            {
                ++counters_.assists;
                continue;
            }
            if (auto extra = borrow(bytes, zones))
            {
                ++counters_.loans;
                counters_.borrowed_bytes += bytes.size();
                // A pipeline loan still needs individual checksum extents.
                std::vector<append> plan;
                auto pos = extra->lba;
                auto left = extra->bytes;
                while (!left.empty())
                {
                    auto piece = left.first(std::min<std::size_t>(left.size(), run_bytes));
                    plan.push_back({pos, piece});
                    left = left.subspan(piece.size());
                    pos += piece.size() / array_.block_size();
                }
                return plan;
            }
        }
        if (attempt == streams_.size())
        {
            break;
        }
        // Try one pass for the soft target. Retry with only the hard
        // reserve if no victim fits or pressure persists.
        const auto moved = counters_.relocated;
        const auto start = std::chrono::steady_clock::now();
        const bool collected = collect_batch(incremental_gc() ? 1 : 4);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        ++counters_.blocking_gc;
        const std::uint64_t us = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
        if (us > counters_.blocking_max_us)
        {
            counters_.blocking_max_us = us;
            counters_.blocking_request = bytes.size();
            counters_.blocking_moved = counters_.relocated - moved;
            counters_.blocking_free = counters_.blocking_tail = 0;
            for (const auto& zone : zones)
            {
                const auto tail = available(zone) * array_.block_size();
                counters_.blocking_free += tail;
                counters_.blocking_tail = std::max(counters_.blocking_tail, tail);
            }
        }
        if (!collected && keep == floor)
        {
            break;
        }
        keep = floor;
    }
    ++counters_.refused;
    throw error(errc::no_space, "insufficient append space after collection");
}

bool shora_fs::collect()
{
    return collect_batch(1);
}

bool shora_fs::collect_batch(std::size_t limit)
{
    require(limit && limit <= 4, errc::invalid, "invalid collection budget");
    return evacuate(limit, false);
}

bool shora_fs::maintain()
{
    return maintain_for(0);
}

bool shora_fs::maintain_for(std::uint64_t pending)
{
    if (!writable_ || streams_.size() < 4)
    {
        return false;
    }
    const auto space = stats();
    auto zone = space.capacity / streams_.size();
    // Start a few publications ahead of the floor. On small geometries
    // the pending window itself can be larger than that lead.
    auto lead = zone / 4;
    if (incremental_gc())
    {
        lead = streams_.size() < 20 ? zone / 3 : std::min<std::uint64_t>(zone / 16, 4 * append_limit_);
        lead = std::max(lead, std::min<std::uint64_t>(pending, append_limit_));
    }
    const auto ordinary = space.capacity - space.written - space.reserve;
    if (space.live >= space.written || ordinary > lead)
    {
        return false;
    }
    if (!incremental_gc())
    {
        return evacuate(4, true);
    }
    const auto start = std::chrono::steady_clock::now();
    if (!evacuate(1, true))
    {
        return false;
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    ++counters_.slices;
    counters_.early_slices += ordinary != 0;
    counters_.slice_max_us = std::max<std::uint64_t>(
        counters_.slice_max_us,
        std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()
    );
    return true;
}

bool shora_fs::evacuate(std::size_t limit, bool proactive)
{
    require(writable_, errc::read_only, "read-only filesystem");
    using timer = std::chrono::steady_clock;
    auto start = timer::now();
    auto zones = array_.report_volume(volume_);
    const auto& live = live_;
    const bool sliced = proactive && incremental_gc();
    const auto n = zones.size();
    std::vector<std::uint32_t> candidates;
    std::vector<std::uint32_t> victims;
    std::vector<std::size_t> target(n, n);
    std::vector<bool> receiving(n);
    std::multimap<std::uint64_t, std::size_t> tails;
    auto dead = [&](std::size_t i) { return used(zones[i]) - live[i]; };
    for (std::size_t i = 0; i < n; ++i)
    {
        require(live[i] <= used(zones[i]), errc::corrupt, "live extent beyond write pointer");
        // A short writable tail can strand the best source just before
        // a drain. Replan each turn and allow for the tail filling up.
        if (dead(i) && (!sliced || !live[i] || (half_dead(zones[i], live[i]) && (!available(zones[i]) || n >= 20))))
        {
            candidates.push_back(i);
        }
        if (available(zones[i]) && (!used(zones[i]) || live[i]))
        {
            tails.emplace(available(zones[i]), i);
        }
    }
    // Dead first, then maximum gain. Reserve each source's whole live
    // footprint in one tail. A destination cannot itself be a victim.
    std::ranges::sort(
        candidates,
        [&](auto a, auto b)
        {
            if ((live[a] == 0) != (live[b] == 0))
            {
                return !live[a];
            }
            return dead(a) == dead(b) ? a < b : dead(a) > dead(b);
        }
    );
    auto new_bands = array_.gc_band_budget(limit);
    std::uint64_t gain = 0;
    for (auto i : candidates)
    {
        if (receiving[i])
        {
            continue;
        }
        if (live[i])
        {
            auto dst = tails.lower_bound(live[i]);
            if (dst != tails.end() && dst->second == i)
            {
                ++dst;
            }
            if (dst == tails.end())
            {
                continue;
            }
            // Reusing a partially filled target or releasing a dead zone
            // needs no new physical allocation.
            if (!used(zones[dst->second]) && !receiving[dst->second])
            {
                if (!new_bands)
                {
                    continue;
                }
                --new_bands;
            }
            // Avoid paying for a marginal extra victim when the best one
            // will already return significantly more space.
            if (!victims.empty() && dead(i) < dead(victims.front()) / 2)
            {
                break;
            }
            auto dest = dst->second;
            receiving[dest] = true;
            target[i] = dest;
            auto left = dst->first - live[i];
            tails.erase(dst);
            if (left)
            {
                tails.emplace(left, dest);
            }
            auto [first, last] = tails.equal_range(available(zones[i]));
            auto self = std::find_if(first, last, [&](const auto& x) { return x.second == i; });
            if (self != last)
            {
                tails.erase(self);
            }
        }
        victims.push_back(i);
        gain += dead(i);
        if (victims.size() == limit)
        {
            break;
        }
    }
    if (victims.empty())
    {
        return false;
    }
    if (sliced && available(zones[victims.front()]) && live[victims.front()])
    {
        ++counters_.partial_slices;
    }

    struct reference
    {
        std::uint64_t owner;
        extent* run;
        std::uint32_t link;
        std::size_t dest;
        bool hot;
    };

    std::vector<reference> moves;
    for (auto& [ino, item] : nodes_)
    {
        for (auto it = item.data.begin(); it != item.data.end(); ++it)
        {
            auto dest = target[it->second.lba / zone_length_];
            if (dest == n)
            {
                continue;
            }
            auto next = std::next(it);
            moves.push_back(
                {ino,
                 &it->second,
                 next == item.data.end() ? none : next->second.slot,
                 dest,
                 recent(ino, it->second.offset / region_size)}
            );
        }
    }
    // Pack by temperature within each target and read in physical
    // order inside each class. Slot identities and links remain stable.
    std::ranges::sort(moves, {}, [](const reference& r) { return std::tuple{r.dest, r.hot, r.run->lba}; });
    for (std::size_t at = 0; at < moves.size();)
    {
        auto dest = moves[at].dest;
        auto& pos = zones[dest].wp;
        edit tx(*this);
        byte_buffer pack;
        std::vector<extent> replacements;
        auto begin = at;
        // A single destination FIFO permits the same ordered publication
        // as foreground writes. Bound metadata work for fragmented victims.
        auto budget = std::max(run_bytes, append_limit_);
        if (sliced)
        {
            budget = std::clamp<std::uint64_t>(zones[dest].capacity * array_.block_size() / 16, run_bytes, budget);
        }
        while (at < moves.size() && moves[at].dest == dest && at - begin < 256
               && pack.size() + moves[at].run->physical() <= budget)
        {
            auto& ref = moves[at++];
            auto next = *ref.run;
            const auto reading = timer::now();
            auto bytes = fetch(next);
            counters_.gc_read_us +=
                std::chrono::duration_cast<std::chrono::microseconds>(timer::now() - reading).count();
            next.lba = pos + pack.size() / array_.block_size();
            next.generation = zones[dest].generation;
            pack.insert(pack.end(), bytes.begin(), bytes.end());
            tx.put_extent(ref.owner, next, ref.link);
            replacements.push_back(std::move(next));
        }
        const append piece{pos, pack};
        const auto publishing = timer::now();
        tx.publish(std::span(&piece, 1));
        counters_.gc_publish_us +=
            std::chrono::duration_cast<std::chrono::microseconds>(timer::now() - publishing).count();
        for (std::size_t i = 0; i < replacements.size(); ++i)
        {
            auto& run = *moves[begin + i].run;
            account(run, false);
            run = std::move(replacements[i]);
            account(run, true);
        }
        pos += pack.size() / array_.block_size();
        counters_.relocated += pack.size();
        ++counters_.packed_writes;
        streams_[dest] = moves[at - 1].hot ? stream::hot : stream::cold;
        if (sliced && at < moves.size())
        {
            // Only the published index survives the turn. Drop all pointers
            // and replan from current mappings and write pointers next time.
            ++counters_.yields;
            counters_.move_us += std::chrono::duration_cast<std::chrono::microseconds>(timer::now() - start).count();
            return true;
        }
    }

    const auto moved = timer::now();
    const auto remaining = live_sectors();
    require(remaining == live_, errc::corrupt, "incorrect live sector accounting");
    for (auto i : victims)
    {
        require(!remaining[i], errc::corrupt, "collection left a live reference");
    }
    const auto barrier = array_.reset_volume_zones(volume_, victims, lease_);
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(timer::now() - moved);
    counters_.move_us += std::chrono::duration_cast<std::chrono::microseconds>(moved - start).count();
    counters_.barrier_us += barrier.count();
    counters_.reset_us += (elapsed - barrier).count();
    for (auto i : victims)
    {
        streams_[i] = stream::unknown;
    }
    ++counters_.batches;
    counters_.resets += victims.size();
    counters_.reclaimed += gain * array_.block_size();
    if (proactive)
    {
        ++counters_.proactive;
        counters_.proactive_resets += victims.size();
    }
    return true;
}
} // namespace tau::shora
