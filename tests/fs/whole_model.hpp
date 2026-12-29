#pragma once
#include <tau/shora/fs/logged_session.hpp>
#include "../support/harness.hpp"

#include <algorithm>
#include <map>
#include <memory>
#include <set>

#include <unistd.h>

namespace tau::shora::test::whole
{
using id = std::uint64_t;
using attrs = shora_fs::attributes;
constexpr id root = 1;

// Big holes cost nothing. A snapshot shares immutable pages with its
// predecessor. No physical addresses, zone counters or extent boundaries.
struct contents
{
    static constexpr id page = 4096;
    id size = 0;
    std::map<id, std::shared_ptr<const byte_buffer>> data;

    byte_buffer read(id pos, id length) const
    {
        byte_buffer out(std::min(length, size - std::min(size, pos)));
        const auto end = pos + out.size();
        for (auto it = data.lower_bound(pos / page * page); it != data.end() && it->first < end; ++it)
        {
            const auto start = std::max(it->first, pos);
            const auto n = std::min(end, it->first + page) - start;
            std::ranges::copy(
                std::span(*it->second).subspan(start - it->first, n),
                std::span(out).subspan(start - pos).begin()
            );
        }
        return out;
    }

    void put(id pos, std::span<const std::uint8_t> bytes)
    {
        if (!bytes.empty())
        {
            size = std::max(size, pos + bytes.size());
        }
        while (!bytes.empty())
        {
            const auto n = std::min(page - pos % page, bytes.size());
            auto& p = data[pos / page * page];
            auto copy = p ? std::make_shared<byte_buffer>(*p) : std::make_shared<byte_buffer>(page);
            std::ranges::copy(bytes.first(n), std::span(*copy).subspan(pos % page).begin());
            p = std::move(copy);
            bytes = bytes.subspan(n);
            pos += n;
        }
    }

    void clear(id pos, id end)
    {
        for (auto it = data.lower_bound(pos / page * page); it != data.end() && it->first < end;)
        {
            const auto first = std::max(it->first, pos) - it->first;
            const auto stop = std::min(page, end - it->first);
            if (!first && (stop == page || end >= size))
            {
                it = data.erase(it);
            }
            else
            {
                auto copy = std::make_shared<byte_buffer>(*it->second);
                std::ranges::fill(std::span(*copy).subspan(first, stop - first), 0);
                it->second = std::move(copy);
                ++it;
            }
        }
    }
};

struct node
{
    id parent;
    std::string name;
    bool directory;
    attrs attr;
    contents bytes{};

    void changed()
    {
        attr.mtime_ns = 0;
        if (!directory)
        {
            attr.mode &= ~06000U;
        }
    }
};

using tree = std::map<id, node>;

inline bool below(const tree& nodes, id child, id ancestor)
{
    while (child && child != ancestor && child != root)
    {
        child = nodes.at(child).parent;
    }
    return child == ancestor;
}

inline tree scope(const tree& nodes, id target)
{
    tree out;
    for (const auto& [ino, file] : nodes)
    {
        if (file.parent && (below(nodes, ino, target) || below(nodes, target, ino)))
        {
            out.emplace(ino, file);
        }
    }
    return out;
}

struct snapshot
{
    id target;
    tree nodes;
};

struct model
{
    id next = 2;
    tree nodes{{root, {root, "/", true, {geteuid(), getegid(), 0700}}}};
    std::map<id, std::shared_ptr<const snapshot>> points, keeps;

    void drop(id ino, bool held)
    {
        if (held)
        {
            nodes.at(ino).parent = 0;
        }
        else
        {
            nodes.erase(ino);
        }
    }
};

// A generated time is positive. Explicit times use negative values so
// a lost utimens or an accidental update cannot hide behind clock skew.
inline bool matches(const node& file, const shora_fs::file& f, bool pending = false)
{
    const auto& a = file.attr;
    const auto& b = f.attrs;
    return f.parent == file.parent && (!file.parent || f.name == file.name) && f.directory == file.directory
           && f.size == file.bytes.size && a.mode == b.mode && a.uid == b.uid && a.gid == b.gid && b.ctime_ns > 0
           && (a.atime_ns ? a.atime_ns == b.atime_ns : b.atime_ns > 0)
           && (a.mtime_ns ? a.mtime_ns == b.mtime_ns : pending || b.mtime_ns > 0);
}

template <class Fs>
bool listing(const Fs& fs, const tree& nodes, id parent)
{
    std::set<id> expected;
    for (const auto& [ino, entry] : nodes)
    {
        if (ino != root && entry.parent == parent)
        {
            expected.insert(ino);
        }
    }
    for (const auto& child : fs.list(parent))
    {
        if (!expected.erase(child.ino) || !matches(nodes.at(child.ino), child, true))
        {
            return false;
        }
    }
    return expected.empty();
}

template <class Fs>
bool same_bytes(const Fs& fs, id ino, const contents& bytes)
{
    // Compare every byte of small files. For a large sparse hole also
    // check that SEEK_DATA cannot find a stray mapping inside it.
    for (id pos = 0; pos < bytes.size;)
    {
        const auto next = bytes.data.lower_bound(pos);
        const auto stop = next == bytes.data.end() ? bytes.size : next->first;
        if (stop > pos + 1_MiB)
        {
            const auto found = fs.seek(ino, pos, shora_fs::seek_target::data);
            if ((found && *found < stop) || fs.read(ino, pos, 4096) != bytes.read(pos, 4096))
            {
                return false;
            }
            pos = stop - 4096;
        }
        const auto n = std::min<id>(64_KiB, bytes.size - pos);
        if (fs.read(ino, pos, n) != bytes.read(pos, n))
        {
            return false;
        }
        pos += n;
    }
    return fs.read(ino, bytes.size, 7).empty();
}

inline bool historical(const shora_fs::history_view& view, const tree& nodes, bool kept)
{
    for (const auto& [ino, file] : nodes)
    {
        const auto info = view.stat(ino);
        if (!info || !matches(file, *info))
        {
            return false;
        }
        if (file.directory)
        {
            if (!listing(view, nodes, ino))
            {
                return false;
            }
            continue;
        }
        id pos = 0;
        for (const auto& gap : view.missing(ino))
        {
            if (kept || gap.reason != shora_fs::history_gap::cause::reset || gap.first < pos || gap.end <= gap.first
                || gap.end > file.bytes.size
                || view.read(ino, pos, gap.first - pos) != file.bytes.read(pos, gap.first - pos))
            {
                return false;
            }
            rejects([&] { view.read(ino, gap.first, 1); });
            pos = gap.end;
        }
        if (view.read(ino, pos, SIZE_MAX) != file.bytes.read(pos, SIZE_MAX))
        {
            return false;
        }
    }
    return true;
}

inline bool history(const shora_fs& fs, const model& m)
{
    const auto points = fs.list_points();
    if (points.size() != m.points.size() || fs.list_keeps().size() != m.keeps.size())
    {
        return false;
    }
    for (auto p : points)
    {
        if (!m.points.contains(p.id) || !historical(fs.open_point(p.id), m.points.at(p.id)->nodes, false))
        {
            return false;
        }
    }
    for (auto k : fs.list_keeps())
    {
        if (!m.keeps.contains(k.id) || k.ino != m.keeps.at(k.id)->target
            || !historical(fs.open_keep(k.id), m.keeps.at(k.id)->nodes, true))
        {
            return false;
        }
    }
    return true;
}

template <class Fs>
const char* difference(const Fs& fs, const model& m, bool deep = true)
{
    auto orphans = fs.orphans();
    std::ranges::sort(orphans);
    std::vector<id> hidden;
    for (const auto& [ino, file] : m.nodes)
    {
        const auto info = fs.stat(ino);
        bool pending = false;
        if constexpr (std::is_same_v<Fs, shora_fs>)
        {
            pending = fs.pending_data(ino);
        }
        if (!info || info->ino != ino || !matches(file, *info, pending))
        {
            return "inode or attributes";
        }
        if (!file.parent)
        {
            hidden.push_back(ino);
        }
        else if (ino != root)
        {
            const auto named = fs.lookup(file.name, file.parent);
            if (!named || named->ino != ino || !matches(file, *named, pending))
            {
                return "lookup";
            }
        }
        if (file.directory && !listing(fs, m.nodes, ino))
        {
            return "directory";
        }
        if (deep && !file.directory && !same_bytes(fs, ino, file.bytes))
        {
            return "contents";
        }
    }
    if (orphans != hidden || fs.stat(m.next))
    {
        return "orphan or extra inode";
    }
    if constexpr (std::is_same_v<Fs, shora_fs>)
    {
        if (deep && fs.format_version() == 4 && !history(fs, m))
        {
            return "history";
        }
    }
    return nullptr;
}
} // namespace tau::shora::test::whole
