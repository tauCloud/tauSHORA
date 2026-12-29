#include "history.hpp"
#include "names.hpp"

#include <algorithm>
#include <ranges>
#include <utility>

namespace tau::shora
{
const shora_fs::catalogue::point& shora_fs::catalogue::find(std::uint64_t id) const
{
    const auto it = points.find(id);
    require(it != points.end(), errc::unavailable, "expired history point");
    return it->second;
}

shora_fs::catalogue::namespace_map shora_fs::catalogue::names(const shora_fs& fs, const point& cut) const
{
    namespace_map out{{root, fs.root_info_}};
    for (const auto& [ino, item] : fs.nodes_)
    {
        if (ino < cut.high && item.info.parent)
        {
            out.emplace(ino, item.info);
        }
    }
    for (const auto& entry : std::views::reverse(prior) | std::views::values)
    {
        if (entry.death <= cut.info.id)
        {
            break;
        }
        if (entry.info.ino < cut.high)
        {
            out.insert_or_assign(entry.info.ino, entry.info);
        }
    }
    return out;
}

// Insert in ascending death order. A later slice is either entirely
// shadowed within this EOF or entirely selected. A partial overlap would
// cross a reader boundary that the writer was required to split.
shora_fs::catalogue::selection shora_fs::catalogue::select(const namespace_map& entries, std::uint64_t id) const
{
    selection out;
    for (const auto& u : records | std::views::values)
    {
        const auto it = entries.find(u.ino);
        const auto start = u.run.offset;
        if (u.death <= id || it == entries.end() || start >= it->second.size)
        {
            continue;
        }
        const auto size = it->second.size;
        const auto limit = (size + page - 1) / page * page;
        auto& ranges = out[u.ino];
        auto after = ranges.upper_bound(start);
        if (after != ranges.begin() && std::prev(after)->second->run.end() > start)
        {
            auto covered = std::prev(after);
            const auto stop = std::min(limit, start + u.run.physical());
            while (covered->first + covered->second->run.physical() < stop)
            {
                const auto next = covered->first + covered->second->run.physical();
                ++covered;
                require(covered != ranges.end() && covered->first == next, errc::corrupt, "partially masked undo");
            }
            continue;
        }
        require(
            u.run.end() <= (u.hole ? limit : size) && (after == ranges.end() || u.run.end() <= after->first),
            errc::corrupt,
            "undo crosses EOF or reader boundary"
        );
        ranges.emplace_hint(after, start, &u);
    }
    return out;
}

// Only descend into the head between selected pages. An unavailable
// successor masks the head just like a readable one. Padding past a
// clipped prefix is a known hole, even when verification fails.
void shora_fs::catalogue::walk(
    const shora_fs& fs,
    const file& info,
    const mappings& selected,
    std::uint64_t first,
    std::uint64_t end,
    const std::function<void(const extent&, std::uint64_t, std::uint64_t)>& visit
) const
{
    auto live = fs.nodes_.find(info.ino);
    auto head = [&](std::uint64_t stop)
    {
        if (live != fs.nodes_.end() && first < stop)
        {
            fs.visit_range(
                live->second,
                first,
                stop,
                [&](const extent& run)
                {
                    require(
                        run.end() <= info.size || stop % page == 0 || stop < info.size,
                        errc::corrupt,
                        "live mapping crosses sampled EOF"
                    );
                    visit(run, std::max(first, run.offset), std::min(stop, run.end()));
                }
            );
        }
    };
    auto it = selected.upper_bound(first);
    if (it != selected.begin())
    {
        --it;
    }
    for (; it != selected.end() && it->first < end; ++it)
    {
        const auto& u = *it->second;
        head(u.run.offset);
        const auto from = std::max(first, u.run.offset);
        if (!u.hole && from < u.run.end())
        {
            visit(u.run, from, std::min(end, u.run.end()));
        }
        first = std::max(first, u.run.offset + u.run.physical());
    }
    head(end);
}

shora_fs::catalogue::namespace_map shora_fs::catalogue::describe(const shora_fs& fs, std::uint64_t id, bool saved) const
{
    auto entries = this->entries(fs, id, saved);
    auto ranges = select(entries, saved ? kept(id).info.point : id);
    for (auto& [ino, f] : entries)
    {
        f.allocated = 0;
        if (!f.directory)
        {
            walk(
                fs,
                f,
                ranges[ino],
                0,
                f.size,
                [&](const extent&, auto start, auto stop) { f.allocated += (stop - start + page - 1) / page * page; }
            );
        }
    }
    return entries;
}

// Walk cuts backwards. The checked live indexes supply every unchanged
// inode below the watermark. Only before-images need temporary entries.
void shora_fs::catalogue::validate_names(const shora_fs& fs) const
{
    std::map<std::uint64_t, const file*> images;
    std::set<key> children;
    auto high = fs.next_;
    const auto visible = [&](const file& f) { return f.ino < high && !images.contains(f.ino); };
    const auto remove = [&](auto pos)
    {
        const auto& f = *pos->second;
        children.erase({f.parent, f.name});
        images.erase(pos);
    };
    auto it = prior.rbegin();
    for (const auto& [id, p] : std::views::reverse(points))
    {
        const auto begin = it;
        while (it != prior.rend() && it->second.death > id)
        {
            if (auto found = images.find(it->second.info.ino); found != images.end())
            {
                remove(found);
            }
            ++it;
        }
        while (!images.empty() && images.rbegin()->first >= p.high)
        {
            remove(std::prev(images.end()));
        }
        // Shadow the entire group before probing live names. Either
        // half of an exchange can still own the other's previous key.
        for (auto entry = begin; entry != it; ++entry)
        {
            const auto& f = entry->second.info;
            require(
                children.emplace(f.parent, f.name).second && images.emplace(f.ino, &f).second,
                errc::corrupt,
                "duplicate historical inode or name"
            );
        }
        // A falling watermark can remove a parent of an unchanged
        // child. Inspect each such live parent range at most once.
        const auto previous = std::exchange(high, p.high);
        require(children.empty() || children.rbegin()->first < high, errc::corrupt, "missing historical parent");
        if (high < previous)
        {
            for (auto c = fs.names_->lower_bound({high, {}}); c.get() && c.get()->parent < previous; c.advance())
            {
                require(!visible(*c.get()), errc::corrupt, "missing historical parent");
            }
        }
        for (auto entry = begin; entry != it; ++entry)
        {
            const auto& f = entry->second.info;
            const auto* live = fs.names_->find({f.parent, f.name});
            require(!live || !visible(*live), errc::corrupt, "duplicate historical name");
            auto at = f.parent;
            for (std::size_t depth = 0; at != root; ++depth)
            {
                const file* parent = nullptr;
                if (auto saved = images.find(at); saved != images.end())
                {
                    parent = saved->second;
                }
                else if (auto head = fs.nodes_.find(at); head != fs.nodes_.end() && at < high)
                {
                    parent = &head->second.info;
                }
                require(
                    depth < images.size() + fs.nodes_.size() && parent && parent->directory,
                    errc::corrupt,
                    "cycle or invalid historical parent"
                );
                if (!f.directory)
                {
                    break;
                }
                at = parent->parent;
            }
        }
    }
}

void shora_fs::catalogue::validate(const shora_fs& fs)
{
    if (!points.empty())
    {
        const auto& latest = points.rbegin()->second;
        require(latest.info.time_ns == sampled, errc::corrupt, "bad history clock");
        require(
            changed || (latest.high == fs.next_ && (prior.empty() || prior.rbegin()->second.death < latest.info.id)),
            errc::corrupt,
            "inconsistent history change flag"
        );
    }
    // Retain a type only when the live inode no longer exists.
    std::map<std::uint64_t, bool> detached;
    const auto same_type = [&](const file& f)
    {
        const auto head = fs.nodes_.find(f.ino);
        const auto directory =
            head == fs.nodes_.end() ? detached.emplace(f.ino, f.directory).first->second : head->second.info.directory;
        return directory == f.directory;
    };
    std::multimap<std::uint64_t, const hold*> events;
    for (const auto& [id, k] : keeps)
    {
        events.emplace(k.info.point, &k);
        for (const auto& [ino, i] : k.members)
        {
            require(same_type(i.info), errc::corrupt, "keep changed inode type");
        }
    }
    const auto bytes = kept_bytes;
    const auto crc = kept_crc;
    kept_bytes = kept_crc = 0;
    std::size_t bill = points.size();
    auto preceding = [&](std::uint64_t death) -> point*
    {
        require(
            death > 1 && death <= fs.transaction_ && !points.contains(death) && !keeps.contains(death)
                && !events.contains(death),
            errc::corrupt,
            "invalid history death"
        );
        auto p = points.lower_bound(death);
        return p == points.begin() ? nullptr : &std::prev(p)->second;
    };
    for (auto& [key, i] : prior)
    {
        const auto ino = i.info.ino;
        require(same_type(i.info), errc::corrupt, "inode changed type");
        if (auto* p = preceding(i.death))
        {
            auto next = by_inode.upper_bound({ino, p->info.id});
            require(
                ino < p->high && (next == by_inode.end() || next->first != ino),
                errc::corrupt,
                "invalid or unselected before-image"
            );
            i.link.last = p->info.id;
            p->weight += i.slots();
            bill += i.slots();
        }
        by_inode.emplace(ino, i.death);
        expires.emplace(i.link.last, false, key);
    }
    validate_names(fs);
    // Replay reader and displacement boundaries once, in death order.
    // An unlinked file can still have named readers behind its orphan.
    auto event = events.begin();
    auto image_at = prior.begin();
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
        while (image_at != prior.end() && image_at->second.death <= death)
        {
            const auto& i = image_at++->second;
            if (i.link.last)
            {
                sampled_files.add(i.info, i.link.last);
            }
        }
    };
    std::uint64_t last = 0;
    std::uint64_t end = 0;
    std::uint64_t owner = 0;
    for (auto& [key, u] : records)
    {
        if (u.death != last)
        {
            last = u.death;
            end = 0;
            owner = u.ino;
        }
        const auto head = fs.nodes_.find(owner);
        require(
            owner == u.ino && u.run.offset >= end && (head == fs.nodes_.end() || !head->second.info.directory)
                && (!detached.contains(owner) || !detached.at(owner)),
            errc::corrupt,
            "misdirected or overlapping undo"
        );
        end = u.run.offset + u.run.physical();
        advance(u.death);
        if (auto* p = preceding(u.death); p && owner < p->high)
        {
            const auto next = by_inode.upper_bound({owner, p->info.id});
            if (next != by_inode.end() && next->first == owner)
            {
                const auto& i = prior.at({next->second, owner});
                require(i.death <= u.death || i.info.size <= u.run.offset, errc::corrupt, "late before-image");
            }
            else if (head != fs.nodes_.end())
            {
                require(
                    !head->second.info.parent || head->second.info.size <= u.run.offset,
                    errc::corrupt,
                    "missing before-image"
                );
            }
        }
        const auto cut = sampled_files.latest(owner, u.run.offset);
        const auto lower = displaced.covering(owner, u.run.offset);
        const bool held = held_files.latest(owner, u.run.offset) > lower;
        if (held || cut > lower)
        {
            auto stop = end;
            sampled_files.split(owner, u.run.offset, stop);
            held_files.split(owner, u.run.offset, stop);
            displaced.split(owner, u.run.offset, stop);
            require(stop == end, errc::corrupt, "undo crosses a reader boundary");
            u.link.last = cut > lower ? cut : 0;
            if (held)
            {
                protect(u, true);
                pins.insert(key);
            }
            else
            {
                ++points.at(cut).weight;
                ++bill;
            }
        }
        displaced.update(u, true);
        if (!held)
        {
            expires.emplace(u.link.last, true, key);
        }
        account(fs, u, true);
    }
    advance(UINT64_MAX);
    require(kept_bytes == bytes && kept_crc == crc, errc::corrupt, "bad kept ownership");
    for (const auto& [id, k] : keeps)
    {
        k.verify(*this, fs);
    }
    require(bill == cached, errc::corrupt, "incorrect history cache charge");
    for (const auto& [key, i] : prior)
    {
        if (i.link.last)
        {
            check_tail(fs, i.info, i.link.last);
        }
    }
}

void shora_fs::catalogue::check_tail(const shora_fs& fs, const file& f, std::uint64_t cut) const
{
    if (f.size % page)
    {
        const auto pos = f.size - 1;
        const auto death = displaced.covering(f.ino, pos, cut);
        if (death != UINT64_MAX)
        {
            const auto& u = std::prev(records.upper_bound({death, pos}))->second;
            require(u.hole || u.run.end() <= f.size, errc::corrupt, "undo crosses historical EOF");
        }
        else if (auto head = fs.nodes_.find(f.ino); head != fs.nodes_.end())
        {
            require(fs.tree_end(head->second, pos / page * page) <= f.size, errc::corrupt, "live mapping crosses EOF");
        }
    }
}

std::optional<shora_fs::history_gap::cause> shora_fs::history_payload(const extent& run, byte_buffer& data) const
{
    const auto z = array_.report_volume_zone(volume_, run.lba / zone_length_);
    if (z.generation != run.generation)
    {
        return history_gap::cause::reset;
    }
    validate_extent(run, z);
    try
    {
        data = read_tree_blocks(run.lba, run.physical());
    }
    catch (const error& e)
    {
        require_live();
        if (e.code != errc::io && e.code != errc::corrupt && e.code != errc::unavailable)
        {
            throw;
        }
        return history_gap::cause::unreadable;
    }
    if (crc32c(data) != run.crc)
    {
        return history_gap::cause::checksum;
    }
    return {};
}

std::vector<shora_fs::history_gap> shora_fs::catalogue::read(
    const shora_fs& fs,
    const file& info,
    const mappings& selected,
    std::uint64_t first,
    std::uint64_t end,
    byte_buffer* output
) const
{
    std::vector<history_gap> gaps;
    walk(
        fs,
        info,
        selected,
        first,
        end,
        [&](const extent& run, auto from, auto to)
        {
            byte_buffer data;
            if (const auto cause = fs.history_payload(run, data))
            {
                require(!output, errc::io, "missing version data");
                if (!gaps.empty() && gaps.back().reason == *cause && gaps.back().end == from)
                {
                    gaps.back().end = to;
                }
                else
                {
                    gaps.push_back({from, to, *cause});
                }
            }
            else if (output)
            {
                std::ranges::copy(
                    std::span(data).subspan(from - run.offset, to - from),
                    std::span(*output).subspan(from - first).begin()
                );
            }
        }
    );
    return gaps;
}

shora_fs::history_view::history_view(const shora_fs& fs, std::uint64_t id, bool kept)
    : fs_(fs)
    , id_(id)
    , kept_(kept)
{
    if (kept_)
    {
        fs_.history().kept(id_);
    }
    else
    {
        fs_.history().find(id_);
    }
}

shora_fs::history_view shora_fs::open_point(std::uint64_t id) const
{
    return {*this, id};
}

std::optional<shora_fs::file> shora_fs::history_view::stat(std::uint64_t ino) const
{
    const auto entries = fs_.history().describe(fs_, id_, kept_);
    const auto it = entries.find(ino);
    return it == entries.end() ? std::nullopt : std::optional(it->second);
}

std::vector<shora_fs::file> shora_fs::history_view::list(std::uint64_t parent) const
{
    const auto entries = fs_.history().describe(fs_, id_, kept_);
    require(entries.contains(parent) && entries.at(parent).directory, errc::invalid, "not a historical directory");
    std::vector<file> out;
    for (const auto& [ino, f] : entries)
    {
        if (ino != root && f.parent == parent)
        {
            out.push_back(f);
        }
    }
    std::ranges::sort(out, {}, &file::name);
    return out;
}

std::optional<shora_fs::file> shora_fs::history_view::lookup(std::string_view path) const
{
    const auto entries = fs_.history().describe(fs_, id_, kept_);
    require(path.starts_with('/'), errc::invalid, "expected absolute path");
    const auto* current = &entries.at(root);
    while (path.size() > 1)
    {
        path.remove_prefix(1);
        auto name = path.substr(0, path.find('/'));
        require(valid_name(std::string(name)), errc::invalid, "invalid historical component");
        const auto it = std::ranges::find_if(
            entries,
            [&](const auto& e) { return e.second.parent == current->ino && e.second.name == name; }
        );
        if (it == entries.end())
        {
            return {};
        }
        current = &it->second;
        path.remove_prefix(name.size());
        if (!path.empty() && !current->directory)
        {
            return {};
        }
    }
    return *current;
}

std::vector<shora_fs::history_gap> shora_fs::history_view::scan(
    std::uint64_t ino,
    std::uint64_t offset,
    std::size_t length,
    byte_buffer* output
) const
{
    const auto& c = fs_.history();
    const auto entries = c.entries(fs_, id_, kept_);
    require(entries.contains(ino) && !entries.at(ino).directory, errc::invalid, "not a historical file");
    const auto& f = entries.at(ino);
    if (offset >= f.size || !length)
    {
        return {};
    }
    const auto n = std::min<std::uint64_t>(length, f.size - offset);
    if (output)
    {
        output->resize(n);
    }
    auto selected = c.select(entries, kept_ ? c.kept(id_).info.point : id_);
    return c.read(fs_, f, selected[ino], offset, offset + n, output);
}

std::vector<shora_fs::history_gap> shora_fs::history_view::missing(std::uint64_t ino) const
{
    return scan(ino, 0, SIZE_MAX, nullptr);
}

byte_buffer shora_fs::history_view::read(std::uint64_t ino, std::uint64_t offset, std::size_t length) const
{
    byte_buffer out;
    scan(ino, offset, length, &out);
    return out;
}
} // namespace tau::shora
