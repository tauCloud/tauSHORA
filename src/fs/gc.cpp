#include "history.hpp"
#include "staging.hpp"

#include <algorithm>
#include <chrono>
#include <deque>
#include <new>
#include <tuple>
#include <utility>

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

shora_fs::reference_audit::reference_audit(const shora_fs& fs, evacuation_hints hints)
    : live(fs.streams_.size())
    , next(std::move(hints))
    , scan{fs.transaction_, (fs.high_ + 31ULL) / 32}
{
    if (next.source != SIZE_MAX)
    {
        cap = std::min<std::uint64_t>(fs.live_[next.source] / fs.sectors_, evacuation_hints::limit);
        try
        {
            next.pending.reserve(cap);
            ordered.reserve(cap);
        }
        catch (const std::bad_alloc&)
        {
            next.source = SIZE_MAX;
        }
    }
}

void shora_fs::reference_audit::add(const shora_fs& fs, std::uint64_t ino, const extent& run)
{
    const auto zone = run.lba / fs.zone_length_;
    live.at(zone) += run.physical() / fs.array_.block_size();
    // Keep counting even when the optional prediction fills up.
    if (zone == next.source)
    {
        if (ordered.size() == cap)
        {
            next.source = SIZE_MAX;
        }
        else
        {
            ordered.emplace_back(fs.recent(ino, run.offset / region_size), run.lba % fs.zone_length_, ino, run.offset);
        }
    }
}

void shora_fs::reference_audit::finish()
{
    if (next.source != SIZE_MAX)
    {
        std::ranges::sort(ordered, std::greater<>());
        for (const auto& [hot, position, ino, offset] : ordered)
        {
            next.pending.emplace_back(ino, offset);
        }
    }
}

std::vector<std::uint64_t> shora_fs::live_sectors(evacuation_hints* next) const
{
    reference_audit audit(*this, next ? std::move(*next) : evacuation_hints{});
    for (const auto& [ino, item] : nodes_)
    {
        if (item.tree_root != none)
        {
            walk_tree(item, [&](const extent& run) { audit.add(*this, ino, run); });
        }
        for (const auto& part : item.extents())
        {
            const auto& run = part.second;
            audit.live.at(run.lba / zone_length_) += run.physical() / array_.block_size();
        }
    }
    if (catalogue_)
    {
        audit_keeps(audit.live);
    }
    if (next)
    {
        audit.finish();
        *next = std::move(audit.next);
    }
    return std::move(audit.live);
}

// Only a background pass over a single sealed victim can defer release.
// No scan state is installed during a probe, so any exception forces
// the next attempt to begin at the current root.
std::optional<std::vector<std::uint64_t>> shora_fs::audit_before_reset(
    std::size_t source,
    std::uint64_t generation,
    bool background,
    evacuation_hints& next
)
{
    if (!stage_ || !stage_->audit_nodes)
    {
        return live_sectors(&next);
    }
    auto audit = std::move(stage_->audit);
    if (audit
        && (audit->scan.transaction != transaction_ || audit->source != source || audit->generation != generation
            || audit->live.size() != live_.size()))
    {
        ++counters_.gc_audit_invalidations;
        ++stage_->audit_discards;
        audit.reset();
    }
    const bool sliced = background && source != SIZE_MAX && high_ > stage_->audit_nodes
                        && stage_->audit_discards < staging::max_audit_discards && staging_busy()
                        && staged_collection();
    if (audit)
    {
        ++counters_.gc_audit_resumes;
    }
    else if (sliced)
    {
        audit = std::make_unique<reference_audit>(*this, std::move(next));
        audit->source = source;
        audit->generation = generation;
    }
    else
    {
        auto live = live_sectors(&next);
        stage_->audit_discards = 0;
        return live;
    }
    // A mandatory placement may finish the remaining audit in this turn.
    const auto complete = audit_tree_step(*audit, sliced ? stage_->audit_nodes : SIZE_MAX);
    require(audit->scan.transaction == transaction_, errc::corrupt, "mutation during GC audit");
    if (!complete)
    {
        require(sliced, errc::corrupt, "short reference audit");
        ++counters_.gc_audit_yields;
        stage_->audit = std::move(audit);
        return std::nullopt;
    }
    stage_->audit_discards = 0;
    audit->finish();
    next = std::move(audit->next);
    return std::move(audit->live);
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
    // Names, extent records and checksums share the inode arena. Count
    // additional short empty files after outstanding writeback credits.
    const auto slots = free_.size() + (limit_ - high_);
    result.free_files = (slots - std::min(slots, reserved_slots())) / (version_ >= 3 ? 2 : 1);
    result.files = 1 + entry_count() + result.free_files;
    auto zones = array_.report_volume(volume_);
    if (catalogue_)
    {
        history_usage(result, zones);
    }
    result.used = result.live + result.kept_history;
    for (const auto& z : zones)
    {
        result.capacity += z.capacity * array_.block_size();
        result.written += used(z) * array_.block_size();
    }
    if (zones.size() >= 4)
    {
        auto zone = zones.front().capacity * array_.block_size();
        result.reserve =
            std::min(result.capacity - result.written, zone * reserve_zones(result.capacity - result.used, zone));
    }
    return result;
}

// Once a GC slice opens the last unused zone, the previous stream can
// still have room. Keep the largest tail entirely untouched if it can
// evacuate a different source even after the smaller tail fills.
std::optional<shora_fs::append> shora_fs::spare_tail(
    std::span<const std::uint8_t> bytes,
    const std::vector<stripe_zone_report>& zones
) const
{
    const auto dest = std::ranges::max_element(zones, {}, available);
    const auto sectors = bytes.size() / array_.block_size();
    const stripe_zone_report* tail = nullptr;
    bool funded = false;
    for (std::size_t i = 0; i < zones.size(); ++i)
    {
        const auto& z = zones[i];
        if (!used(z))
        {
            return {};
        }
        if (&z == &*dest)
        {
            continue;
        }
        if (available(z) >= sectors && (!tail || available(z) < available(*tail)))
        {
            tail = &z;
        }
        if (live_[i] < used(z) && live_[i] + available(z) <= available(*dest)
            && (!available(z) || half_dead(z, live_[i])))
        {
            funded = true;
        }
    }
    if (funded && tail)
    {
        return append{tail->wp, bytes};
    }
    return {};
}

// Never lend more than half a zone, split the loan, or rely on garbage
// created by the incoming edit. The source must differ from the loan
// destination and fit even if the edit fails to publish.
std::optional<shora_fs::append> shora_fs::borrow(
    std::span<const std::uint8_t> bytes,
    const std::vector<stripe_zone_report>& zones,
    bool prefix
)
{
    if (catalogue_ || zones.size() < 20 || bytes.size() > std::max(run_bytes, append_limit_))
    {
        return {};
    }
    auto dest = std::ranges::max_element(zones, {}, available);
    const auto sectors = bytes.size() / array_.block_size();
    const auto room = available(*dest);
    const auto floor = dest->capacity / 2;
    if (room <= floor || (!prefix && sectors > room - floor))
    {
        return {};
    }
    std::uint64_t funded = 0;
    for (std::size_t i = 0; i < zones.size(); ++i)
    {
        const auto& source = zones[i];
        if (&source == &*dest)
        {
            continue;
        }
        if (available(source))
        {
            if (sectors > room - floor || !incremental_gc() || !half_dead(source, live_[i]))
            {
                continue;
            }
            ++counters_.partial_loans;
        }
        else
        {
            // A sealed source cannot gain live data. Keep its full
            // footprint available even if this publication fails.
            const auto keep = std::max(floor, live_[i]);
            if (room <= keep)
            {
                continue;
            }
            if (room - keep < sectors)
            {
                funded = std::max(funded, room - keep);
                continue;
            }
        }
        return append{dest->wp, bytes};
    }
    // A disjoint tree pack can publish a funded prefix on its own.
    // Other callers require their entire request to fit.
    const auto count = funded * array_.block_size() / page * page;
    if (prefix && count)
    {
        return append{dest->wp, bytes.first(count)};
    }
    return {};
}

// A paced drain is optional. At the loan floor, placing even one page
// can turn an incremental assist into an immediate whole-victim move.
// Spend at most one publication and let the owner release the guard.
// Never defer a mandatory drain or rely on an uncommitted overwrite.
bool shora_fs::yield_pressure_drain(std::size_t pages, bool progressed)
{
    const auto& stage = *stage_;
    const auto source = gc_hints_.source;
    if (!staged_collection() || stage.free_slots < pages || source >= streams_.size() || !live_[source]
        || stage.stats.dirty + pages * page > stage.stats.threshold + staging::pressure_bytes + run_bytes)
    {
        return false;
    }
    const auto zones = array_.report_volume(volume_);
    if (available(zones.at(source)) || zones[source].generation != gc_hints_.generation)
    {
        return false;
    }
    // A second writable tail could permit an ordinary or spare-tail
    // placement. Only intervene when both it and a loan are impossible.
    bool tail = false;
    for (const auto& zone : zones)
    {
        if (const auto room = available(zone))
        {
            if (tail || room > zone.capacity / 2)
            {
                return false;
            }
            tail = true;
        }
    }
    if (!tail || (!progressed && !maintain_for(run_bytes)))
    {
        return false;
    }
    ++counters_.gc_pressure_yields;
    return true;
}

std::vector<shora_fs::append> shora_fs::place(std::span<const std::uint8_t> bytes, stream kind, bool prefix)
{
    std::vector<append> plan;
    auto left = bytes;
    const auto take = [&](stripe_zone_report zone)
    {
        while (!left.empty() && available(zone))
        {
            auto n = std::min<std::uint64_t>({left.size(), run_bytes, available(zone) * array_.block_size()});
            plan.push_back({zone.wp, left.first(n)});
            zone.wp += n / array_.block_size();
            left = left.subspan(n);
        }
    };

    // Reuse only an existing stream with room for this entire request.
    // A failed publication may have advanced some write pointers.
    auto& hint = kind == stream::hot ? tails_.hot : tails_.cold;
    if (hint != SIZE_MAX && streams_[hint] == kind)
    {
        auto zone = array_.report_volume_zone(volume_, hint);
        if (used(zone) && available(zone) * array_.block_size() >= bytes.size())
        {
            take(zone);
            ++counters_.tail_hits;
            return plan;
        }
    }

    const auto limits = array_.journal_layout();
    const auto floor = streams_.size() >= 4 ? 1U : 0U;
    std::size_t keep = floor;
    const auto active_limit = std::min(limits.logical_max_open, limits.logical_max_active);
    for (std::size_t attempt = 0; attempt <= streams_.size(); ++attempt)
    {
        ++counters_.placement_scans;
        auto zones = array_.report_volume(volume_);
        if (!attempt && streams_.size() >= 20)
        {
            auto zone = zones.front().capacity * array_.block_size();
            auto free = zone * zones.size() - counters_.live - counters_.kept_history;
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
            auto remaining = empty.size() + keep;
            for (auto i : same)
            {
                remaining -= !used(zones[i]);
                take(zones[i]);
                if (left.empty() || (prefix && !plan.empty()))
                {
                    // Count every planned empty zone as consumed, even on
                    // failure. Leave the maximum dynamic reserve untouched.
                    if (remaining > 4)
                    {
                        hint = i;
                        tails_.unreserved = (remaining - 4) * zones[i].capacity * array_.block_size();
                    }
                    else
                    {
                        tails_ = {};
                    }
                    return plan;
                }
            }
            left = bytes;
            plan.clear();
        }
        tails_ = {};
        if (!attempt)
        {
            ++counters_.pressure;
            auto space = stats();
            const auto budget = space.capacity - floor * (space.capacity / streams_.size());
            if (bytes.size() > budget || space.used > budget - bytes.size())
            {
                break;
            }
        }
        if (keep == floor)
        {
            auto extra = paced_gc() && bytes.size() <= append_limit_ ? spare_tail(bytes, zones) : std::nullopt;
            if (extra)
            {
                ++counters_.gc_spare_writes;
            }
            else
            {
                // Charge at most one slice to the first placement attempt.
                // Replan from the new write pointers before considering a loan.
                if (!attempt && incremental_gc() && streams_.size() >= 20 && maintain_for(bytes.size()))
                {
                    ++counters_.assists;
                    continue;
                }
                extra = borrow(bytes, zones, prefix);
                if (extra)
                {
                    ++counters_.loans;
                    counters_.borrowed_bytes += extra->bytes.size();
                }
            }
            if (extra)
            {
                // A contiguous tail still needs individual checksum extents.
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
    return maintain_for(0, gc_trigger::idle);
}

bool shora_fs::maintain_for(std::uint64_t pending, gc_trigger trigger)
{
    if (!writable_ || enrolling_ || job_failed_ || streams_.size() < 4 || (!pending && tails_.unreserved))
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
        if (paced_gc() && !streaming_)
        {
            // Allow time for fragmented victim reads. A fresh mount starts
            // at one eighth of a zone and slow reads double the lead.
            lead = std::max(lead, zone / (gc_read_cost_ >= 5'000 ? 4 : 8));
        }
        lead = std::max(lead, std::min<std::uint64_t>(pending, append_limit_));
    }
    const auto ordinary = space.capacity - space.written - space.reserve;
    if (space.used >= space.written || ordinary > lead)
    {
        return false;
    }
    if (!incremental_gc())
    {
        return evacuate(4, true);
    }
    const auto start = std::chrono::steady_clock::now();
    if (!evacuate(1, true, trigger))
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

bool shora_fs::evacuate(std::size_t limit, bool proactive, gc_trigger trigger)
{
    require_writable();
    tails_ = {}; // relocation may consume an empty zone or reset a hinted source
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
        // A sealed source cannot gain new live data. The destination
        // check below funds every remaining byte before any move. This
        // does not relax the half-zone limit for loans or open sources.
        const bool dense =
            sliced && paced_gc() && !available(zones[i]) && dead(i) >= zones[i].capacity - zones[i].capacity / 8 * 5;
        if (dead(i)
            && (!sliced || !live[i] || dense || (half_dead(zones[i], live[i]) && (!available(zones[i]) || n >= 20))))
        {
            candidates.push_back(i);
        }
        if (available(zones[i]) && (!used(zones[i]) || live[i]))
        {
            tails.emplace(available(zones[i]), i);
        }
    }
    if (trigger == gc_trigger::writeback)
    {
        // Uniform overwrites can leave every sealed zone nearly live.
        // Charge the entire best sealed source before estimating how
        // many dirty bytes fit. The normal destination check below
        // must still fund the whole move in one distinct tail.
        std::uint64_t room = 0;
        std::size_t best = n;
        for (std::size_t i = 0; i < n; ++i)
        {
            room += available(zones[i]);
            if (!available(zones[i]) && (best == n || live[i] < live[best]))
            {
                best = i;
            }
        }
        const auto block = array_.block_size();
        const auto stage = staging_stats();
        // The first drain protects a full writeback window. Further
        // drains consume that lead instead of charging a new window on
        // every turn. Preserve both the next worker pass and the
        // pressure margin, so a future burst still has time to finish
        // a move before the half-zone loan floor closes ordinary drains.
        const auto drained = stage.drained - stage_->drained_at_sync;
        // A worker can run again with no intervening foreground write.
        // The last completed reset already protected this queue. Still
        // fund the backlog and a drain, and finish any active evacuation.
        auto lead = staging::worker_bytes;
        if (stage.staged != stage_->staged_at_reset)
        {
            // A slower device lowers both the busy queue and its next
            // drain threshold. Keep two pipeline windows of burst cover
            // at the first busy turn, counting the queue itself once.
            // Spend that cover as drains complete. A short aged queue
            // still only protects its normal writeback window.
            auto window = stage.threshold;
            if (stage.dirty >= stage.threshold && stage.threshold < append_limit_)
            {
                window = 2 * append_limit_ - stage.threshold;
            }
            lead += window - std::min(window, drained) + staging::pressure_bytes;
        }
        const bool active = best != n && best == gc_hints_.source && gc_hints_.generation == zones[best].generation;
        if (best == n || room < live[best])
        {
            return false;
        }
        // With uniform churn on small zones, even the best sealed
        // victim may return less than one pipeline window. Only start
        // these expensive moves within a small lead of the actual queue.
        // Require at least 1/64 of the zone back (at most 63 bytes
        // relocated per byte gained). Keep the full evacuation charge.
        const auto gain = dead(best) * block;
        if (gain < append_limit_)
        {
            const auto minimum = zone_capacity_bytes_ / 64;
            if (gain < minimum)
            {
                return false;
            }
            lead = std::min<std::uint64_t>(lead, minimum);
        }
        if (!active && live[best] && (room - live[best]) * block > stage.dirty + lead)
        {
            return false;
        }
        // Leave headroom for a replan and an independent final audit.
        // The low watermark is two aligned 64 KiB staged writes.
        // Yield only while a placement assist and the next drain fit.
        if (stage.dirty > stage.threshold + staging::turn_bytes
            && room * block > zones.front().capacity * block / 2 + append_limit_ + staging::worker_bytes
            && (room - live[best]) * block > staging::worker_bytes)
        {
            return false;
        }
        if (candidates.empty())
        {
            candidates.push_back(best);
        }
    }
    // If the last partial tail exactly fits the best sealed victim there
    // is no legal loan left, even for one page. An idle turn can do the
    // unavoidable reset with the same one-publication bound as a slice.
    if (trigger == gc_trigger::idle && sliced && candidates.empty() && tails.size() == 1 && n >= 20
        && tails.begin()->first < zones.front().capacity && zones.front().capacity * array_.block_size() <= run_bytes)
    {
        const auto room = tails.begin()->first;
        for (std::size_t i = 0; i < n; ++i)
        {
            if (!available(zones[i]) && live[i] <= room)
            {
                if (live[i] < room)
                {
                    candidates.clear();
                    break;
                }
                candidates.push_back(i);
            }
        }
    }
    if (gc_turn_.size() < n)
    {
        gc_turn_.resize(n);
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
            if (dead(a) != dead(b))
            {
                return dead(a) > dead(b);
            }
            // A recently compacted target that already has as much garbage
            // as an older one is turning over faster. Give it time to age.
            return std::tie(gc_turn_[a], a) < std::tie(gc_turn_[b], b);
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
    if (sliced && live[victims.front()] > zones[victims.front()].capacity / 2)
    {
        ++counters_.gc_dense_turns;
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
        catalogue::undo* held = nullptr;
    };

    std::vector<reference> moves;
    std::deque<extent> tree_victims;
    const auto planning = timer::now();
    constexpr std::size_t ordinary_moves = 256;
    const auto source = victims.front();
    const auto& origin = zones[source];
    const bool reusable = sliced && version_ >= 3 && victims.size() == 1 && !available(origin) && live[source];
    // A cold source can hold over 100,000 individual pages. Only a
    // worker moving one sealed tree source may use the entire byte
    // budget for small records. Foreground assists retain the old cap.
    const auto max_moves = reusable && trigger == gc_trigger::writeback ? append_limit_ / page : ordinary_moves;
    if (forecast_)
    {
        if (reusable && trigger == gc_trigger::writeback && forecast_->source == source
            && forecast_->generation == origin.generation)
        {
            ++counters_.gc_prediction_matches;
            gc_hints_ = std::move(*forecast_);
        }
        else
        {
            ++counters_.gc_prediction_misses;
        }
        forecast_.reset();
    }
    auto& pending = gc_hints_.pending;
    if (!reusable || gc_hints_.source != source || gc_hints_.generation != origin.generation)
    {
        pending.clear();
        gc_hints_.retained = 0;
    }
    const bool revisiting = reusable && source == gc_hints_.source && origin.generation == gc_hints_.generation;
    const auto select_tree = [&](std::uint64_t ino, const extent& run)
    {
        const auto dest = target.at(run.lba / zone_length_);
        if (dest != n)
        {
            tree_victims.push_back(run);
            moves.push_back({ino, &tree_victims.back(), none, dest, recent(ino, run.offset / region_size)});
        }
    };
    const auto budget_for = [&](std::size_t dest)
    {
        const auto ceiling = std::max(run_bytes, append_limit_);
        return sliced ? std::clamp<std::uint64_t>(zones[dest].capacity * array_.block_size() / 16, run_bytes, ceiling)
                      : ceiling;
    };
    // Hints all have one destination. Once one publication is full,
    // leave later keys for their actual turn. This avoids repeated
    // lookups of most of a 256-extent prefix.
    const auto hint_budget = reusable ? budget_for(target[source]) : 0;
    std::uint64_t hinted = 0;
    const auto resolve = [&](const evacuation_hints::key& key) -> std::uint64_t
    {
        const auto& [ino, offset] = key;
        if (auto it = nodes_.find(ino); it != nodes_.end())
        {
            auto run = tree_mapping(it->second, offset);
            if (run && run->offset == offset && run->lba / zone_length_ == source
                && run->generation == origin.generation)
            {
                select_tree(ino, *run);
                return run->physical();
            }
        }
        ++counters_.gc_stale_hints;
        return 0;
    };
    // A sealed source can lose references, including through a split.
    // Resolve each key from the current root. Cap probes after a large
    // truncate or unlink and fall back to a full walk if none survive.
    std::size_t probes = 0;
    for (; !pending.empty() && hinted < hint_budget && moves.size() < max_moves && probes < 2 * max_moves; ++probes)
    {
        const auto key = pending.back();
        pending.pop_back();
        hinted += resolve(key);
    }
    const bool resumed = !moves.empty();
    // A staged overwrite can leave fragments at new logical offsets.
    // Keep the ordinary hint order and the separate final audit turn.
    // Only replace rediscovery when unique, re-resolved keys account
    // for every remaining sector of this one sealed source.
    if (!resumed && revisiting && gc_hints_.retained)
    {
        pending.clear();
        const auto count = std::exchange(gc_hints_.retained, 0);
        // Preserve the per-turn probe limit even when the old plan was
        // stale. A dropped live key leaves a shortfall in the byte check.
        if (probes + count <= 2 * max_moves)
        {
            // Sort once when the plan is exhausted. Inserting each key
            // on the write path no longer scans all previous fragments.
            auto keys = std::span(gc_hints_.fragments).first(count);
            std::ranges::sort(keys);
            const auto end = std::ranges::unique(keys).begin();
            for (const auto& key : std::ranges::subrange(keys.begin(), end))
            {
                hinted += resolve(key);
            }
        }
        if (hinted != live[source] * array_.block_size())
        {
            ++counters_.gc_fragment_fallbacks;
            moves.clear();
            tree_victims.clear();
        }
        else
        {
            ++counters_.gc_fragment_plans;
        }
    }
    // When all victim counts reach zero, skip discovery only. The
    // independent full live_sectors() audit still precedes every reset.
    if (moves.empty() && std::ranges::any_of(victims, [&](auto i) { return live[i]; }))
    {
        ++counters_.gc_full_plans;
        pending.clear();
        if (catalogue_)
        {
            for (auto key : catalogue_->pins)
            {
                auto& u = catalogue_->records.at(key);
                const auto dest = target.at(u.run.lba / zone_length_);
                if (!u.hole && dest != n)
                {
                    moves.push_back({u.ino, &u.run, none, dest, false, &u});
                }
            }
        }
        for (auto& [ino, item] : nodes_)
        {
            if (item.tree_root != none)
            {
                walk_tree(item, [&](const extent& run) { select_tree(ino, run); });
            }
            if (!item.legacy)
            {
                continue;
            }
            for (auto it = item.legacy->begin(); it != item.legacy->end(); ++it)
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
                     next == item.legacy->end() ? none : next->second.slot,
                     dest,
                     recent(ino, it->second.offset / region_size)}
                );
            }
        }
    }
    // Read live data in physical order within each temperature class.
    // Pack kept runs by file and offset, preserving their distinct deaths.
    std::ranges::sort(
        moves,
        {},
        [](const reference& r)
        {
            return std::tuple{
                r.dest,
                r.hot,
                r.held != nullptr,
                r.held ? r.owner : 0,
                r.held ? r.run->offset : r.run->lba
            };
        }
    );
    counters_.gc_plan_us += std::chrono::duration_cast<std::chrono::microseconds>(timer::now() - planning).count();
    for (std::size_t at = 0; at < moves.size();)
    {
        auto dest = moves[at].dest;
        auto& pos = zones[dest].wp;
        edit tx(*this);
        if (tx.versions)
        {
            tx.versions->relocating = true;
        }
        bool verify_pack = false;
        byte_buffer pack;
        std::vector<extent> replacements;
        auto begin = at;
        // A single destination FIFO permits the same ordered publication
        // as foreground writes. Bound metadata work for fragmented victims.
        // A tree mapping can span several device requests. Relocate it atomically.
        const auto budget = std::max<std::uint64_t>(budget_for(dest), moves[at].run->physical());
        auto end = at;
        std::size_t total = 0;
        std::size_t proofs = 0;
        while (end < moves.size() && moves[end].dest == dest && end - begin < max_moves
               && total + moves[end].run->physical() <= budget)
        {
            // Budget mandatory recuts within the ordinary 256-pair
            // ticket. Only mapping-only packs can use the wider probe.
            const auto& run = *moves[end].run;
            if (run.sliced())
            {
                proofs += proof_slots(run);
            }
            if (proofs && end - begin + 1 + proofs > ordinary_moves)
            {
                break;
            }
            total += run.physical();
            ++end;
        }
        if (catalogue_ || end - begin > ordinary_moves)
        {
            // Probe the actual destination keys and mappings before
            // issuing any I/O. Each record changes exactly one pair.
            // A dispersed kept pack may need several smaller switches.
            edit probe(*this);
            auto cursor = pos;
            for (auto i = begin; i < end; ++i)
            {
                auto next = *moves[i].run;
                next.lba = cursor;
                next.generation = zones[dest].generation;
                if (moves[i].held)
                {
                    auto moved = *moves[i].held;
                    moved.run = next;
                    catalogue::put_undo(probe, moved);
                }
                else
                {
                    probe.put_tree(moves[i].owner, next);
                }
                cursor += next.physical() / array_.block_size();
            }
            while (!array_.index_batch_fits(index_, std::span(probe.changes).first(2 * (end - begin))))
            {
                require(end > begin + 1, errc::no_space, "GC mapping exceeds the clean index budget");
                const auto count = catalogue_ ? (end - begin) / 2 : ordinary_moves;
                while (end - begin > count)
                {
                    total -= moves[--end].run->physical();
                }
                if (!catalogue_)
                {
                    break;
                }
            }
        }
        if (reusable && end < moves.size())
        {
            // Store only an unsubmitted suffix. If reading or publishing
            // fails, the next full walk rediscovers any skipped live data.
            gc_hints_.source = source;
            gc_hints_.generation = origin.generation;
            const auto count =
                std::min(evacuation_hints::limit - pending.size() - gc_hints_.retained, moves.size() - end);
            pending.reserve(pending.size() + count);
            for (auto i = end + count; i > end; --i)
            {
                const auto& r = moves[i - 1];
                pending.emplace_back(r.owner, r.run->offset);
            }
        }
        pack.reserve(total);
        const auto previous_reads = counters_.gc_read_us;
        while (at < end)
        {
            // Combine adjacent slices of the same physical source, never
            // read past a gap, a generation boundary or the device limit.
            const auto& first = *moves[at].run;
            const auto& zone = zones.at(first.lba / zone_length_);
            validate_extent(first, zone);
            auto last = at + 1;
            auto size = first.proof_bytes();
            while (last < end && incremental_gc() && !first.sliced())
            {
                const auto& next = *moves[last].run;
                if (next.sliced() || next.lba != first.lba + size / array_.block_size()
                    || next.lba / zone_length_ != first.lba / zone_length_ || size + next.physical() > run_bytes)
                {
                    break;
                }
                validate_extent(next, zone);
                size += next.physical();
                ++last;
            }
            const auto reading = timer::now();
            auto bytes =
                format_version() >= 3
                    ? read_tree_blocks(first.proof_lba(sectors_), size)
                    : array_.read_volume(volume_, first.lba, static_cast<std::uint32_t>(size / array_.block_size()));
            require(bytes.size() == size, errc::corrupt, "short GC read");
            counters_.gc_read_us +=
                std::chrono::duration_cast<std::chrono::microseconds>(timer::now() - reading).count();
            counters_.gc_reads += (size + run_bytes - 1) / run_bytes;
            auto data = std::span(bytes);
            while (at < last)
            {
                auto& ref = moves[at++];
                auto next = *ref.run;
                const auto proof = data.first(next.proof_bytes());
                require(crc32c(proof) == next.crc, errc::corrupt, "bad GC extent checksum");
                const auto part = proof.subspan(next.leading * page, next.physical());
                ++counters_.gc_extents;
                next.lba = pos + pack.size() / array_.block_size();
                next.generation = zones[dest].generation;
                pack.insert(pack.end(), part.begin(), part.end());
                data = data.subspan(proof.size());
                if (next.sliced())
                {
                    relocate_proofs(tx, ref.owner, next, part);
                }
                if (ref.held)
                {
                    auto moved = *ref.held;
                    tx.versions->protect(moved, false);
                    moved.run = next;
                    tx.versions->protect(moved, true);
                    catalogue::put_undo(tx, moved);
                    verify_pack = true;
                }
                else if (format_version() >= 3)
                {
                    tx.put_tree(ref.owner, next);
                }
                else
                {
                    tx.put_extent(ref.owner, next, ref.link);
                }
                replacements.push_back(std::move(next));
            }
        }
        if (version_ >= 3)
        {
            auto remaining = std::span(pack);
            for (std::size_t i = 0; i < replacements.size(); ++i)
            {
                auto& run = replacements[i];
                const auto& ref = moves[begin + i];
                if (!ref.held && !ref.run->sliced() && run.proof != none)
                {
                    relocate_proofs(tx, ref.owner, run, remaining.first(run.physical()));
                }
                remaining = remaining.subspan(run.physical());
            }
        }
        if (sliced && total >= run_bytes)
        {
            const auto sample =
                std::min<std::uint64_t>(counters_.gc_read_us - previous_reads, 10'000'000) * run_bytes / total;
            gc_read_cost_ = gc_read_cost_ ? (gc_read_cost_ * 7 + sample) / 8 : sample;
        }
        const append piece{pos, pack};
        const auto publishing = timer::now();
        if (verify_pack)
        {
            // Leave only unreferenced bytes on any failure before the
            // switch. Verify the destination as well as every source.
            for (std::size_t off = 0; off < pack.size(); off += run_bytes)
            {
                array_.write_volume(
                    volume_,
                    pos + off / array_.block_size(),
                    std::span(pack).subspan(off, std::min(run_bytes, pack.size() - off)),
                    lease_
                );
            }
            array_.flush();
            require(read_tree_blocks(pos, pack.size()) == pack, errc::corrupt, "kept relocation mismatch");
            tx.publish();
        }
        else if (pack.size() > run_bytes && append_limit_ <= run_bytes)
        {
            std::vector<append> chunks;
            for (std::size_t off = 0; off < pack.size(); off += run_bytes)
            {
                chunks.push_back(
                    {pos + off / array_.block_size(),
                     std::span(pack).subspan(off, std::min(run_bytes, pack.size() - off))}
                );
            }
            tx.publish(chunks);
        }
        else
        {
            tx.publish(std::span(&piece, 1));
        }
        split_.remember(pos / sectors_, zones[dest].generation, pack);
        counters_.gc_publish_us +=
            std::chrono::duration_cast<std::chrono::microseconds>(timer::now() - publishing).count();
        for (std::size_t i = 0; i < replacements.size(); ++i)
        {
            auto& run = *moves[begin + i].run;
            if (auto* held = moves[begin + i].held)
            {
                catalogue_->account(*this, *held, false);
                const auto sectors = run.physical() / array_.block_size();
                live_[run.lba / zone_length_] -= sectors;
                run = std::move(replacements[i]);
                live_[dest] += sectors;
                catalogue_->account(*this, *held, true);
            }
            else
            {
                account(run, false);
                run = std::move(replacements[i]);
                account(run, true);
            }
        }
        pos += pack.size() / array_.block_size();
        counters_.relocated += pack.size();
        gc_turn_[dest] = ++counters_.packed_writes;
        streams_[dest] = moves[at - 1].hot ? stream::hot : stream::cold;
        counters_.gc_resumed_slices += resumed;
        // A split can leave live bytes outside the saved keys. After
        // rediscovery, give the final audit a separate turn.
        if (sliced
            && (at < moves.size() || (resumed && live[source])
                || (revisiting && !resumed && paced_gc() && zone_capacity_bytes_ / 2 > 2 * append_limit_)))
        {
            // A retained fragment might start at a new logical offset.
            // Exhausting hints never permits a reset. Replan next turn.
            ++counters_.yields;
            counters_.move_us += std::chrono::duration_cast<std::chrono::microseconds>(timer::now() - start).count();
            return true;
        }
    }

    gc_hints_.pending.clear();
    gc_hints_.retained = 0;
    const auto moved = timer::now();
    // Uniform staged churn often chooses the next least-live sealed
    // source. This guess cannot affect which zone the planner selects.
    evacuation_hints next;
    if (sliced && trigger == gc_trigger::writeback && staged_collection() && staging_busy())
    {
        for (std::size_t i = 0; i < n; ++i)
        {
            if (!receiving[i] && !available(zones[i]) && live[i] && dead(i)
                && (next.source == SIZE_MAX || live[i] < live[next.source]))
            {
                next.source = i;
                next.generation = zones[i].generation;
            }
        }
        next.pending.swap(gc_hints_.pending);
        next.fragments.swap(gc_hints_.fragments);
    }
    const auto sealed = victims.size() == 1 && !available(origin) ? source : SIZE_MAX;
    const auto remaining =
        audit_before_reset(sealed, origin.generation, sliced && trigger != gc_trigger::foreground, next);
    const auto audited = std::chrono::duration_cast<std::chrono::microseconds>(timer::now() - moved);
    counters_.gc_audit_us += audited.count();
    if (!remaining)
    {
        counters_.move_us += std::chrono::duration_cast<std::chrono::microseconds>(moved - start).count();
        counters_.reset_us += audited.count();
        return true;
    }
    require(*remaining == live_, errc::corrupt, "incorrect live sector accounting");
    for (auto i : victims)
    {
        require(!remaining->at(i), errc::corrupt, "collection left a live reference");
    }
    const auto barrier = array_.reset_volume_zones(volume_, victims, lease_);
    if (!next.pending.empty())
    {
        ++counters_.gc_predictions;
        forecast_ = std::move(next);
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(timer::now() - moved);
    counters_.move_us += std::chrono::duration_cast<std::chrono::microseconds>(moved - start).count();
    counters_.barrier_us += barrier.count();
    counters_.reset_us += (elapsed - barrier).count();
    for (auto i : victims)
    {
        streams_[i] = stream::unknown;
        gc_turn_[i] = 0;
    }
    if (stage_)
    {
        stage_->staged_at_reset = stage_->stats.staged;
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
