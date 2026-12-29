#include <tau/shora/fs/shora_fs.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <iostream>
#include <random>

namespace tau::shora::test
{
namespace
{
constexpr auto page = 4_KiB;
constexpr auto vol = "files";
constexpr unsigned limit = 40;
using mode = shora_fs::mode;

// Eager byte copies. Separate pages by holes so each distinct displaced
// page costs exactly one pair. A first fill below an old sparse EOF also
// leaves a token. The oracle has no mapping, CRC, chain or slot numbers.
struct saved_file
{
    std::string name;
    byte_buffer bytes;
    std::map<std::size_t, std::size_t> visible{};
    shora_fs::attributes attrs{};
    unsigned image = 0;
    std::uint64_t parent = 1;
    std::map<std::size_t, unsigned> tokens{};
};

using snapshot = std::map<std::uint64_t, saved_file>;

struct trace
{
    snapshot head{{1, {"/", {}}}};
    std::map<std::uint64_t, snapshot> copies;
    std::vector<shora_fs::history_point> points;
    unsigned serial = 0;

    void change(std::uint64_t ino, std::optional<std::size_t> page_start = {})
    {
        ++serial;
        for (auto& [id, view] : copies)
        {
            if (!view.contains(ino))
            {
                continue;
            }
            auto& file = view.at(ino);
            if (!file.image)
            {
                file.image = serial;
            }
            if (page_start && *page_start < file.bytes.size())
            {
                file.tokens.emplace(*page_start, serial);
            }
        }
    }

    std::size_t slots() const
    {
        std::set<unsigned> images;
        std::set<unsigned> tokens;
        for (const auto& [id, view] : copies)
        {
            for (const auto& [ino, f] : view)
            {
                if (f.image)
                {
                    images.insert(f.image);
                }
                for (auto [offset, token] : f.tokens)
                {
                    tokens.insert(token);
                }
            }
        }
        return images.size() * 2 + tokens.size() + points.size();
    }

    void sample(shora_fs& fs, unsigned step)
    {
        auto p = fs.sample(step);
        points.push_back(p);
        auto& saved = copies[p.id] = head;
        for (auto& [ino, f] : saved)
        {
            f.attrs = fs.stat(ino)->attrs;
        }
    }

    void resize(shora_fs& fs, std::uint64_t ino, std::size_t n)
    {
        auto& f = head.at(ino);
        fs.truncate(ino, n);
        if (n != f.bytes.size())
        {
            change(ino);
            for (auto& [at, length] : f.visible)
            {
                if (at + length > n)
                {
                    change(ino, at);
                    length = n > at ? n - at : 0;
                }
            }
            std::erase_if(f.visible, [](const auto& part) { return !part.second; });
            f.bytes.resize(n);
        }
    }

    void step(shora_fs& fs, std::mt19937& rng, unsigned number)
    {
        const auto choice = rng() % 12;
        if (head.size() < 3 || (head.size() < 5 && choice == 0))
        {
            auto name = "file" + std::to_string(number);
            const auto ino = fs.create(name).ino;
            change(1);
            head.emplace(ino, saved_file{name, {}});
            return;
        }
        const auto ino = std::next(head.begin(), static_cast<std::ptrdiff_t>(1 + rng() % (head.size() - 1)))->first;
        auto& f = head.at(ino);
        const auto at = 2 * page * (rng() % 4);
        if (choice < 4)
        {
            byte_buffer bytes(1 + rng() % page, static_cast<std::uint8_t>(rng()));
            fs.write(ino, at, bytes);
            change(ino, at);
            f.visible[at] = std::max(f.visible[at], bytes.size());
            f.bytes.resize(std::max(f.bytes.size(), at + bytes.size()));
            std::ranges::copy(bytes, std::span(f.bytes).subspan(at).begin());
        }
        else if (choice == 4)
        {
            resize(fs, ino, rng() % (8 * page));
        }
        else if (choice == 5)
        {
            fs.punch_hole(ino, at, page);
            if (f.visible.erase(at))
            {
                change(ino, at);
                std::ranges::fill(std::span(f.bytes).subspan(at, std::min(page, f.bytes.size() - at)), 0);
            }
        }
        else if (choice == 6)
        {
            fs.unlink(f.name);
            change(1);
            change(ino);
            for (auto [start, n] : f.visible)
            {
                change(ino, start);
            }
            head.erase(ino);
        }
        else if (choice == 7)
        {
            const auto other = ino == head.rbegin()->first ? std::next(head.begin())->first : head.rbegin()->first;
            fs.exchange(ino, other);
            std::swap(f.name, head.at(other).name);
            change(1);
            change(ino);
            change(other);
        }
        else if (choice == 8)
        {
            auto next = "moved" + std::to_string(number);
            fs.rename(f.name, next);
            f.name = next;
            change(1);
            change(ino);
        }
        else
        {
            sample(fs, number);
        }
    }

    void verify(const shora_fs& fs) const
    {
        check(fs.list_points() == points && fs.stats().history_slots == slots(), "wrong FIFO eviction or slot bill");
        check(fs.entry_count() + 1 == head.size(), "wrong live names");
        for (const auto& [ino, f] : head)
        {
            if (ino != 1)
            {
                check(fs.lookup(f.name)->ino == ino && fs.read(ino, 0, SIZE_MAX) == f.bytes, "wrong live bytes");
            }
        }
        for (const auto& [id, view] : copies)
        {
            auto old = fs.open_point(id);
            check(old.list().size() + 1 == view.size(), "wrong old names");
            for (const auto& [ino, f] : view)
            {
                auto stat = old.stat(ino);
                check(
                    stat && stat->name == f.name && stat->attrs == f.attrs && stat->size == f.bytes.size()
                        && stat->allocated == f.visible.size() * page,
                    "wrong historical stat"
                );
                if (ino != 1)
                {
                    check(
                        old.lookup("/" + f.name)->ino == ino && old.read(ino, 0, SIZE_MAX) == f.bytes
                            && old.missing(ino).empty(),
                        "wrong historical bytes"
                    );
                }
            }
        }
    }
};

// Track placements only from the observed WP deltas. A serial belonging
// to the head follows a relocation. Every other serial in a reset zone
// becomes irretrievable, even on subsequent identical writes.
void reset_trace(unsigned seed)
{
    std::mt19937 rng(seed);
    v9_rig rig({raid_layout::mirror, 2}, 12, 32_MiB, {4096, 64, 64, 0, 0});
    auto array = rig.create(8, 16_KiB);
    array->create_volume(vol, 8);
    shora_fs fs(*array, vol, mode::format, 384, 4);
    const auto ino = fs.create("file").ino;
    using serials = std::array<unsigned, 5>;
    serials live{};
    std::vector<std::size_t> zones{SIZE_MAX};
    std::map<std::uint64_t, serials> views;
    constexpr auto size = 10 * page;
    fs.truncate(ino, size);
    auto length = [](std::size_t i) { return i ? 19 * i : page; };
    auto contents = [&](std::size_t i, unsigned serial)
    { return byte_buffer(length(i), static_cast<std::uint8_t>(serial % 7)); };
    auto append = [&](std::size_t i)
    {
        const auto before = array->report_volume(vol);
        live[i] = static_cast<unsigned>(zones.size());
        fs.write(ino, 2 * i * page, contents(i, live[i]));
        const auto after = array->report_volume(vol);
        for (std::size_t j = 0; j < after.size(); ++j)
        {
            check(before[j].generation == after[j].generation, "unexpected foreground reset");
            if (before[j].wp < after[j].wp)
            {
                zones.push_back(j);
            }
        }
        check(zones.size() == live[i] + 1, "ambiguous trace destination");
    };
    for (std::size_t i = 0; i < live.size(); ++i)
    {
        append(i);
    }
    unsigned resets = 0;
    unsigned missing = 0;
    for (unsigned n = 0; n < 24; ++n)
    {
        views.emplace(fs.sample(n).id, live);
        for (unsigned k = 0; k < 5; ++k)
        {
            append(rng() % live.size());
        }
        const auto before = array->report_volume(vol);
        if (fs.collect())
        {
            ++resets;
            const auto after = array->report_volume(vol);
            auto dest = SIZE_MAX;
            auto source = SIZE_MAX;
            for (std::size_t z = 0; z < after.size(); ++z)
            {
                if (before[z].generation != after[z].generation)
                {
                    source = z;
                }
                if (before[z].wp < after[z].wp)
                {
                    dest = z;
                }
            }
            check(source != SIZE_MAX, "collection skipped reset");
            for (unsigned serial = 1; serial < zones.size(); ++serial)
            {
                if (zones[serial] == source)
                {
                    zones[serial] = std::ranges::find(live, serial) != live.end() ? dest : SIZE_MAX;
                }
            }
        }
        fs.sync();
        auto cut = rig.fork(power_cut_policy::drop_all);
        auto reopened = cut.open(false);
        shora_fs cold(*reopened, vol, mode::check);
        std::set<unsigned> displaced;
        byte_buffer expected(size);
        for (std::size_t i = 0; i < live.size(); ++i)
        {
            check(zones[live[i]] != SIZE_MAX, "lost a live serial");
            std::ranges::copy(contents(i, live[i]), std::span(expected).subspan(2 * i * page).begin());
        }
        check(
            cold.read(ino, 0, size) == expected && cold.list_points().size() == views.size(),
            "live recovery after GC"
        );
        for (const auto& [id, copy] : views)
        {
            const auto view = cold.open_point(id);
            std::vector<shora_fs::history_gap> gaps;
            for (std::size_t i = 0; i < copy.size(); ++i)
            {
                const auto at = 2 * i * page;
                if (copy[i] != live[i])
                {
                    displaced.insert(copy[i]);
                }
                if (zones.at(copy[i]) == SIZE_MAX)
                {
                    ++missing;
                    gaps.push_back({at, at + length(i), shora_fs::history_gap::cause::reset});
                    rejects([&] { view.read(ino, at, 1); });
                }
                else
                {
                    check(view.read(ino, at, length(i)) == contents(i, copy[i]), "wrong serial after reset");
                }
                const auto hole = 2 * page - length(i);
                check(view.read(ino, at + length(i), hole) == byte_buffer(hole), "lost or filled clipped hole");
            }
            check(view.missing(ino) == gaps, "wrong loss positions after reset");
        }
        check(cold.stats().history_slots == 3 * views.size() + displaced.size(), "wrong retained markers after reset");
    }
    check(resets && missing, "no history loss in reset trace");
    std::cout << "  seed=" << seed << " resets=" << resets << " checked gaps=" << missing << '\n';
}

// Independent physical bill. Each isolated page gets a unique serial.
// Only observed WP and generation changes tell us where its bytes went.
struct keep_oracle
{
    snapshot head;
    std::map<std::uint64_t, snapshot> cuts, kept;
    std::vector<std::size_t> placement{SIZE_MAX};
    unsigned resets = 0, promoted = 0, refused = 0, released = 0, evicted = 0;

    static void count(const snapshot& view, std::set<unsigned>& serials)
    {
        for (const auto& [ino, f] : view)
        {
            for (auto [at, id] : f.tokens)
            {
                serials.insert(id);
            }
        }
    }

    std::set<unsigned> owners() const
    {
        std::set<unsigned> result;
        count(head, result);
        for (const auto& [id, view] : kept)
        {
            count(view, result);
        }
        return result;
    }

    std::vector<shora_fs::history_gap> missing(const saved_file& f) const
    {
        std::vector<shora_fs::history_gap> gaps;
        for (auto [at, id] : f.tokens)
        {
            if (placement.at(id) == SIZE_MAX)
            {
                gaps.push_back({at, at + page, shora_fs::history_gap::cause::reset});
            }
        }
        return gaps;
    }

    static std::string path(const snapshot& view, std::uint64_t ino)
    {
        std::string name;
        while (ino != 1)
        {
            const auto& f = view.at(ino);
            name.insert(0, f.name);
            name.insert(0, "/");
            ino = f.parent;
        }
        return name.empty() ? "/" : name;
    }

    void compare(const snapshot& expected, const shora_fs::history_view& view, bool protected_view) const
    {
        for (const auto& [ino, f] : expected)
        {
            const auto info = view.lookup(path(expected, ino));
            check(
                info && info->ino == ino && info->size == f.bytes.size() && info->allocated == page * f.tokens.size()
                    && info->attrs == f.attrs,
                "wrong kept inode"
            );
            if (ino <= 3)
            {
                const auto n = std::ranges::count_if(
                    expected,
                    [&](const auto& item) { return item.first != 1 && item.second.parent == ino; }
                );
                check(view.list(ino).size() == static_cast<std::size_t>(n), "extra kept child");
                continue;
            }
            const auto gaps = missing(f);
            check((!protected_view || gaps.empty()) && view.missing(ino) == gaps, "wrong gaps in kept trace");
            for (std::size_t at = 0; at < f.bytes.size(); at += page)
            {
                if (f.tokens.contains(at) && placement.at(f.tokens.at(at)) == SIZE_MAX)
                {
                    rejects([&] { view.read(ino, at, 1); });
                }
                else
                {
                    check(
                        std::ranges::equal(view.read(ino, at, page), std::span(f.bytes).subspan(at, page)),
                        "wrong bytes in kept trace"
                    );
                }
            }
        }
    }

    void verify(shora_fs& cold)
    {
        const auto surviving = cold.list_points();
        check(cuts.size() >= surviving.size(), "resurrected point");
        while (cuts.size() > surviving.size())
        {
            cuts.erase(cuts.begin());
            ++evicted;
        }
        for (auto p : surviving)
        {
            compare(cuts.at(p.id), cold.open_point(p.id), false);
        }
        check(cold.list_keeps().size() == kept.size(), "missing or extra keep");
        for (const auto& [id, view] : kept)
        {
            compare(view, cold.open_keep(id), true);
        }
        std::set<unsigned> live;
        count(head, live);
        const auto total = owners().size();
        const auto bill = cold.stats();
        check(
            bill.live == live.size() * page && bill.kept_history == (total - live.size()) * page
                && bill.used == total * page,
            "independent kept bill mismatch"
        );
        for (const auto& [ino, f] : head)
        {
            if (ino > 3)
            {
                check(cold.read(ino, 0, SIZE_MAX) == f.bytes, "damaged head after keep or GC");
            }
        }
    }

    void promote(shora_fs& fs, std::mt19937& rng)
    {
        const auto point = cuts.empty() || rng() % 3 == 0 ? 0 : std::next(cuts.begin(), rng() % cuts.size())->first;
        auto view = point ? cuts.at(point) : head;
        const auto scope =
            rng() % 2 && view.size() > 3
                ? std::next(view.begin(), static_cast<std::ptrdiff_t>(3 + rng() % (view.size() - 3)))->first
                : 2 + rng() % 2;
        auto related = [&](std::uint64_t a, std::uint64_t b)
        {
            while (b != 1 && b != a)
            {
                b = view.at(b).parent;
            }
            return a == b;
        };
        snapshot selected;
        std::vector<shora_fs::keep_failure> failures;
        for (auto& [ino, f] : view)
        {
            if (related(scope, ino) || related(ino, scope))
            {
                if (auto gaps = missing(f); !gaps.empty())
                {
                    failures.push_back({ino, path(view, ino), std::move(gaps)});
                }
                selected.emplace(ino, f);
            }
        }
        const auto result = fs.keep(point, scope);
        check(result.missing == failures && result.kept.has_value() == failures.empty(), "wrong promotion report");
        if (result.kept)
        {
            kept.emplace(result.kept->id, std::move(selected));
            ++promoted;
        }
        else
        {
            ++refused;
        }
    }

    void step(shora_fs& fs, stripe_array& array, unsigned turn, std::mt19937& rng)
    {
        const auto before = array.report_volume(vol);
        const auto choice = rng() % 14;
        const auto parent = 1 + rng() % 3;
        const auto name = "f" + std::to_string(turn);
        if (head.size() < 6 || (head.size() < 9 && choice == 0))
        {
            const auto id = fs.create(name, parent).ino;
            head[id].name = name;
            head[id].parent = parent;
            return;
        }
        const auto ino = std::next(head.begin(), static_cast<std::ptrdiff_t>(3 + rng() % (head.size() - 3)))->first;
        auto& f = head.at(ino);
        if (choice <= 4)
        {
            const auto at = 2 * page * (rng() % 2);
            const byte_buffer data(page, static_cast<std::uint8_t>(turn % 11));
            fs.write(ino, at, data);
            f.bytes.resize(std::max(f.bytes.size(), at + page));
            std::ranges::copy(data, std::span(f.bytes).subspan(at).begin());
            const auto id = placement.size();
            f.tokens[at] = static_cast<unsigned>(id);
            const auto after = array.report_volume(vol);
            for (std::size_t z = 0; z < before.size(); ++z)
            {
                check(before[z].generation == after[z].generation, "unexpected implicit GC");
                if (after[z].wp > before[z].wp)
                {
                    placement.push_back(z);
                }
            }
            check(placement.size() == id + 1, "ambiguous page placement");
        }
        else if (choice == 5)
        {
            const auto size = page * (rng() % 4);
            fs.truncate(ino, size);
            f.bytes.resize(size);
            f.tokens.erase(f.tokens.lower_bound(size), f.tokens.end());
        }
        else if (choice == 6)
        {
            fs.rename(f.name, name, f.parent, parent);
            f.name = name;
            f.parent = parent;
        }
        else if (choice == 7)
        {
            fs.unlink(f.name, f.parent);
            head.erase(ino);
        }
        else if (choice <= 9)
        {
            cuts.emplace(fs.sample(turn).id, head);
        }
        else if (choice <= 11 && kept.size() < 5)
        {
            promote(fs, rng);
        }
        else if (choice <= 12 && !kept.empty())
        {
            auto it = std::next(kept.begin(), rng() % kept.size());
            fs.release(it->first);
            kept.erase(it);
            ++released;
        }
        else if (fs.collect())
        {
            const auto after = array.report_volume(vol);
            auto source = SIZE_MAX;
            auto dest = SIZE_MAX;
            for (std::size_t z = 0; z < before.size(); ++z)
            {
                if (before[z].generation != after[z].generation)
                {
                    source = z;
                }
                if (before[z].wp < after[z].wp)
                {
                    dest = z;
                }
            }
            check(source != SIZE_MAX, "expected physical turnover");
            ++resets;
            const auto retained = owners();
            for (unsigned i = 1; i < placement.size(); ++i)
            {
                if (placement[i] == source)
                {
                    placement[i] = retained.contains(i) ? dest : SIZE_MAX;
                }
            }
        }
    }
};

void keep_trace(unsigned seed)
{
    std::mt19937 rng(seed);
    v9_rig rig({raid_layout::mirror, 2}, 12, 32_MiB, {4096, 64, 64, 0, 0});
    auto array = rig.create(8, 16_KiB);
    array->create_volume(vol, 8);
    shora_fs fs(*array, vol, mode::format, 384, 4, shora_fs::history_options{20});
    keep_oracle t;
    t.head[1].name = "/";
    t.head[fs.mkdir("dir").ino].name = "dir";
    auto& sub = t.head[fs.mkdir("sub", 2).ino];
    sub.name = "sub";
    sub.parent = 2;
    for (unsigned turn = 0; turn < 250; ++turn)
    {
        for (auto& [ino, f] : t.head)
        {
            f.attrs = fs.stat(ino)->attrs;
        }
        t.step(fs, *array, turn, rng);
        fs.sync();
        auto disk = rig.fork(power_cut_policy::drop_all);
        auto a = disk.open(false);
        shora_fs cold(*a, vol, mode::check);
        t.verify(cold);
    }
    check(t.resets && t.promoted && t.evicted && t.released, "incomplete kept trace");
    std::cout << "  seed=" << seed << " keeps=" << t.promoted << " failed=" << t.refused << " released=" << t.released
              << " resets=" << t.resets << " expired=" << t.evicted << '\n';
}

} // namespace

void shorafs_history_traces()
{
    for (unsigned seed : {49, 1027, 4119, 65537})
    {
        keep_trace(seed);
        reset_trace(seed);
        std::mt19937 rng(seed);
        v9_rig rig({raid_layout::mirror, 2}, 12, 32_MiB, {4096, 1024, 1024, 0, 0});
        auto array = rig.create(8, 16_KiB);
        array->create_volume(vol, 8);
        shora_fs fs(*array, vol, mode::format, 384, 4, shora_fs::history_options{limit});
        trace t;
        unsigned evicted = 0;
        for (unsigned i = 0; i < 250; ++i)
        {
            t.step(fs, rng, i);
            while (t.slots() > limit)
            {
                t.copies.erase(t.points.front().id);
                t.points.erase(t.points.begin());
                ++evicted;
            }
            fs.sync();
            auto cut = rig.fork(power_cut_policy::drop_all);
            auto a = cut.open(false);
            shora_fs cold(*a, vol, mode::check);
            t.verify(cold);
        }
        std::cout << "  seed=" << seed << " recovered=250 evicted=" << evicted << '\n';
    }
}

void shorafs_history_splits()
{
    constexpr auto size = 8_MiB;
    v9_rig base({raid_layout::mirror, 2}, 12, 32_MiB, {4096, 4096, 4096, 0, 0});
    byte_buffer bytes(size);
    for (std::size_t i = 0; i < bytes.size(); ++i)
    {
        bytes[i] = static_cast<std::uint8_t>(i % 251 + i / page / 251);
    }
    std::uint64_t id = 0;
    {
        auto a = base.create(8, 64_KiB);
        a->create_volume(vol, 8);
        shora_fs fs(*a, vol, mode::format, 384, 4);
        fs.write(fs.create("dense").ino, 0, bytes);
        check(fs.extent_count(2) == 1, "need one large run");
        id = fs.sample(0).id;
        a->checkpoint();
    }
    const byte_buffer patch(page, 33);
    auto expected = bytes;
    for (std::size_t at = 0; at < size; at += page)
    {
        v9_rig copy(base);
        {
            auto a = copy.open();
            shora_fs fs(*a, vol, mode::mount);
            fs.write(2, at, patch);
            fs.sync();
        }
        copy.restart();
        auto a = copy.open(false);
        shora_fs fs(*a, vol, mode::check);
        std::ranges::copy(patch, std::span(expected).subspan(at).begin());
        check(
            fs.stats().history_slots == 4 && fs.open_point(id).read(2, 0, size) == bytes
                && fs.read(2, 0, size) == expected,
            "split or rebased CRC"
        );
        std::ranges::copy(std::span(bytes).subspan(at, page), std::span(expected).subspan(at).begin());
    }
    std::cout << "  2048 single-page replacements in one 8 MiB extent\n";
}
} // namespace tau::shora::test
