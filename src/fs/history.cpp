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
    for (const auto& p : history().points)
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
    c.points.push_back({info, next_, {none, none, none, info.id}});
    c.sampled = now_ns;
    c.changed = false;
    // No deferred windows. The barrier also covers all preceding writes.
    tx.publish();
    sync();
    return info;
}

std::optional<shora_fs::history_point> shora_fs::sample_if_due(std::int64_t now_ns)
{
    require_writable();
    const auto& c = history();
    if (!c.changed || now_ns < c.sampled
        || static_cast<std::uint64_t>(now_ns) - static_cast<std::uint64_t>(c.sampled) < c.policy.period_ns)
    {
        return {};
    }
    if (c.points.empty() && !free_.size() && high_ == limit_)
    {
        return {};
    }
    return sample(now_ns);
}

bool shora_fs::catalogue::evict(edit& tx)
{
    if (points.empty() || points.front().link.slot == none)
    {
        return false;
    }
    const auto cut = points.front().info.id;
    tx.released.push_back(points.front().link.slot);
    points.erase(points.begin());
    const auto expired = [&](const links& link)
    {
        if (link.last != cut)
        {
            return false;
        }
        if (link.slot != none)
        {
            tx.released.push_back(link.slot);
        }
        return true;
    };
    std::erase_if(
        prior,
        [&](const image& i)
        {
            if (!expired(i.link))
            {
                return false;
            }
            tx.release_name(i.names);
            return true;
        }
    );
    std::erase_if(records, [&](const undo& u) { return expired(u.link); });
    return true;
}

void shora_fs::edit::remember(const file& before)
{
    if (!before.parent)
    {
        return;
    }
    versions->changed = true;
    if (versions->points.empty())
    {
        return;
    }
    const auto& p = versions->points.back();
    if (before.ino >= p.high)
    {
        return;
    }
    for (const auto& entry : std::views::reverse(versions->prior))
    {
        if (entry.death <= p.info.id)
        {
            break;
        }
        if (entry.info.ino == before.ino)
        {
            return;
        }
    }
    versions->prior.push_back({before, checked_add(fs.transaction_, 1), {none, none, none, p.info.id}});
}

void shora_fs::edit::displace(const inode& item, std::uint64_t first, std::uint64_t end, bool writing)
{
    if (!versions->points.empty() && item.info.ino < versions->points.back().high)
    {
        const auto begin = versions->records.size();
        versions->capture(*this, item, first, end, writing);
        versions->prepare(*this, begin);
    }
}

// At any position the readers still following the head are exactly the
// named cuts below their rounded EOF and newer than every covering death.
// Sweep the endpoints once. No per-page table or per-cut copy of the
// blocked intervals, even on a sparse truncate.
void shora_fs::catalogue::capture(edit& tx, const inode& item, std::uint64_t first, std::uint64_t end, bool writing)
{
    const auto ino = item.info.ino;
    const auto& old = *tx.fs.catalogue_;

    struct boundary
    {
        std::vector<std::uint64_t> starts, stops, eof;
    };

    std::map<std::uint64_t, boundary> edges;
    std::set<std::uint64_t> readers;
    auto previous = old.prior.rbegin();
    const auto* f = &item.info;
    for (const auto& p : std::views::reverse(points))
    {
        if (ino >= p.high)
        {
            break;
        }
        while (previous != old.prior.rend() && previous->death > p.info.id)
        {
            if (previous->info.ino == ino)
            {
                f = &previous->info;
            }
            ++previous;
        }
        if (f->parent && first < f->size)
        {
            readers.insert(p.info.id);
            edges[std::min(end, (f->size + page - 1) / page * page)].eof.push_back(p.info.id);
        }
    }
    if (readers.empty())
    {
        return;
    }
    const auto limit = edges.rbegin()->first;
    for (const auto& u : old.records)
    {
        if (u.ino == ino && u.death > *readers.begin() && u.run.offset < limit && u.run.end() > first)
        {
            edges[std::max(first, u.run.offset)].starts.push_back(u.death);
            edges[std::min(limit, u.run.offset + u.run.physical())].stops.push_back(u.death);
        }
    }
    const auto death = checked_add(tx.fs.transaction_, 1);
    auto pos = first;
    std::set<std::uint64_t> covering{0};
    for (const auto& [at, event] : edges)
    {
        const auto lower = *covering.rbegin();
        for (auto id : event.stops)
        {
            covering.erase(id);
        }
        covering.insert(event.starts.begin(), event.starts.end());
        const auto next = *covering.rbegin();
        const bool split = readers.upper_bound(lower) != readers.upper_bound(next)
                           || std::ranges::any_of(event.eof, [&](auto id) { return id > lower; });
        if (split && pos < at && *readers.rbegin() > lower)
        {
            const links link{none, none, none, *readers.rbegin()};
            auto holes = [&](std::uint64_t stop)
            {
                while (writing && pos < stop)
                {
                    const auto n = std::min<std::uint64_t>(stop - pos, 8_MiB);
                    records.push_back({ino, death, {pos, n}, true, link});
                    pos += n;
                }
            };
            tx.fs.visit_range(
                item,
                pos,
                at,
                [&](const extent& run)
                {
                    holes(run.offset);
                    auto part = tx.fs.history_slice(ino, run, std::max(pos, run.offset), at);
                    pos = part.offset + part.physical();
                    records.push_back({ino, death, std::move(part), false, link});
                }
            );
            holes(at);
        }
        if (split)
        {
            pos = at;
        }
        for (auto id : event.eof)
        {
            readers.erase(id);
        }
    }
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
    for (const auto& u : catalogue_->records)
    {
        if (!u.hole && u.run.generation == array_.report_volume_zone(volume_, u.run.lba / zone_length_).generation)
        {
            visit(u.run);
        }
    }
}

void shora_fs::history_usage(statistics& result, std::span<const stripe_zone_report> zones) const
{
    result.history_slots = catalogue_->slots();
    for (const auto& u : catalogue_->records)
    {
        if (!u.hole && u.run.generation == zones[u.run.lba / zone_length_].generation)
        {
            result.reclaimable_history += u.run.physical();
        }
    }
}
} // namespace tau::shora
