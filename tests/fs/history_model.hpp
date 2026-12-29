#pragma once
// RFC 0049. Four bytes per page so a shrink can split even the last
// page. Short vectors replace the live AVL. Each undo covers one page.
#include <tau/shora/base/base.hpp>

#include <algorithm>
#include <array>
#include <map>
#include <ranges>
#include <set>

namespace tau::shora::test::history
{
constexpr std::size_t page = 4;
constexpr unsigned pages = 8, zones = 5, capacity = 16;
constexpr unsigned limit = 40; // Physical history slots in this tiny arena.

struct file
{
    unsigned directory, name, size, mode, modified;
    bool operator==(const file&) const = default;
};

using tree = std::map<unsigned, file>;

struct scope
{
    unsigned ino = 0;
    unsigned directory = 0;
};

struct keep
{
    unsigned point;
    tree names;
};

struct slice
{
    unsigned ino, offset, length; // Visible bytes. Physical length rounds up.
    unsigned zone, generation, start;
    std::uint32_t crc;

    unsigned physical() const
    {
        return (length + page - 1) / page * page;
    }
};

struct key
{
    unsigned ino, offset, death;
    auto operator<=>(const key&) const = default;
};

struct gap
{
    unsigned ino, first, end;
    bool operator==(const gap&) const = default;
};

using counts = std::array<unsigned, zones>;

struct usage
{
    counts live{}, kept{};
    bool operator==(const usage&) const = default;
};

struct index
{
    unsigned transaction = 0, next = 1;
    std::optional<unsigned> quota;
    tree head;
    std::vector<slice> live;
    std::map<unsigned, unsigned> points; // Cut -> first inode not yet issued.
    std::map<std::pair<unsigned, unsigned>, file> prior;
    std::map<key, slice> undo;
    std::map<unsigned, keep> keeps;
    usage charged;

    tree names(unsigned point) const
    {
        if (!point)
        {
            return head;
        }
        tree result;
        require(points.contains(point), errc::unavailable, "expired point");
        const auto high = points.at(point);
        for (const auto& [ino, entry] : head)
        {
            if (ino < high)
            {
                result.emplace(ino, entry);
            }
        }
        for (const auto& [k, entry] : std::views::reverse(prior))
        {
            const auto [ino, death] = k;
            if (ino < high && point < death)
            {
                result.insert_or_assign(ino, entry);
            }
        }
        return result;
    }

    // A reset does not remove an entry. Even a missing first successor
    // masks every later successor, including the current tree.
    const slice* resolve(unsigned point, unsigned ino, unsigned offset) const
    {
        if (point)
        {
            auto it = undo.upper_bound({ino, offset, point});
            if (it != undo.end() && it->first.ino == ino && it->first.offset == offset)
            {
                return &it->second;
            }
        }
        for (const auto& run : live)
        {
            if (run.ino == ino && run.offset <= offset && offset < run.offset + run.length)
            {
                return &run;
            }
        }
        return nullptr;
    }

    bool retained(const slice& part) const
    {
        for (const auto& [id, view] : keeps)
        {
            const auto it = view.names.find(part.ino);
            if (it != view.names.end() && part.offset < it->second.size
                && resolve(view.point, part.ino, part.offset) == &part)
            {
                return true;
            }
        }
        return false;
    }

    std::size_t slots() const
    {
        auto n = points.size() + 2 * prior.size() + undo.size();
        for (const auto& [id, view] : keeps)
        {
            n += 1 + 2 * view.names.size();
        }
        return n;
    }
};

struct zone
{
    unsigned generation = 1;
    byte_buffer bytes;
};

struct image
{
    index catalog;
    std::array<zone, zones> bands{};

    counts reclaimable_history() const
    {
        counts cached{};
        for (const auto& [k, part] : catalog.undo)
        {
            if (part.zone != zones && part.generation == bands.at(part.zone).generation && !catalog.retained(part))
            {
                cached[part.zone] += part.physical();
            }
        }
        return cached;
    }

    std::span<const std::uint8_t> load(const slice& part) const
    {
        const auto& z = bands.at(part.zone);
        if (z.generation != part.generation || part.start + part.physical() > z.bytes.size())
        {
            return {};
        }
        const auto data = std::span(z.bytes).subspan(part.start, part.physical());
        return crc32c(data) == part.crc ? data : std::span<const std::uint8_t>{};
    }

    // nullopt is an error at exactly this byte. A mapped zero is data.
    std::vector<std::optional<std::uint8_t>> read(unsigned id, unsigned ino) const
    {
        const auto hold = catalog.keeps.find(id);
        const auto point = hold == catalog.keeps.end() ? id : hold->second.point;
        const auto names = hold == catalog.keeps.end() ? catalog.names(id) : hold->second.names;
        require(names.contains(ino), errc::unavailable, "outside view");
        const auto size = names.at(ino).size;
        std::vector<std::optional<std::uint8_t>> out(size, 0);
        for (unsigned pos = 0; pos < size; pos += page)
        {
            const auto* part = catalog.resolve(point, ino, pos);
            if (!part || part->zone == zones) // Implicit or recorded hole.
            {
                continue;
            }
            const auto data = load(*part);
            const auto end = std::min<std::size_t>({size, pos + page, part->offset + part->length});
            for (auto i = pos; i < end; ++i)
            {
                if (data.empty())
                {
                    out[i].reset();
                }
                else
                {
                    out[i] = data[i - part->offset];
                }
            }
        }
        return out;
    }

    // Derive ownership by walking the views. GC instead iterates records.
    // Do not trust either the per-zone counts or the victim plan.
    void audit() const
    {
        std::set<const slice*> pinned;
        for (const auto& [id, view] : catalog.keeps)
        {
            for (const auto& [ino, entry] : view.names)
            {
                for (unsigned at = 0; at < entry.size; at += page)
                {
                    pinned.insert(catalog.resolve(view.point, ino, at));
                }
            }
        }
        usage total;
        std::array<std::array<bool, capacity>, zones> occupied{};
        auto claim = [&](const slice& part, counts* bill)
        {
            require(part.length && part.offset % page == 0 && part.start % page == 0, errc::corrupt, "bad slice");
            if (!bill && bands.at(part.zone).generation > part.generation)
            {
                return;
            }
            const auto& z = bands.at(part.zone);
            require(
                z.generation == part.generation && part.start + part.physical() <= z.bytes.size(),
                errc::corrupt,
                "stale claim"
            );
            // An unreadable cache payload cannot pin a victim. Its
            // metadata must still be checked for overlap with an owner.
            require(!bill || !load(part).empty(), errc::corrupt, "bad owner checksum");
            for (unsigned i = 0; i < part.physical(); i += page)
            {
                auto& taken = occupied.at(part.zone).at((part.start + i) / page);
                require(!taken, errc::corrupt, "duplicate physical claim");
                taken = true;
            }
            if (bill)
            {
                bill->at(part.zone) += part.physical();
            }
        };
        for (const auto& run : catalog.live)
        {
            require(run.offset + run.length <= catalog.head.at(run.ino).size, errc::corrupt, "past EOF");
            claim(run, &total.live);
        }
        for (const auto& [k, part] : catalog.undo)
        {
            require(
                k.ino == part.ino && k.offset == part.offset && part.length <= page && k.death
                    && k.death <= catalog.transaction,
                errc::corrupt,
                "bad undo key"
            );
            if (part.zone != zones)
            {
                claim(part, pinned.contains(&part) ? &total.kept : nullptr);
            }
        }
        require(total == catalog.charged && catalog.slots() <= limit, errc::corrupt, "incorrect accounting");
    }

    void reset(unsigned source)
    {
        audit();
        require(!catalog.charged.live.at(source) && !catalog.charged.kept.at(source), errc::resource, "owned zone");
        auto& z = bands.at(source);
        ++z.generation;
        z.bytes.clear();
    }
};

class edit
{
    image& disk_;
    index next_;
    unsigned dest_ = 0;
    byte_buffer append_;
    bool moving_ = false;

    slice stage(unsigned ino, unsigned offset, unsigned length, std::span<const std::uint8_t> bytes)
    {
        const auto& z = disk_.bands.at(dest_);
        const auto start = z.bytes.size() + append_.size();
        require(start + bytes.size() <= page * capacity, errc::no_space, "no append space");
        append_.insert(append_.end(), bytes.begin(), bytes.end());
        return {ino, offset, length, dest_, z.generation, static_cast<unsigned>(start), crc32c(bytes)};
    }

    slice split(const slice& run, unsigned first, unsigned end) const
    {
        const auto bytes = disk_.load(run);
        require(!bytes.empty(), errc::corrupt, "bad split source");
        auto part = run;
        part.offset = first;
        part.length = std::min(end, run.offset + run.length) - first;
        part.start += first - run.offset;
        part.crc = crc32c(bytes.subspan(first - run.offset, part.physical()));
        return part;
    }

    // No live birth stamp. Only save a before-image if some cut would
    // still consult this live page, including a hole below an older EOF.
    void save(unsigned ino, unsigned at)
    {
        const auto& old = disk_.catalog;
        const auto* run = old.resolve(0, ino, at);
        auto follows = [&](unsigned point, const tree& names)
        {
            const auto it = names.find(ino);
            return it != names.end() && at < it->second.size && old.resolve(point, ino, at) == run;
        };
        const auto cached = [&](const auto& p) { return follows(p.first, old.names(p.first)); };
        const auto held = [&](const auto& p) { return follows(p.second.point, p.second.names); };
        if (std::ranges::any_of(old.points, cached) || std::ranges::any_of(old.keeps, held))
        {
            const slice hole{ino, at, page, zones, 0, 0, 0};
            next_.undo.emplace(key{ino, at, next_.transaction}, run ? split(*run, at, at + page) : hole);
        }
    }

    void replace(unsigned ino, unsigned first, unsigned end, bool writing = false)
    {
        for (auto pos = first; pos < end; pos += page)
        {
            if (writing || disk_.catalog.resolve(0, ino, pos))
            {
                save(ino, pos);
            }
        }
        next_.live.clear();
        for (const auto& run : disk_.catalog.live)
        {
            const auto last = run.offset + run.length;
            if (run.ino != ino || last <= first || run.offset >= end)
            {
                next_.live.push_back(run);
                continue;
            }
            next_.charged.live[run.zone] -= run.physical();
            auto retain = [&](unsigned from, unsigned to)
            {
                auto part = split(run, from, to);
                next_.charged.live[run.zone] += part.physical();
                next_.live.push_back(part);
            };
            if (run.offset < first)
            {
                retain(run.offset, first);
            }
            if (end < last)
            {
                retain(end, last);
            }
        }
    }

    void install(unsigned ino, unsigned first, unsigned length, const byte_buffer& bytes)
    {
        next_.live.push_back(stage(ino, first, length, bytes));
        next_.charged.live[dest_] += bytes.size();
    }

    void remember(unsigned ino)
    {
        const auto& old = disk_.catalog;
        if (!old.points.empty())
        {
            const auto [cut, high] = *old.points.rbegin();
            auto it = old.prior.upper_bound({ino, cut});
            if (ino < high && (it == old.prior.end() || it->first.first != ino))
            {
                next_.prior.emplace(std::pair{ino, next_.transaction}, old.head.at(ino));
            }
        }
    }

    void prune()
    {
        for (auto it = next_.undo.begin(); it != next_.undo.end();)
        {
            const auto& part = it->second;
            const auto selected = [&](const auto& p)
            {
                auto names = next_.names(p.first);
                return names.contains(part.ino) && names.at(part.ino).size > part.offset
                       && next_.resolve(p.first, part.ino, part.offset) == &part;
            };
            if (next_.retained(part) || std::ranges::any_of(next_.points, selected))
            {
                ++it;
            }
            else
            {
                it = next_.undo.erase(it);
            }
        }
        for (auto it = next_.prior.begin(); it != next_.prior.end();)
        {
            const auto ino = it->first.first;
            const auto selected = [&](const auto& p)
            { return ino < p.second && next_.prior.upper_bound({ino, p.first}) == it; };
            if (std::ranges::any_of(next_.points, selected))
            {
                ++it;
            }
            else
            {
                it = next_.prior.erase(it);
            }
        }
    }

public:
    explicit edit(image& disk)
        : disk_(disk)
        , next_(disk.catalog)
    {
        ++next_.transaction;
    }

    void create(unsigned directory, unsigned name)
    {
        next_.head.emplace(next_.next++, file{directory, name, 0, 0600, next_.transaction});
    }

    void rename(unsigned ino, unsigned directory, unsigned name, unsigned mode)
    {
        remember(ino);
        auto& entry = next_.head.at(ino);
        entry = {directory, name, entry.size, mode, entry.modified};
    }

    void write(unsigned ino, unsigned first, const byte_buffer& bytes, unsigned dest)
    {
        const unsigned end = first + bytes.size();
        require(
            first % page == 0 && !bytes.empty() && end % page == 0 && end <= pages * page,
            errc::bounds,
            "invalid write"
        );
        dest_ = dest;
        replace(ino, first, end, true);
        install(ino, first, bytes.size(), bytes);
        remember(ino);
        auto& entry = next_.head.at(ino);
        entry.size = std::max(end, entry.size);
        entry.modified = next_.transaction;
    }

    void truncate(unsigned ino, unsigned size, unsigned dest)
    {
        require(size <= pages * page, errc::bounds, "too large");
        remember(ino);
        auto& current = next_.head.at(ino).size;
        if (size < current)
        {
            const auto first = size / page * page;
            const auto* run = disk_.catalog.resolve(0, ino, first);
            const bool clip = first != size && run && run->offset + run->length > size;
            replace(ino, clip ? first : (size + page - 1) / page * page, pages * page);
            if (clip)
            {
                auto bytes = disk_.load(*run);
                require(!bytes.empty(), errc::corrupt, "bad tail");
                byte_buffer edge(page);
                std::copy_n(bytes.begin() + (first - run->offset), size - first, edge.begin());
                dest_ = dest;
                install(ino, first, size - first, edge);
            }
        }
        current = size;
        next_.head.at(ino).modified = next_.transaction;
    }

    void erase(unsigned ino)
    {
        remember(ino);
        replace(ino, 0, pages * page);
        next_.head.erase(ino);
    }

    void point()
    {
        next_.points.emplace(next_.transaction, next_.next);
    }

    // Zero requests the present. Validate the whole scope before installing
    // a single descriptor. A failed promotion returns every missing interval.
    std::vector<gap> pin(unsigned point, scope which)
    {
        auto selected = next_.names(point);
        std::erase_if(
            selected,
            [&](const auto& p)
            {
                return (which.ino && which.ino != p.first)
                       || (which.directory && which.directory != p.second.directory);
            }
        );
        require(!which.ino || !selected.empty(), errc::invalid, "no such version");
        std::vector<gap> missing;
        for (const auto& [ino, entry] : selected)
        {
            const auto data = disk_.read(point, ino);
            for (unsigned i = 0; i < data.size(); ++i)
            {
                if (!data[i])
                {
                    if (missing.empty() || missing.back().ino != ino || missing.back().end != i)
                    {
                        missing.push_back({ino, i, i});
                    }
                    ++missing.back().end;
                }
            }
        }
        if (missing.empty())
        {
            next_.keeps.emplace(next_.transaction, keep{point ? point : next_.transaction, std::move(selected)});
        }
        return missing;
    }

    void release(unsigned id)
    {
        require(next_.keeps.erase(id), errc::invalid, "unknown keep");
        prune();
    }

    void evict()
    {
        require(!next_.points.empty(), errc::invalid, "no cached point");
        next_.points.erase(next_.points.begin());
        prune();
    }

    void move(unsigned source, unsigned dest)
    {
        require(source != dest, errc::invalid, "same zone");
        moving_ = true;
        dest_ = dest;
        auto relocate = [&](slice& part)
        {
            const auto bytes = disk_.load(part);
            require(!bytes.empty(), errc::corrupt, "invalid move");
            part = stage(part.ino, part.offset, part.length, bytes);
        };
        for (auto& run : next_.live)
        {
            if (run.zone == source)
            {
                next_.charged.live[source] -= run.physical();
                next_.charged.live[dest] += run.physical();
                relocate(run);
            }
        }
        // The key order groups kept pages by file and offset. Adjacent
        // fragments share the append while keeping independent CRCs.
        for (auto& [k, part] : next_.undo)
        {
            if (part.zone == source && next_.retained(part))
            {
                relocate(part);
            }
        }
    }

    // The test crashes after each possible appended page. No selector,
    // keep, or accounting change becomes durable until the index switch.
    template <class Cut>
    void publish(Cut cut)
    {
        next_.charged.kept.fill(0);
        unsigned held = 0;
        for (const auto& [k, part] : next_.undo)
        {
            if (part.zone != zones && next_.retained(part))
            {
                next_.charged.kept[part.zone] += part.physical();
                held += part.physical();
            }
        }
        require(next_.slots() <= limit && (!next_.quota || held <= *next_.quota), errc::no_space, "history full");
        // Even a metadata-only promotion can pin the victim about to
        // return the last empty zone. Release must work in that window.
        if (!moving_ && (!append_.empty() || next_.keeps.size() > disk_.catalog.keeps.size()))
        {
            const auto empty = std::ranges::count_if(disk_.bands, [](const zone& z) { return z.bytes.empty(); });
            const bool opening = !append_.empty() && disk_.bands[dest_].bytes.empty();
            require(empty > static_cast<int>(opening), errc::no_space, "evacuation reserve");
        }
        auto& out = disk_.bands[dest_].bytes;
        for (std::size_t i = 0; i < append_.size(); i += page)
        {
            out.insert(out.end(), append_.begin() + i, append_.begin() + i + page);
            cut();
        }
        disk_.catalog = std::move(next_);
    }
};
} // namespace tau::shora::test::history
