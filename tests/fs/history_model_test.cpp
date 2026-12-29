#include "../support/cases.hpp"
#include "../support/harness.hpp"
#include "history_model.hpp"

#include <climits>
#include <iostream>
#include <random>

namespace tau::shora::test
{
namespace
{
using namespace history;

// The oracle never searches an undo chain. Give each new page a serial
// even on an identical rewrite. Copy its actual bytes into every view.
constexpr unsigned lost = zones + 1;

struct cell
{
    std::uint8_t value = 0;
    unsigned serial = 0, place = zones; // Serial zero is a sparse byte.
};

struct copy
{
    unsigned directory, name, mode, modified;
    std::vector<cell> data;
};

using snapshot = std::map<unsigned, copy>;

struct oracle
{
    unsigned transaction = 0, next = 1, serial = 0;
    snapshot head;
    std::map<unsigned, snapshot> points;
    std::map<unsigned, std::pair<unsigned, snapshot>> keeps;
    counts written{}, resets{};

    struct inventory
    {
        std::set<unsigned> owners;
        usage charged;
        counts cached{};
    };

    inventory recount() const
    {
        inventory out;
        auto visit = [](const snapshot& view, std::set<unsigned>& seen, counts& totals)
        {
            for (const auto& [ino, f] : view)
            {
                for (auto c : f.data)
                {
                    if (c.serial && c.place != lost && seen.insert(c.serial).second)
                    {
                        totals.at(c.place) += page;
                    }
                }
            }
        };
        visit(head, out.owners, out.charged.live);
        for (const auto& [id, hold] : keeps)
        {
            visit(hold.second, out.owners, out.charged.kept);
        }
        auto all = out.owners;
        for (const auto& [id, view] : points)
        {
            visit(view, all, out.cached);
        }
        return out;
    }

    void move(unsigned source, unsigned dest)
    {
        auto before = recount();
        written[dest] += before.charged.live[source] + before.charged.kept[source];
        auto relocate = [&](snapshot& view)
        {
            for (auto& [ino, f] : view)
            {
                for (auto& c : f.data)
                {
                    if (c.place == source && before.owners.contains(c.serial))
                    {
                        c.place = dest;
                    }
                }
            }
        };
        relocate(head);
        for (auto& [id, hold] : keeps)
        {
            relocate(hold.second);
        }
        for (auto& [id, view] : points)
        {
            relocate(view);
        }
    }

    void reset(unsigned source)
    {
        const auto bill = recount().charged;
        check(!bill.live[source] && !bill.kept[source], "reset destroyed live or kept bytes");
        written[source] = 0;
        ++resets[source];
        for (auto& [id, view] : points)
        {
            for (auto& [ino, f] : view)
            {
                for (auto& c : f.data)
                {
                    if (c.place == source)
                    {
                        c.place = lost;
                    }
                }
            }
        }
    }
};

void compare(const image& disk, const snapshot& expected, unsigned id, const tree& names, bool protected_view)
{
    check(names.size() == expected.size(), "wrong namespace size");
    for (const auto& [ino, f] : expected)
    {
        const auto size = static_cast<unsigned>(f.data.size());
        check(
            names.contains(ino) && names.at(ino) == file{f.directory, f.name, size, f.mode, f.modified},
            "wrong name, identity, attributes or EOF"
        );
        const auto bytes = disk.read(id, ino);
        check(bytes.size() == size, "short read");
        for (unsigned i = 0; i < size; ++i)
        {
            const auto c = f.data[i];
            if (c.place == lost)
            {
                check(!protected_view && !bytes[i], "missing range returned bytes");
            }
            else
            {
                check(bytes[i] == c.value, "wrong or missing version byte");
            }
        }
    }
}

struct statistics
{
    unsigned images = 0, prefixes = 0, restarts = 0, moves = 0, resets = 0, pins = 0, gaps = 0, refusals = 0;
};

struct trace
{
    image disk;
    oracle expected;
    unsigned cut = UINT_MAX;
    statistics stats;

    void recover(const oracle& state)
    {
        ++stats.images;
        disk.audit();
        const auto& c = disk.catalog;
        check(c.transaction == state.transaction && c.next == state.next, "wrong recovered counters");
        check(c.points.size() == state.points.size() && c.keeps.size() == state.keeps.size(), "lost point or keep");
        compare(disk, state.head, 0, c.head, true);
        for (const auto& [id, view] : state.points)
        {
            compare(disk, view, id, c.names(id), false);
        }
        for (const auto& [id, hold] : state.keeps)
        {
            check(c.keeps.contains(id) && c.keeps.at(id).point == hold.first, "wrong keep identity");
            compare(disk, hold.second, id, c.keeps.at(id).names, true);
        }
        const auto totals = state.recount();
        check(c.charged == totals.charged && disk.reclaimable_history() == totals.cached, "wrong space by class");
        for (unsigned i = 0; i < zones; ++i)
        {
            check(
                disk.bands[i].generation == 1 + state.resets[i] && disk.bands[i].bytes.size() == state.written[i],
                "wrong generation or physical write count"
            );
        }
    }

    template <class F>
    void step(F operation, unsigned dest = 0)
    {
        auto after = expected;
        ++after.transaction;
        edit tx(disk);
        recover(expected);
        operation(tx, after);
        std::optional<image> interrupted;
        unsigned site = 0;
        auto before = expected;
        auto inspect = [&]
        {
            if (site++ == cut)
            {
                interrupted = disk;
            }
        };
        inspect();
        tx.publish(
            [&]
            {
                ++stats.prefixes;
                before.written[dest] += page;
                recover(before);
                inspect();
            }
        );
        recover(after);
        if (interrupted)
        {
            ++stats.restarts;
            disk = std::move(*interrupted);
            expected.written[dest] += cut * page;
            recover(expected);
        }
        else
        {
            expected = std::move(after);
        }
    }

    void create(unsigned directory, unsigned name)
    {
        step(
            [&](edit& tx, oracle& state)
            {
                tx.create(directory, name);
                state.head.emplace(state.next++, copy{directory, name, 0600, state.transaction, {}});
            }
        );
    }

    void rename(unsigned ino, unsigned directory, unsigned name)
    {
        step(
            [&](edit& tx, oracle& state)
            {
                tx.rename(ino, directory, name, 0640);
                auto& f = state.head.at(ino);
                f.directory = directory;
                f.name = name;
                f.mode = 0640;
            }
        );
    }

    void erase(unsigned ino)
    {
        step(
            [&](edit& tx, oracle& state)
            {
                tx.erase(ino);
                state.head.erase(ino);
            }
        );
    }

    void write(unsigned ino, unsigned first, const byte_buffer& bytes, unsigned dest)
    {
        step(
            [&](edit& tx, oracle& state)
            {
                tx.write(ino, first, bytes, dest);
                auto& f = state.head.at(ino);
                f.modified = state.transaction;
                f.data.resize(std::max(f.data.size(), first + bytes.size()));
                for (unsigned i = 0; i < bytes.size(); ++i)
                {
                    if (i % page == 0)
                    {
                        ++state.serial;
                    }
                    f.data[first + i] = {bytes[i], state.serial, dest};
                }
                state.written[dest] += bytes.size();
            },
            dest
        );
    }

    void truncate(unsigned ino, unsigned size, unsigned dest)
    {
        step(
            [&](edit& tx, oracle& state)
            {
                tx.truncate(ino, size, dest);
                auto& f = state.head.at(ino);
                f.modified = state.transaction;
                if (size % page && size < f.data.size() && f.data[size].serial)
                {
                    ++state.serial;
                    state.written[dest] += page;
                    for (unsigned i = size - size % page; i < size; ++i)
                    {
                        f.data[i].serial = state.serial;
                        f.data[i].place = dest;
                    }
                }
                f.data.resize(size);
            },
            dest
        );
    }

    unsigned point()
    {
        step(
            [](edit& tx, oracle& state)
            {
                tx.point();
                state.points.emplace(state.transaction, state.head);
            }
        );
        return expected.transaction;
    }

    void evict()
    {
        step(
            [](edit& tx, oracle& state)
            {
                tx.evict();
                state.points.erase(state.points.begin());
            }
        );
    }

    unsigned pin(unsigned point = 0, scope which = {})
    {
        snapshot selected;
        std::vector<gap> missing;
        for (const auto& [ino, f] : point ? expected.points.at(point) : expected.head)
        {
            if (which.ino ? which.ino == ino : (!which.directory || f.directory == which.directory))
            {
                selected.emplace(ino, f);
                unsigned i = 0;
                while (i < f.data.size())
                {
                    const auto start = i;
                    while (i < f.data.size() && f.data[i].place == lost)
                    {
                        ++i;
                    }
                    if (start < i)
                    {
                        missing.push_back({ino, start, i});
                    }
                    ++i;
                }
            }
        }
        if (!missing.empty())
        {
            check(edit(disk).pin(point, which) == missing, "promotion omitted or invented gaps");
            ++stats.gaps;
            recover(expected);
            return 0;
        }
        step(
            [&](edit& tx, oracle& state)
            {
                check(tx.pin(point, which).empty(), "complete version rejected");
                const auto id = state.transaction;
                state.keeps.emplace(id, std::pair{point ? point : id, std::move(selected)});
            }
        );
        stats.pins += cut != 0;
        return cut ? expected.transaction : 0;
    }

    void release(unsigned id)
    {
        step(
            [&](edit& tx, oracle& state)
            {
                tx.release(id);
                state.keeps.erase(id);
            }
        );
    }

    void move(unsigned source, unsigned dest)
    {
        step(
            [&](edit& tx, oracle& state)
            {
                tx.move(source, dest);
                state.move(source, dest);
            },
            dest
        );
        ++stats.moves;
    }

    void reset(unsigned source)
    {
        recover(expected);
        const auto old = disk;
        disk.reset(source);
        auto after = expected;
        after.reset(source);
        recover(after);
        if (cut)
        {
            expected = std::move(after);
            ++stats.resets;
        }
        else
        {
            disk = old;
            recover(expected);
        }
    }
};

void displacement()
{
    trace t;
    t.create(1, 10);
    t.write(1, 0, {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}, 0);
    const auto before = t.point();
    t.write(1, page, byte_buffer(2 * page, 7), 1);
    for (unsigned i = 0; i < 8; ++i)
    {
        t.write(1, page, byte_buffer(page, i), 1);
    }
    const auto& c = t.disk.catalog;
    check(c.undo.size() == 2 && c.prior.size() == 1, "hot rewrite was not coalesced");
    const auto a = t.pin(before, {1});
    const auto b = t.pin(before, {0, 1});
    t.evict();
    rejects([&] { t.disk.read(before, 1); });
    rejects([&] { edit(t.disk).pin(before, {}); });
    t.rename(1, 2, 12);
    t.cut = 2;
    t.move(0, 2);
    check(c.charged.kept[0] == 2 * page && t.disk.bands[2].bytes.size() == 2 * page, "early GC publication");
    t.cut = UINT_MAX;
    t.move(0, 2);
    check(t.disk.bands[2].bytes.size() == 6 * page && c.charged.kept[2] == 2 * page, "copied once per keep");
    check(c.resolve(before, 1, page)->start + page == c.resolve(before, 1, 2 * page)->start, "fragment packing");
    t.reset(0);
    t.release(b);
    rejects([&] { t.disk.read(b, 1); });
    t.erase(1);
    t.create(1, 10);
    t.write(2, 0, byte_buffer(4 * page, 44), 0);
    rejects([&] { t.disk.read(a, 2); });
    check(c.keeps.at(a).names.at(1).name == 10 && c.charged.kept[2] == 4 * page, "path reuse or scope changed");
    rejects([&] { t.disk.reset(2); });
    t.cut = 0;
    t.release(a);
    rejects([&] { t.disk.reset(2); });
    t.cut = UINT_MAX;
    t.release(a);
    t.reset(2);
}

void gaps_and_holes()
{
    trace t;
    t.create(1, 1);
    t.create(2, 2);
    t.write(1, 0, byte_buffer(3 * page, 3), 0);
    t.write(2, 0, byte_buffer(page, 0), 0);
    const auto first = t.point();
    t.write(1, 0, byte_buffer(page, 5), 1);
    t.write(1, 2 * page, byte_buffer(page, 6), 1);
    t.erase(2);
    t.move(0, 2); // The middle page follows the live tree.
    t.reset(0);
    t.create(2, 2);
    t.write(3, 0, byte_buffer(4 * page, 3), 0);
    check(!t.pin(first) && !t.pin(first, {1}), "promoted a partial version");
    check(
        edit(t.disk).pin(first, {}) == std::vector<gap>{{1, 0, 4}, {1, 8, 12}, {2, 0, 4}},
        "non-contiguous loss or missing mapped zero"
    );
    t.truncate(1, 5, 1);
    t.truncate(1, 16, 1);
    const auto sparse = t.point();
    t.truncate(1, 0, 1);
    t.write(1, 0, byte_buffer(16, 88), 0);
    const auto id = t.pin(sparse, {1});
    t.evict();
    t.evict();
    t.move(1, 2);
    t.reset(1);
    t.release(id);
    t.recover(t.expected);
}

void missing_successor()
{
    trace t;
    t.create(1, 1);
    t.write(1, 0, byte_buffer(page, 5), 0);
    const auto first = t.point();
    t.write(1, 0, byte_buffer(page, 6), 1);
    const auto second = t.point();
    t.write(1, 0, byte_buffer(page, 7), 2);

    // Bad cached data is unavailable even before a reset. It cannot
    // prevent reclamation, poison an older cut or authorize a keep.
    auto damaged = t.disk;
    damaged.bands[1].bytes.back() ^= 1;
    check(edit(damaged).pin(second, {}) == std::vector<gap>{{1, 0, page}}, "unverified middle version");
    check(edit(damaged).pin(first, {}).empty(), "middle damage invalidated older cut");
    damaged.reset(1);

    t.reset(1);
    check(!t.pin(second), "promoted a reset version");
    const auto held = t.pin(first);
    t.evict();
    t.evict();
    t.move(0, 1);
    t.reset(0);
    t.release(held);
}

void full()
{
    trace t;
    t.create(1, 1);
    t.write(1, 0, byte_buffer(2 * page, 1), 0);
    const auto id = t.pin();
    t.disk.catalog.quota = page;
    rejects([&] { t.write(1, 0, byte_buffer(2 * page, 2), 1); });
    t.recover(t.expected);
    t.disk.catalog.quota.reset();
    t.write(1, 0, byte_buffer(2 * page, 2), 0);
    for (unsigned z = 0; z < zones - 1; ++z)
    {
        while (t.expected.written[z] < capacity * page)
        {
            t.write(1, 0, byte_buffer(page, z), z);
        }
    }
    rejects([&] { t.write(1, 0, byte_buffer(page, 1), zones - 1); });
    while (t.disk.catalog.slots() < limit)
    {
        t.point();
    }
    rejects([&] { t.point(); });
    t.recover(t.expected);
    t.move(0, zones - 1);
    t.release(id);
    check(!t.disk.catalog.charged.kept[0] && t.disk.catalog.slots() < limit, "release requires free space");
    rejects([&] { t.pin(); });
    t.reset(0);
    t.write(1, 0, byte_buffer(page, 8), zones - 1);
}

// Deliberate errors in otherwise legal images. Some leave valid record
// checksums and counts, so they must be detected by the byte oracle.
void mutants()
{
    trace t;
    t.create(1, 1);
    t.write(1, 0, byte_buffer(page, 3), 0);
    const auto p = t.point();
    t.write(1, 0, byte_buffer(page, 9), 1);
    auto corrupt = t.disk;
    corrupt.bands[0].bytes.front() ^= 1;
    check(edit(corrupt).pin(p, {}) == std::vector<gap>{{1, 0, page}}, "trusted generation alone");
    const auto id = t.pin(p);
    corrupt = t.disk;
    corrupt.catalog.charged.kept[0] = 0;
    rejects([&] { corrupt.reset(0); });
    corrupt = t.disk;
    ++corrupt.bands[0].generation;
    rejects([&] { corrupt.audit(); });
    corrupt = t.disk;
    corrupt.bands[0].bytes.back() ^= 1;
    rejects([&] { edit(corrupt).move(0, 2); });

    auto detected = [&](auto change)
    {
        auto bad = t;
        change(bad.disk.catalog);
        try
        {
            bad.recover(bad.expected);
        }
        catch (const std::runtime_error&)
        {
            return;
        }
        check(false, "oracle accepted mutant");
    };
    detected([&](auto& c) { c.keeps.erase(id); });
    detected(
        [](auto& c)
        {
            c.undo.clear(); // Missing undo falls through to the replacement.
            c.charged.kept.fill(0);
        }
    );
    detected(
        [](auto& c)
        {
            // Valid CRCs and zone counts but the placements are reversed.
            std::swap(c.live.front(), c.undo.begin()->second);
            std::swap(c.charged.live, c.charged.kept);
        }
    );
    t.release(id);
    t.reset(0);
    t.create(1, 2);
    t.write(2, 0, byte_buffer(page, 3), 0);
    detected([](auto& c) { c.undo.begin()->second.zone = zones; }); // Loss read as a hole.
}

template <class Map>
unsigned choose(const Map& entries, std::mt19937& rng)
{
    return std::next(entries.begin(), rng() % entries.size())->first;
}

statistics random_trace(unsigned seed)
{
    std::mt19937 rng(seed);
    trace t;
    for (unsigned i = 1; i <= 3; ++i)
    {
        t.create(i, i);
    }
    for (unsigned i = 0; i < 1000; ++i)
    {
        const auto& state = t.expected;
        const unsigned ino = choose(state.head, rng);
        const unsigned z = rng() % zones;
        const unsigned dest = (z + 1 + rng() % (zones - 1)) % zones;
        const auto op = rng() % 14;
        t.cut = rng() % 10;
        try
        {
            if (op < 4)
            {
                const unsigned n = 1 + rng() % 4;
                byte_buffer data(n * page);
                std::ranges::generate(data, [&] { return rng() % 256; });
                t.write(ino, page * (rng() % (pages + 1 - n)), data, z);
            }
            else if (op == 4)
            {
                t.truncate(ino, rng() % (pages * page + 1), z);
            }
            else if (op == 5)
            {
                if (state.head.size() < 3)
                {
                    t.create(1 + rng() % 3, state.next);
                }
                else if (rng() % 2)
                {
                    t.erase(ino);
                }
                else
                {
                    t.rename(ino, 1 + rng() % 3, 10000 + i);
                }
            }
            else if (op == 6 || (op == 7 && state.points.empty()))
            {
                t.point();
            }
            else if (op == 7)
            {
                t.evict();
            }
            else if (op == 8 && !state.keeps.empty())
            {
                t.release(choose(state.keeps, rng));
            }
            else if (op <= 9 && state.keeps.size() < 4)
            {
                const auto p = state.points.empty() || rng() % 2 ? 0 : choose(state.points, rng);
                const auto& names = p ? state.points.at(p) : state.head;
                const auto f = choose(names, rng);
                const std::array<scope, 3> scopes{{{}, {f}, {0, names.at(f).directory}}};
                t.pin(p, scopes[rng() % scopes.size()]);
            }
            else
            {
                const auto bill = state.recount().charged;
                if (bill.live[z] || bill.kept[z])
                {
                    rejects([&] { t.disk.reset(z); });
                    t.move(z, dest);
                }
                if (!t.disk.catalog.charged.live[z] && !t.disk.catalog.charged.kept[z])
                {
                    t.reset(z);
                }
            }
        }
        catch (const error& e)
        {
            check(e.code == errc::no_space, "unexpected model error");
            ++t.stats.refusals;
            t.recover(state);
            if (!state.points.empty())
            {
                t.cut = UINT_MAX;
                t.evict();
            }
        }
    }
    return t.stats;
}

struct traffic
{
    unsigned copied = 0, discarded = 0, resets = 0;
};

// Both policies get the same writes, markers, trigger and tie breaker.
// Charge only payload pages, including every copy made during cleaning.
traffic simulate(bool prefer_old, int spare, unsigned seed)
{
    image disk;
    traffic result;
    auto publish = [](edit& tx) { tx.publish([] {}); };
    auto write = [&](unsigned ino, unsigned pos, unsigned size, unsigned dest)
    {
        edit tx(disk);
        tx.write(ino, pos, byte_buffer(size, disk.catalog.transaction), dest);
        publish(tx);
    };
    for (unsigned ino = 1; ino <= 2; ++ino)
    {
        edit tx(disk);
        tx.create(1, ino);
        publish(tx);
        write(ino, 0, page * pages, 0);
    }
    std::mt19937 rng(seed);
    unsigned dest = 1;
    for (unsigned i = 0; i < 1024; ++i)
    {
        if (i % 4 == 0)
        {
            if (disk.catalog.points.size() == 3)
            {
                edit tx(disk);
                tx.evict();
                publish(tx);
            }
            edit tx(disk);
            tx.point();
            publish(tx);
        }
        if (disk.bands[dest].bytes.size() == capacity * page)
        {
            const auto empty = std::ranges::count_if(disk.bands, [](const zone& z) { return z.bytes.empty(); });
            dest = 0;
            while (!disk.bands.at(dest).bytes.empty())
            {
                ++dest;
            }
            if (empty <= spare)
            {
                const auto recent = disk.reclaimable_history();
                const auto& live = disk.catalog.charged.live;
                auto cost = [&](unsigned z) { return std::pair{prefer_old && empty > 1 && recent[z], live[z]}; };
                unsigned source = zones;
                for (unsigned z = 0; z < zones; ++z)
                {
                    if (disk.bands[z].bytes.size() == capacity * page && live[z] < capacity * page
                        && (source == zones || cost(z) < cost(source)))
                    {
                        source = z;
                    }
                }
                result.copied += live.at(source) / page;
                result.discarded += recent[source] / page;
                ++result.resets;
                edit tx(disk);
                tx.move(source, dest);
                publish(tx);
                disk.reset(source);
            }
        }
        const unsigned pick = rng() % (2UL * pages);
        write(1 + pick / pages, pick % pages * page, page, dest);
        disk.audit();
    }
    return result;
}
} // namespace

void shorafs_history_model_tests()
{
    displacement();
    gaps_and_holes();
    missing_successor();
    full();
    mutants();
    for (unsigned seed : {49, 1027, 4119, 65537})
    {
        const auto s = random_trace(seed);
        std::cout << "  seed=" << seed << " images=" << s.images << " prefixes=" << s.prefixes
                  << " restarts=" << s.restarts << " moves=" << s.moves << " resets=" << s.resets << " keeps=" << s.pins
                  << " missing=" << s.gaps << " full=" << s.refusals << '\n';
    }
    for (int spare : {2, 1})
    {
        for (bool prefer : {false, true})
        {
            const auto r = simulate(prefer, spare, 49);
            const auto expected = spare == 1 ? 17U : (prefer ? 132U : 111U);
            check(
                r.copied == expected && r.discarded == (spare == 1 ? 57U : (prefer ? 112U : 118U)),
                "changed GC cost"
            );
            std::cout << "  spare=" << spare << " prefer=" << prefer << " copied=" << r.copied
                      << " discarded=" << r.discarded << " resets=" << r.resets << '\n';
        }
    }
}
} // namespace tau::shora::test
