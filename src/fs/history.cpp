#include "history.hpp"

#include <algorithm>
#include <ranges>

namespace tau::shora
{
const shora_fs::catalogue& shora_fs::history() const
{
    require_live();
    require(catalogue_ != nullptr, errc::unsupported, "history requires Format 4");
    return *catalogue_;
}

shora_fs::history_options shora_fs::history_policy() const
{
    return history().policy;
}

std::vector<shora_fs::history_point> shora_fs::list_points() const
{
    std::vector<history_point> out;
    for (const auto& p : history().points | std::views::values)
    {
        out.push_back(p.info);
    }
    return out;
}

shora_fs::history_point shora_fs::sample(std::int64_t now_ns)
{
    history();
    edit tx(*this);
    auto& c = *tx.versions;
    history_point info{checked_add(transaction_, 1), now_ns};
    c.points.emplace(info.id, catalogue::point{info, next_, {none, none, none, info.id}});
    c.sampled = now_ns;
    c.changed = false;
    // No deferred windows. The barrier also covers all preceding writes.
    tx.publish();
    sync();
    return info;
}

std::optional<shora_fs::history_point> shora_fs::sample_if_due(std::int64_t now_ns, std::uint64_t elapsed_ns)
{
    require_writable();
    const auto& c = history();
    const bool due =
        now_ns >= c.sampled
        && static_cast<std::uint64_t>(now_ns) - static_cast<std::uint64_t>(c.sampled) >= c.policy.period_ns;
    if (!c.changed || (!due && elapsed_ns < c.policy.period_ns))
    {
        return {};
    }
    if (c.points.empty() && c.expires.empty() && !free_.size() && high_ == limit_)
    {
        return {};
    }
    return sample(now_ns);
}

shora_fs::history_delta::history_delta(catalogue& current)
    : old(current)
    , cursor(old.expires.begin())
{
    kept_bytes = old.kept_bytes;
    kept_crc = old.kept_crc;
    recorded_slots = old.recorded_slots;
    cached = old.cached;
    policy = old.policy;
    sampled = old.sampled;
    changed = old.changed;
}

bool shora_fs::history_delta::evict(edit& tx)
{
    const auto it = old.points.upper_bound(through);
    if (it == old.points.end())
    {
        return false;
    }
    through = it->first;
    tx.released.push_back(it->second.link.slot);
    cached -= weights.contains(through) ? weights.at(through) : it->second.weight;
    --recorded_slots;
    return true;
}

bool shora_fs::history_delta::prune(edit& tx)
{
    while (administrative() && cursor != old.expires.end() && std::get<1>(*cursor)
           && pins.contains(std::get<2>(*cursor)))
    {
        ++cursor;
    }
    if (cursor == old.expires.end() || (std::get<0>(*cursor) > through && old.points.contains(std::get<0>(*cursor))))
    {
        return false;
    }
    const auto& [cut, data, key] = *cursor++;
    if (data)
    {
        drop_undos.insert(key);
        tx.released.push_back(old.records.at(key).link.slot);
        --recorded_slots;
    }
    else
    {
        drop_images.insert(key);
        const auto& i = old.prior.at(key);
        tx.released.push_back(i.link.slot);
        tx.release_name(i.names);
        recorded_slots -= i.slots();
    }
    ++tx.fs.counters_.history_pruned;
    return true;
}

void shora_fs::edit::remember(const file& before)
{
    if (!before.parent)
    {
        return;
    }
    auto& delta = *versions;
    delta.changed = true;
    const auto& old = delta.old;
    if (old.points.empty())
    {
        return;
    }
    const auto& p = old.points.rbegin()->second;
    if (before.ino >= p.high || p.info.id <= delta.through)
    {
        return;
    }
    ++fs.counters_.history_probes;
    const auto it = old.by_inode.upper_bound({before.ino, p.info.id});
    if (it == old.by_inode.end() || it->first != before.ino)
    {
        const auto death = checked_add(fs.transaction_, 1);
        delta.prior.try_emplace({death, before.ino}, catalogue::image{before, death, {none, none, none, p.info.id}});
    }
}

void shora_fs::edit::displace(const inode& item, std::uint64_t first, std::uint64_t end, bool writing)
{
    if (!versions->old.keeps.empty()
        || (!versions->old.points.empty() && item.info.ino < versions->old.points.rbegin()->second.high))
    {
        versions->capture(*this, item, first, end, writing);
        versions->prepare(*this);
    }
}

// A before-image represents all cuts since the preceding change. Their
// EOFs and following pages are identical. Query the newest reader above
// each position and split at every possible change of reader set. Seek
// directly between mapped runs on shrink, even for very sparse files.
void shora_fs::history_delta::capture(edit& tx, const inode& item, std::uint64_t first, std::uint64_t end, bool writing)
{
    const auto ino = item.info.ino;
    const auto death = checked_add(tx.fs.transaction_, 1);
    const auto fresh = prior.find({death, ino});
    const auto floor = old.points.empty() ? UINT64_MAX : old.points.begin()->first;
    auto pos = first;
    auto save = [&](std::uint64_t stop, const extent* run)
    {
        if (!run && !writing)
        {
            pos = stop;
        }
        while (pos < stop)
        {
            auto at = std::min(stop, pos + 8_MiB);
            auto cut = old.sampled_files.latest(ino, pos);
            old.sampled_files.split(ino, pos, at);
            if (fresh != prior.end() && pos < item.info.size)
            {
                cut = fresh->second.link.last;
                at = std::min(at, (item.info.size + page - 1) / page * page);
            }
            old.held_files.split(ino, pos, at);
            old.displaced.split(ino, pos, at);
            const auto lower = old.displaced.covering(ino, pos, UINT64_MAX, &tx.fs.counters_);
            const bool held = old.held_files.latest(ino, pos) > lower;
            if (cut < floor || cut <= lower)
            {
                cut = 0;
            }
            if (cut || held)
            {
                auto part = run ? tx.fs.history_slice(ino, *run, pos, at) : extent{pos, at - pos};
                records.emplace(
                    stamp{death, pos},
                    undo{ino, death, std::move(part), !run, {none, none, none, cut}, held}
                );
            }
            pos = at;
        }
    };
    tx.fs.visit_range(
        item,
        first,
        end,
        [&](const extent& run)
        {
            if (pos < run.offset)
            {
                save(run.offset, nullptr);
            }
            save(std::min(end, run.offset + run.physical()), &run);
        }
    );
    save(end, nullptr);
}

// A retained prefix must not share a physical page with an undo. A punch
// can require both a clipped prefix and an independently verified suffix.
// Plan both together, then capture after any placement-time relocation.
void shora_fs::replace_edges(
    inode& item,
    std::uint64_t first,
    std::uint64_t end,
    std::uint64_t size,
    const attribute_change* attrs
)
{
    const auto stop = end == UINT64_MAX ? end : (end + page - 1) / page * page;
    auto start = first / page * page;
    byte_buffer payload;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> edges;
    const auto retain = [&](std::uint64_t at, std::uint64_t visible)
    {
        auto data = uncached(item.info.ino, at, page);
        data.resize(page);
        const auto from = std::max(at, first) - at;
        std::ranges::fill(std::span(data).subspan(from, std::min(end - at, page) - from), 0);
        edges.emplace_back(at, visible - at);
        payload.insert(payload.end(), data.begin(), data.end());
    };
    if (first > start)
    {
        auto last = std::min(start + page, tree_end(item, start));
        if (last <= first)
        {
            start += page;
        }
        else
        {
            retain(start, last > end ? last : first);
        }
    }
    if (stop != end && stop - page >= start && (edges.empty() || edges.front().first != stop - page))
    {
        auto last = std::min(stop, tree_end(item, stop - page));
        if (last > end)
        {
            retain(stop - page, last);
        }
    }
    std::vector<append> plan;
    if (!payload.empty())
    {
        for (const auto& piece : place(payload, stream::hot))
        {
            for (std::size_t i = 0; i < piece.bytes.size(); i += page)
            {
                const auto [off, n] = edges.at(plan.size());
                plan.push_back({piece.lba + i / array_.block_size(), piece.bytes.subspan(i, page), off, n});
            }
        }
    }
    replace_tree(item, start, stop, size, plan, payload, attrs);
}

void shora_fs::visit_history(const std::function<void(const extent&)>& visit) const
{
    for (const auto& u : catalogue_->records | std::views::values)
    {
        if (!u.hole && u.run.generation == array_.report_volume_zone(volume_, u.run.lba / zone_length_).generation)
        {
            visit(u.run);
        }
    }
}

void shora_fs::history_usage(statistics& result, std::span<const stripe_zone_report> zones) const
{
    result.history_slots = catalogue_->recorded_slots;
    for (std::size_t i = 0; i < zones.size(); ++i)
    {
        const auto& bill = catalogue_->payload[i];
        if (zones[i].generation == bill.generation)
        {
            result.reclaimable_history += bill.bytes;
        }
    }
    result.reclaimable_history -= result.kept_history;
}
} // namespace tau::shora
