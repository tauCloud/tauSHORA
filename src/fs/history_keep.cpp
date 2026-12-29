#include "history.hpp"

#include <algorithm>
#include <bit>
#include <ranges>

namespace tau::shora
{
std::vector<shora_fs::history_keep> shora_fs::list_keeps() const
{
    std::vector<history_keep> out;
    for (const auto& [id, k] : history().keeps)
    {
        out.push_back(k.info);
    }
    return out;
}

const shora_fs::catalogue::hold& shora_fs::catalogue::kept(std::uint64_t id) const
{
    const auto it = keeps.find(id);
    require(it != keeps.end(), errc::unavailable, "released history keep");
    return it->second;
}

std::string shora_fs::keep_path(std::uint64_t id) const
{
    const auto& k = history().kept(id);
    std::vector<std::string_view> parts;
    for (auto at = k.info.ino; at != root;)
    {
        const auto& f = k.members.at(at).info;
        parts.push_back(f.name);
        at = f.parent;
    }
    std::string path;
    for (const auto name : std::views::reverse(parts))
    {
        path += '/';
        path += name;
    }
    return path;
}

shora_fs::history_view shora_fs::open_keep(std::uint64_t id) const
{
    return {*this, id, true};
}

shora_fs::catalogue::namespace_map shora_fs::catalogue::entries(const shora_fs& fs, std::uint64_t id, bool saved) const
{
    if (!saved)
    {
        return names(fs, find(id));
    }
    namespace_map out;
    for (const auto& [ino, i] : kept(id).members)
    {
        out.emplace(ino, i.info);
    }
    return out;
}

// Bind the scope and immutable inode images together, independently
// of the CRC of each linked pair. Placement is deliberately absent.
std::uint32_t shora_fs::catalogue::hold::digest() const
{
    encoder e;
    e.u64(info.id);
    e.u64(info.point);
    e.u64(info.ino);
    e.u64(std::bit_cast<std::uint64_t>(info.time_ns));
    e.u8(info.directory);
    auto crc = crc32c(e.bytes);
    for (const auto& [ino, i] : members)
    {
        e.bytes.clear();
        e.u64(ino);
        e.u64(i.info.parent);
        e.string(i.info.name);
        e.u64(i.info.size);
        e.u8(i.info.directory);
        encode_attributes(e, i.info);
        crc = extend_crc32c(crc, e.bytes);
    }
    return crc;
}

void shora_fs::catalogue::hold::verify(const catalogue& c, const shora_fs& fs) const
{
    require(
        info.ino > root && members.contains(root) && members.contains(info.ino)
            && info.directory == members.at(info.ino).info.directory,
        errc::corrupt,
        "bad keep scope"
    );
    std::set<std::uint64_t> ancestors;
    std::set<key> names;
    for (auto at = info.ino; at != root;)
    {
        require(members.contains(at) && ancestors.insert(at).second, errc::corrupt, "invalid keep path");
        at = members.at(at).info.parent;
    }
    ancestors.insert(root);
    std::set<std::uint64_t> inside{info.ino};
    for (const auto& [ino, entry] : members)
    {
        const auto& f = entry.info;
        require(
            entry.death == info.id && ino <= info.point && members.contains(f.parent)
                && members.at(f.parent).info.directory && names.emplace(f.parent, f.name).second,
            errc::corrupt,
            "bad keep member"
        );
        if (!ancestors.contains(ino))
        {
            auto at = ino;
            std::vector<std::uint64_t> path;
            while (!inside.contains(at))
            {
                require(!ancestors.contains(at) && members.contains(at), errc::corrupt, "outside keep scope");
                require(path.size() < members.size(), errc::corrupt, "keep cycle");
                path.push_back(at);
                at = members.at(at).info.parent;
            }
            inside.insert(path.begin(), path.end());
        }
        c.check_tail(fs, f, info.point);
    }
}

// A retained marker (including a hole) contributes once, however many
// keeps select it. Include its logical identity in the context check.
void shora_fs::catalogue::protect(const undo& u, bool add)
{
    encoder e;
    e.u64(u.ino);
    e.u64(u.death);
    e.u64(u.run.offset);
    // Plain XOR of fixed-length CRCs loses the association between
    // owner and placement when two valid physical suffixes are swapped.
    const auto weight = crc32c(e.bytes) | 1U;
    e.u64(u.run.length);
    e.u64(u.run.lba);
    e.u64(u.run.generation);
    e.u32(u.run.crc);
    e.u8(u.hole);
    const auto contribution = weight * crc32c(e.bytes);
    kept_crc = add ? kept_crc + contribution : kept_crc - contribution;
    if (!u.hole)
    {
        if (add)
        {
            kept_bytes += u.run.physical();
        }
        else
        {
            kept_bytes -= u.run.physical();
        }
    }
}

bool shora_fs::history_delta::administrative() const
{
    return !keeps.empty() || !released_keeps.empty();
}

// Administrative edits may scan the union. The ordinary writer only
// queries the resulting reader index. No per-keep updates on displacement.
void shora_fs::history_delta::refresh()
{
    std::multimap<std::uint64_t, const hold*> events;
    auto include = [&](const auto& all)
    {
        for (const auto& [id, k] : all)
        {
            if (!released_keeps.contains(id))
            {
                events.emplace(k.info.point, &k);
            }
        }
    };
    include(old.keeps);
    include(keeps);
    auto event = events.begin();
    auto advance = [&](std::uint64_t death)
    {
        while (event != events.end() && event->first < death)
        {
            for (const auto& [ino, i] : event->second->members)
            {
                held_files.add(i.info, event->first);
            }
            ++event;
        }
    };
    intervals earlier;
    for (const auto& [key, u] : old.records)
    {
        advance(u.death);
        const bool held = held_files.latest(u.ino, u.run.offset) > earlier.covering(u.ino, u.run.offset);
        earlier.update(u, true);
        if (held)
        {
            pins.insert(key);
        }
        if (held == old.pins.contains(key))
        {
            continue;
        }
        protect(u, held);
        const auto cut = u.link.last;
        if (old.points.contains(cut))
        {
            auto& weight = weights.try_emplace(cut, old.points.at(cut).weight).first->second;
            if (held)
            {
                --weight;
                --cached;
            }
            else
            {
                ++weight;
                ++cached;
            }
        }
        if (!held)
        {
            expires.emplace(cut, true, key);
        }
    }
    advance(UINT64_MAX);
}

void shora_fs::history_delta::install_keeps(shora_fs& fs) noexcept
{
    auto charge = [&](const undo& u, bool add)
    {
        if (!u.hole)
        {
            auto& live = fs.live_[u.run.lba / fs.zone_length_];
            const auto sectors = u.run.physical() / fs.array_.block_size();
            live = add ? live + sectors : live - sectors;
        }
    };
    if (administrative())
    {
        for (auto key : old.pins)
        {
            if (!pins.contains(key))
            {
                charge(old.records.at(key), false);
            }
        }
        for (auto key : pins)
        {
            if (!old.pins.contains(key))
            {
                const auto& u = old.records.at(key);
                old.expires.erase({u.link.last, true, key});
                charge(u, true);
            }
        }
        for (auto [id, weight] : weights)
        {
            if (id > through)
            {
                old.points.at(id).weight = weight;
            }
        }
        old.pins.swap(pins);
        old.held_files = std::move(held_files);
        for (auto id : released_keeps)
        {
            old.keeps.erase(id);
        }
        old.keeps.merge(keeps);
    }
    else
    {
        for (auto key : pins)
        {
            charge(records.at(key), true);
        }
        old.pins.merge(pins);
    }
    old.descriptors = descriptors;
    old.kept_crc = kept_crc;
    fs.counters_.kept_history = old.kept_bytes = kept_bytes;
}

shora_fs::keep_result shora_fs::keep(std::uint64_t point, std::uint64_t ino)
{
    require_writable();
    const auto& c = history();
    require(ino > root, errc::invalid, "whole volume keep is unavailable");
    sync();
    const auto cut = point ? c.find(point) : catalogue::point{{transaction_, unix_ns()}, next_};
    auto entries = c.names(*this, cut);
    require(entries.contains(ino), errc::invalid, "missing keep target");
    std::multimap<std::uint64_t, std::uint64_t> children;
    for (const auto& [id, f] : entries)
    {
        if (id != root)
        {
            children.emplace(f.parent, id);
        }
    }
    std::vector<std::uint64_t> scope{ino};
    for (std::size_t i = 0; i < scope.size(); ++i)
    {
        auto [begin, end] = children.equal_range(scope[i]);
        while (begin != end)
        {
            scope.push_back(begin++->second);
        }
    }
    for (auto at = ino; at != root;)
    {
        at = entries.at(at).parent;
        scope.push_back(at);
    }
    catalogue::namespace_map selected;
    std::size_t slots = 0;
    for (auto id : scope)
    {
        const auto& f = entries.at(id);
        selected.emplace(id, f);
        slots += catalogue::image{f}.slots();
    }
    auto ranges = c.select(selected, cut.info.id);
    keep_result result;
    for (const auto& [id, f] : selected)
    {
        if (!f.directory)
        {
            auto gaps = c.read(*this, f, ranges[id], 0, f.size, nullptr);
            if (!gaps.empty())
            {
                std::string path;
                for (auto at = id; at != root; at = selected.at(at).parent)
                {
                    path.insert(0, selected.at(at).name);
                    path.insert(0, "/");
                }
                result.missing.push_back({id, std::move(path), std::move(gaps)});
            }
        }
    }
    if (!result.missing.empty())
    {
        return result;
    }
    const auto zones = array_.report_volume(volume_);
    require(
        zones.size() >= 4 && std::ranges::any_of(zones, [](const auto& z) { return z.wp == z.start; }),
        errc::no_space,
        "keep needs a free evacuation zone"
    );
    edit tx(*this);
    auto& delta = *tx.versions;
    const auto batches = slots > 256 && slots < tx.remaining + limit_ - high_ ? (slots + 127) / 128 : 0;
    const auto id = checked_add(transaction_, 1 + batches);
    auto& k = delta.keeps[id];
    k.info = {id, point ? point : id, ino, cut.info.time_ns, selected.at(ino).directory};
    for (auto& [member, f] : selected)
    {
        k.members.emplace(member, catalogue::image{std::move(f), id});
    }
    result.kept = k.info;
    delta.refresh();
    delta.manifest(tx, k);
    tx.publish();
    sync();
    return result;
}

void shora_fs::release(std::uint64_t id)
{
    require_writable();
    const auto& c = history();
    if (!c.keeps.contains(id))
    {
        return;
    }
    edit tx(*this);
    auto& delta = *tx.versions;
    delta.released_keeps.insert(id);
    delta.refresh();
    const auto& k = c.keeps.at(id);
    tx.released.push_back(k.link.slot);
    for (const auto& [ino, entry] : k.members)
    {
        tx.released.push_back(entry.link.slot);
        tx.release_name(entry.names);
    }
    delta.recorded_slots -= tx.released.size();
    tx.publish();
    sync();
}

// Resolve from manifests with the reader, independently of the writer's
// incremental indexes. A stale cache marker owns no physical bytes.
void shora_fs::audit_keeps(std::vector<std::uint64_t>& live) const
{
    const auto& c = *catalogue_;
    if (c.keeps.empty())
    {
        require(c.pins.empty() && !c.kept_bytes, errc::corrupt, "unexpected kept references");
        return;
    }
    std::set<catalogue::stamp> held;
    for (const auto& [id, k] : c.keeps)
    {
        for (const auto& [ino, ranges] : c.select(c.entries(*this, id, true), k.info.point))
        {
            for (const auto& [offset, u] : ranges)
            {
                held.emplace(u->death, offset);
            }
        }
    }
    require(held == c.pins, errc::corrupt, "inconsistent keep selection");
    const auto zones = array_.report_volume(volume_);
    std::map<std::uint64_t, std::uint64_t> claims;
    auto claim = [&](const extent& run)
    {
        validate_extent(run, zones.at(run.lba / zone_length_));
        const auto end = run.lba + run.physical() / array_.block_size();
        auto [it, fresh] = claims.emplace(run.lba, end);
        require(
            fresh && (it == claims.begin() || std::prev(it)->second <= it->first)
                && (std::next(it) == claims.end() || end <= std::next(it)->first),
            errc::corrupt,
            "duplicate physical history claim"
        );
    };
    for (const auto& [ino, item] : nodes_)
    {
        if (item.tree_root != none)
        {
            walk_tree(item, claim);
        }
    }
    catalogue bill;
    for (const auto& [key, u] : c.records)
    {
        const bool pinned = held.contains(key);
        if (pinned)
        {
            bill.protect(u, true);
        }
        if (!u.hole)
        {
            const auto zone = u.run.lba / zone_length_;
            if (pinned || u.run.generation == zones.at(zone).generation)
            {
                claim(u.run);
            }
            if (pinned)
            {
                live.at(zone) += u.run.physical() / array_.block_size();
            }
        }
    }
    require(bill.kept_bytes == c.kept_bytes && bill.kept_crc == c.kept_crc, errc::corrupt, "incorrect keep charge");
}
} // namespace tau::shora
