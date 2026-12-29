#include "../support/cases.hpp"
#include "../support/harness.hpp"
#include "snapshot_model.hpp"

#include <climits>
#include <random>

namespace tau::shora::test
{
namespace
{
using namespace snapshots;

// The oracle copies bytes eagerly. It knows nothing about slots, locations,
// sharing or how long a deleted view may keep its physical pages.
using views = std::map<unsigned, std::array<byte_buffer, files>>;

void recover(const image& disk, const views& expected)
{
    disk.audit();
    check(disk.index.roots.size() == expected.size(), "wrong recovered view count");
    for (const auto& [view, contents] : expected)
    {
        for (unsigned ino = 0; ino < files; ++ino)
        {
            check(disk.contents(view, ino) == contents[ino], "wrong file after recovery");
        }
    }
}

struct trace
{
    image disk;
    views expected{{0, {}}};
    unsigned cut = UINT_MAX;

    template <class F>
    void step(F operation)
    {
        auto after = expected;
        edit tx(disk);
        operation(tx, after);

        // Recover from media alone at every boundary. Also continue some
        // traces from a cut, including a partially appended garbage run.
        std::optional<image> interrupted;
        unsigned site = 0;
        auto before_commit = [&]
        {
            recover(disk, expected);
            if (site++ == cut)
            {
                interrupted = disk;
            }
        };
        before_commit();
        tx.publish(before_commit);
        recover(disk, after);
        if (interrupted)
        {
            disk = std::move(*interrupted);
        }
        else
        {
            expected = std::move(after);
        }
    }

    void write(unsigned ino, unsigned offset, const byte_buffer& bytes, unsigned dest)
    {
        step(
            [&](edit& tx, views& v)
            {
                tx.write(ino, offset, bytes, dest);
                auto& out = v.at(0)[ino];
                out.resize(std::max(out.size(), offset + bytes.size()));
                std::ranges::copy(bytes, out.begin() + offset);
            }
        );
    }

    void clone(unsigned view, unsigned src, unsigned dst)
    {
        step(
            [&](edit& tx, views& v)
            {
                tx.clone(view, src, dst);
                v.at(0)[dst] = v.at(view)[src];
            }
        );
    }

    void range(unsigned view, unsigned src, unsigned first, unsigned dst, unsigned offset, unsigned count)
    {
        step(
            [&](edit& tx, views& v)
            {
                tx.clone_range(view, src, first, dst, offset, count);
                const auto input = v.at(view)[src];
                const auto end = count ? first + count : input.size();
                if (first == end)
                {
                    return;
                }
                auto& out = v.at(0)[dst];
                out.resize(std::max(out.size(), offset + end - first));
                std::copy(input.begin() + first, input.begin() + end, out.begin() + offset);
            }
        );
    }

    void snapshot(unsigned id)
    {
        step(
            [&](edit& tx, views& v)
            {
                tx.snapshot(id);
                v.emplace(id, v.at(0));
            }
        );
    }

    void erase(unsigned id)
    {
        step(
            [&](edit& tx, views& v)
            {
                tx.erase(id);
                v.erase(id);
            }
        );
    }

    void reap()
    {
        const auto before = disk.index.nodes.size();
        step([](edit& tx, views&) { tx.reap(); });
        check(disk.index.nodes.size() == before - (cut != 0), "retirement must consume one node or none");
    }

    void drain()
    {
        cut = UINT_MAX;
        while (!disk.index.pending.empty())
        {
            reap();
        }
    }

    void move(unsigned source, unsigned dest)
    {
        step([&](edit& tx, views&) { tx.move(source, dest); });
    }

    void reset(unsigned source)
    {
        recover(disk, expected);
        auto released = disk;
        released.reset(source);
        recover(released, expected);
        if (cut)
        {
            disk = std::move(released);
        }
    }
};

void sharing()
{
    trace t;
    t.write(0, 1, {11, 12, 13, 14}, 0);
    t.write(2, 0, {21, 22, 23, 24, 25}, 1);
    t.drain();
    const auto& index = t.disk.index;
    const auto count = index.nodes.size();
    t.snapshot(1);
    check(index.nodes.size() == count && index.roots.at(0) == index.roots.at(1), "snapshot walked the files");
    t.clone(0, 0, 1);
    check(index.nodes.size() == count + 1, "whole clone copied the mapping tree");
    t.range(1, 0, 0, 2, 1, 3); // Replace a nonzero byte with a hole.
    t.write(0, 2, {31}, 1);
    t.write(1, 3, {41}, 1);
    t.drain();
    rejects([&] { t.range(0, 0, 1, 0, 2, 2); });
    rejects([&] { t.range(1, 0, 4, 1, 1, 2); });
    rejects([&] { t.disk.reset(0); });
    check(index.live[0] == 4, "shared slices charged more than once");
    t.cut = 2;
    t.move(0, 2);
    check(index.live[0] == 4 && !index.live[2] && t.disk.bands[2].bytes.size() == 2, "torn move became live");
    t.cut = UINT_MAX;
    t.move(0, 2);
    check(!index.live[0] && index.live[2] == 4 && t.disk.bands[2].bytes.size() == 6, "GC copied per owner");
    t.reset(0);
    t.write(1, 0, {51, 52}, 0);
    t.range(0, 1, 0, 1, 3, 2);
    t.range(1, 0, 3, 2, 4, 0);
    t.range(1, 0, 5, 2, 7, 0);
    t.erase(1);
    t.drain();
    auto damaged = t.disk;
    ++damaged.bands[2].generation;
    rejects([&] { damaged.audit(); });
    damaged = t.disk;
    ++damaged.index.nodes.at(index.file(0, 0).at(1).slot).object;
    rejects([&] { damaged.audit(); });
    damaged = t.disk;
    damaged.bands[2].bytes.back() ^= 1;
    rejects([&] { edit(damaged).move(2, 3); });
}

void retirement()
{
    trace t;
    t.write(0, 0, {7}, 0);
    t.snapshot(1);
    t.write(0, 0, {8}, 1);
    t.drain();
    t.erase(1);
    rejects([&] { t.snapshot(1); });
    auto lost = t.disk;
    lost.index.pending.clear();
    rejects([&] { lost.audit(); });
    auto overcount = t.disk;
    ++overcount.index.nodes.at(overcount.index.roots.at(0)).refs;
    rejects([&] { overcount.audit(); });
    // Only the queue reaches the old namespace, then its file, then
    // the object itself. None of those three cuts permits a reset.
    for (unsigned i = 0; i < 3; ++i)
    {
        rejects([&] { t.disk.reset(0); });
        auto damaged = t.disk;
        damaged.index.live[0] = 0;
        rejects([&] { damaged.reset(0); });
        t.cut = 0;
        t.reap();
        t.cut = UINT_MAX;
        t.reap();
    }
    t.reset(0);
    check(t.disk.index.pending.empty() && t.disk.bands[0].generation == 2, "reclamation did not finish");

    // Refuse a new path without relying on slots freed by its own publication.
    for (unsigned id = 2; t.disk.index.nodes.size() + t.disk.index.roots.size() < slots; ++id)
    {
        t.snapshot(id);
    }
    rejects([&] { t.write(0, 0, {9}, 0); });
    check(t.disk.bands[0].bytes.empty(), "failed admission appended data");
    recover(t.disk, t.expected);
    t.erase(2);
    t.erase(3);
    t.write(0, 0, {9}, 0);
    t.drain();
}

void retained_slice()
{
    trace t;
    t.write(0, 0, byte_buffer(pages, 7), 0);
    t.range(0, 0, 3, 1, 0, 1);
    t.clone(0, 2, 0); // Empty the original. One page still pins the entire object.
    for (unsigned used = 0; used < capacity; used += pages)
    {
        t.write(2, 0, byte_buffer(pages, 8), 1);
    }
    t.drain();
    check(t.disk.index.live[0] == pages, "slice lost its physical charge");
    rejects([&] { t.move(0, 1); });
    recover(t.disk, t.expected);
    t.move(0, 2);
    t.reset(0);
}

void random_trace(unsigned seed)
{
    std::mt19937 rng(seed);
    trace t;
    unsigned next = 1;
    for (unsigned i = 0; i < 1000; ++i)
    {
        t.cut = rng() % 12;
        const auto view = std::next(t.expected.begin(), rng() % t.expected.size())->first;
        const unsigned src = rng() % files;
        const unsigned dst = (src + 1 + rng() % (files - 1)) % files;
        const unsigned z = rng() % zones;
        const auto& index = t.disk.index;
        try
        {
            switch (rng() % 8)
            {
                case 0:
                case 1:
                {
                    byte_buffer data(1 + rng() % 4);
                    std::ranges::generate(data, [&] { return 1 + rng() % 255; });
                    t.write(src, rng() % (pages + 1 - data.size()), data, z);
                    break;
                }
                case 2:
                    t.clone(view, src, dst);
                    break;
                case 3:
                    if (const auto size = t.expected.at(view)[src].size())
                    {
                        const unsigned count = 1 + rng() % size;
                        const unsigned first = rng() % (size + 1 - count);
                        t.range(view, src, first, dst, rng() % (pages + 1 - count), count);
                    }
                    break;
                case 4:
                    if (t.expected.size() < 6)
                    {
                        t.snapshot(next++);
                    }
                    break;
                case 5:
                    if (view)
                    {
                        t.erase(view);
                    }
                    break;
                default:
                    if (index.live[z])
                    {
                        t.move(z, (z + 1 + rng() % (zones - 1)) % zones);
                    }
                    else
                    {
                        t.reset(z);
                    }
            }
        }
        catch (const error& e)
        {
            check(e.code == errc::no_space, "unexpected model error");
            recover(t.disk, t.expected);
        }
        for (unsigned n = rng() % 5; n && !index.pending.empty(); --n)
        {
            t.cut = rng() % 8;
            t.reap();
        }
    }
    while (t.expected.size() > 1)
    {
        t.cut = UINT_MAX;
        t.erase(t.expected.rbegin()->first);
    }
    t.drain();
}
} // namespace

void shorafs_snapshot_model_tests()
{
    sharing();
    retirement();
    retained_slice();
    for (unsigned seed : {48, 1027, 4119, 65537})
    {
        random_trace(seed);
    }
}
} // namespace tau::shora::test
