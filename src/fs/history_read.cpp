#include "history.hpp"

#include <algorithm>
#include <ranges>

namespace tau::shora
{
const shora_fs::catalogue::point& shora_fs::catalogue::find(std::uint64_t id) const
{
    const auto it = std::ranges::lower_bound(points, id, {}, [](const point& p) { return p.info.id; });
    require(it != points.end() && it->info.id == id, errc::unavailable, "expired history point");
    return *it;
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
    for (const auto& entry : std::views::reverse(prior))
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
    for (const auto& u : records)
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

shora_fs::catalogue::namespace_map shora_fs::catalogue::describe(const shora_fs& fs, std::uint64_t id) const
{
    auto entries = names(fs, find(id));
    auto ranges = select(entries, id);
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

void shora_fs::catalogue::validate(const shora_fs& fs)
{
    if (!points.empty())
    {
        const auto& latest = points.back();
        require(latest.info.time_ns == sampled, errc::corrupt, "bad history clock");
        require(
            changed || (latest.high == fs.next_ && (prior.empty() || prior.back().death < latest.info.id)),
            errc::corrupt,
            "inconsistent history change flag"
        );
    }
    std::map<std::uint64_t, bool> types;
    for (const auto& [ino, item] : fs.nodes_)
    {
        types.emplace(ino, item.info.directory);
    }
    std::map<std::uint64_t, std::vector<std::uint64_t>> deaths;
    std::uint64_t last = 0;
    auto check_death = [&](std::uint64_t death)
    {
        const auto p = std::ranges::lower_bound(points, death, {}, [](const point& cut) { return cut.info.id; });
        require(
            death >= last && death <= fs.transaction_ && p != points.begin()
                && (p == points.end() || p->info.id != death),
            errc::corrupt,
            "invalid history death"
        );
        last = death;
        return std::prev(p);
    };
    for (auto& i : prior)
    {
        const auto p = check_death(i.death);
        auto& times = deaths[i.info.ino];
        require(
            i.info.ino < p->high && (times.empty() || times.back() < p->info.id)
                && types.emplace(i.info.ino, i.info.directory).first->second == i.info.directory,
            errc::corrupt,
            "invalid or unselected before-image"
        );
        times.push_back(i.death);
        i.link.last = p->info.id;
    }
    last = 0;
    std::uint64_t end = 0;
    std::uint64_t owner = 0;
    for (const auto& u : records)
    {
        if (u.death != last)
        {
            end = 0;
            owner = u.ino;
        }
        const auto p = check_death(u.death);
        require(
            u.ino == owner && u.ino < p->high && u.run.offset >= end && types.contains(u.ino) && !types.at(u.ino),
            errc::corrupt,
            "misdirected or overlapping undo"
        );
        end = u.run.end();
    }
    for (const auto& p : points)
    {
        const auto entries = names(fs, p);
        std::set<key> children;
        std::map<std::uint64_t, path_state> path{{root, path_state::connected}};
        auto selected = select(entries, p.info.id);
        for (const auto& [ino, f] : entries)
        {
            require(children.emplace(f.parent, f.name).second, errc::corrupt, "duplicate history name");
            auto at = ino;
            while (path[at] != path_state::connected)
            {
                require(path[at] == path_state::unseen, errc::corrupt, "cycle in history");
                path[at] = path_state::visiting;
                at = entries.at(at).parent;
                require(entries.contains(at) && entries.at(at).directory, errc::corrupt, "invalid historical parent");
            }
            for (at = ino; path[at] == path_state::visiting; at = entries.at(at).parent)
            {
                path[at] = path_state::connected;
            }
            if (!f.directory)
            {
                const auto& ranges = selected[ino];
                if (!ranges.empty())
                {
                    // The first content edit also saves the named inode.
                    // For a hidden handle the unlink saved it earlier.
                    const auto& times = deaths[ino];
                    const auto image_at = std::ranges::upper_bound(times, p.info.id);
                    for (const auto& [offset, u] : ranges)
                    {
                        require(
                            image_at != times.end() && *image_at <= u->death,
                            errc::corrupt,
                            "undo without an inode before-image"
                        );
                        records.at(u - records.data()).link.last = p.info.id;
                    }
                }
                if (f.size % page)
                {
                    walk(fs, f, ranges, f.size - 1, f.size, [](const extent&, auto, auto) {});
                }
            }
        }
    }
    require(
        std::ranges::all_of(records, [](const undo& u) { return u.link.last != 0; }),
        errc::corrupt,
        "unselected undo"
    );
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

shora_fs::history_view::history_view(const shora_fs& fs, std::uint64_t id)
    : fs_(fs)
    , id_(id)
{
    fs_.history().find(id_);
}

shora_fs::history_view shora_fs::open_point(std::uint64_t id) const
{
    return {*this, id};
}

std::optional<shora_fs::file> shora_fs::history_view::stat(std::uint64_t ino) const
{
    const auto entries = fs_.history().describe(fs_, id_);
    const auto it = entries.find(ino);
    return it == entries.end() ? std::nullopt : std::optional(it->second);
}

std::vector<shora_fs::file> shora_fs::history_view::list(std::uint64_t parent) const
{
    const auto entries = fs_.history().describe(fs_, id_);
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
    const auto entries = fs_.history().describe(fs_, id_);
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
    const auto entries = c.names(fs_, c.find(id_));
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
    auto selected = c.select(entries, id_);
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
