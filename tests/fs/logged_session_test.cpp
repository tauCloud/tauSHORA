#include <tau/shora/fs/logged_session.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <bit>
#include <iostream>
#include <set>

namespace tau::shora::test
{
namespace
{
namespace wl = write_log;
using session = logged_session;
using mode = session::mode;
using file = session::file;
using fence = write_log_fence;
using policy = power_cut_policy;

struct images
{
    v9_rig rig;
    std::array<std::shared_ptr<memory_device>, 2> logs{};
    wl::binding binding;
    std::vector<file> initial;

    explicit images(
        bool mirror,
        std::size_t bytes = 192_KiB,
        std::uint64_t capacity = 60,
        raid_config config = {raid_layout::mirror, 2}
    )
        : rig(config, 7, 16_MiB, {4096, 64, capacity, 2, 4})
    {
        {
            auto array = rig.create(5, 4096);
            array->create_volume("vol", 5);
            shora_fs fs(*array, "vol", shora_fs::mode::format, 32, 3);
            fs.write(fs.create("base").ino, 4096, byte_buffer(5_KiB, 77));
            fs.sync();
            initial = {fs.stat(1).value(), fs.stat(2).value()};
        }
        rig.restart();
        for (unsigned i = 0; i < (mirror ? 2U : 1U); ++i)
        {
            auto image = std::make_shared<media_image>("log-" + std::to_string(i), bytes + i * 4_KiB);
            logs[i] = std::make_shared<memory_device>(image, rig.metadata.scheduler);
        }
        binding = fence::bind(members(), "vol", devices(), mirror ? fence::mode::mirror : fence::mode::single);
    }

    images(const images& live, policy how, std::uint64_t seed = 0)
        : rig(live.rig.fork(how, seed))
        , binding(live.binding)
        , initial(live.initial)
    {
        for (unsigned i = 0; i < binding.legs; ++i)
        {
            auto image = live.logs[i]->crash_image(how, device_seed(seed, 2, i));
            logs[i] = std::make_shared<memory_device>(image, rig.metadata.scheduler);
        }
    }

    zoned_file_set members() const
    {
        return {rig.metadata.devices, rig.devices};
    }

    wl::devices devices() const
    {
        return {logs[0], logs[1]};
    }
};

// Independent interpreter: a flat table of names, a byte vector per
// file and a set of occupied page numbers. No tree, overlay or log codec.
struct model
{
    std::map<std::uint64_t, file> files;
    std::map<std::uint64_t, byte_buffer> data;
    std::map<std::uint64_t, std::set<std::size_t>> pages;
    std::uint64_t next = 3, lsn = 0;

    explicit model(const images& start)
    {
        for (const auto& f : start.initial)
        {
            files.emplace(f.ino, f);
        }
        data[2].resize(4096);
        data[2].resize(9_KiB, 77);
        pages[2] = {1, 2};
    }

    std::int64_t tick()
    {
        return 100 + static_cast<std::int64_t>(++lsn);
    }

    void stamp(std::uint64_t ino, std::int64_t time)
    {
        auto& f = files.at(ino);
        f.attrs.mtime_ns = f.attrs.ctime_ns = time;
        if (!f.directory)
        {
            f.attrs.mode &= ~06000U;
        }
    }

    void add(const std::string& name, std::uint64_t parent, bool directory, session::attributes attrs)
    {
        const auto time = tick();
        attrs.atime_ns = attrs.mtime_ns = attrs.ctime_ns = time;
        files.emplace(next, file{next, 0, name, parent, directory, 0, attrs});
        if (!directory)
        {
            data[next] = {};
        }
        ++next;
        stamp(parent, time);
    }

    void write(std::uint64_t ino, std::size_t offset, const byte_buffer& bytes)
    {
        auto& contents = data.at(ino);
        contents.resize(std::max(contents.size(), offset + bytes.size()));
        std::ranges::copy(bytes, std::span(contents).subspan(offset).begin());
        for (auto i = offset; i < offset + bytes.size(); ++i)
        {
            pages[ino].insert(i / 4096);
        }
        files.at(ino).size = contents.size();
        files.at(ino).allocated = pages.at(ino).size() * 4096;
        stamp(ino, tick());
    }

    void resize(std::uint64_t ino, std::size_t length)
    {
        auto& f = files.at(ino);
        data.at(ino).resize(length);
        std::erase_if(pages[ino], [&](auto page) { return page * 4096 >= length; });
        f.allocated = pages[ino].size() * 4096;
        f.size = length;
        stamp(ino, tick());
    }

    void drop(std::uint64_t ino)
    {
        files.erase(ino);
        data.erase(ino);
        pages.erase(ino);
    }

    void remove(std::uint64_t ino)
    {
        stamp(files.at(ino).parent, tick());
        drop(ino);
    }

    void move(std::uint64_t ino, std::uint64_t parent, const std::string& name)
    {
        const auto time = tick();
        auto& f = files.at(ino);
        stamp(f.parent, time);
        stamp(parent, time);
        const auto victim = std::ranges::find_if(
            files,
            [&](const auto& pair) { return pair.second.parent == parent && pair.second.name == name; }
        );
        if (victim != files.end())
        {
            drop(victim->first);
        }
        f.name = name;
        f.parent = parent;
        f.attrs.ctime_ns = time;
    }

    static void same(const file& a, const file& b)
    {
        check(
            a.ino == b.ino && a.name == b.name && a.parent == b.parent && a.directory == b.directory && a.size == b.size
                && a.allocated == b.allocated && a.attrs == b.attrs,
            "incorrect replayed inode"
        );
    }

    void verify(const session& fs) const
    {
        check(fs.stats().visible == lsn && fs.stats().next_inode == next, "incorrect replay counters");
        std::size_t count = 1;
        for (std::uint64_t ino = 1; ino <= next; ++ino)
        {
            const auto found = fs.stat(ino);
            check(found.has_value() == files.contains(ino), "wrong live inode set");
            if (!found)
            {
                continue;
            }
            const auto& expected = files.at(ino);
            same(*found, expected);
            if (!expected.directory)
            {
                check(fs.read(ino, 0, expected.size + 1) == data.at(ino), "partial, missing or resurrected data");
                continue;
            }
            std::string previous;
            for (const auto& child : fs.list(ino))
            {
                check(child.name > previous && child.parent == ino, "incorrect directory order");
                previous = child.name;
                same(child, files.at(child.ino));
                same(fs.lookup(child.name, ino).value(), child);
                ++count;
            }
        }
        check(count == files.size(), "missing directory entry");
    }
};

struct history
{
    std::vector<model> cuts;
    std::uint64_t ack = 0;

    explicit history(const images& start)
    {
        cuts.emplace_back(start);
    }

    void verify(const session& fs) const
    {
        const auto lsn = fs.stats().committed;
        check(lsn >= ack, "acknowledged sync lost");
        const auto it = std::ranges::find(cuts, lsn, &model::lsn);
        check(it != cuts.end(), "partial group committed");
        it->verify(fs);
    }
};

void exercise(images& disk, history& expected)
{
    auto m = expected.cuts.front();
    std::int64_t clock = 100;
    session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return ++clock; });
    auto& scheduler = *disk.rig.metadata.scheduler;
    const auto opened = scheduler.events;
    auto sync = [&]
    {
        m.verify(fs);
        expected.cuts.push_back(m);
        fs.sync();
        expected.ack = m.lsn;
        const auto covered = scheduler.events;
        fs.sync();
        check(scheduler.events == covered, "covered sync issued I/O");
    };
    const std::string name(255, 'x');
    const session::attributes attrs{12, 13, 06754};
    fs.mkdir("a");
    m.add("a", 1, true, {0, 0, 0700});
    fs.mkdir("b");
    m.add("b", 1, true, {0, 0, 0700});
    fs.create(name, 3, attrs);
    m.add(name, 3, false, attrs);
    auto write = [&](std::uint64_t ino, std::size_t offset, const byte_buffer& bytes)
    {
        fs.write(ino, offset, bytes);
        m.write(ino, offset, bytes);
    };
    write(5, 4093, byte_buffer(13, 88));
    write(2, 4100, {81, 82});
    sync();

    write(5, 4095, {17, 18, 19});
    session::attribute_change change{};
    change.uid = 21;
    change.gid = 22;
    change.mode = 06701;
    change.atime_ns = -55;
    change.mtime_ns = 47;
    change.size = 4101;
    fs.set_attributes(2, change);
    m.resize(2, 4101);
    m.files.at(2).attrs = {21, 22, 0701, -55, 47, m.files.at(2).attrs.ctime_ns};
    fs.truncate(2, 10_KiB);
    m.resize(2, 10_KiB);
    write(2, 4105, {33});
    fs.create("old", 4);
    m.add("old", 4, false, {0, 0, 0600});
    write(6, 0, {44});
    sync();

    fs.rename(name, "old", 3, 4);
    m.move(5, 4, "old");
    check(fs.append(5, byte_buffer(5, 41)) == m.data.at(5).size(), "unresolved append");
    m.write(5, m.data.at(5).size(), byte_buffer(5, 41));
    fs.rmdir("a");
    m.remove(3);
    fs.unlink("base");
    m.remove(2);
    fs.create("base");
    m.add("base", 1, false, {0, 0, 0600});
    write(7, 9, {65});
    sync();
    for (auto i = opened; i < scheduler.events; ++i)
    {
        check(scheduler.trace.at(i).starts_with("log-"), "inline request issued HDD I/O");
    }
}

void recover(images& cold, const history& expected)
{
    // All present, then each legal HDD loss crossed with both known
    // survivors. No read-only open may change the next one's evidence.
    const auto events = cold.rig.metadata.scheduler->events;
    std::array<std::optional<std::uint64_t>, 3> seen{};
    for (unsigned hdd = 0; hdd <= 2; ++hdd)
    {
        auto group = cold.members();
        if (hdd)
        {
            group.metadata.erase(group.metadata.begin() + hdd - 1);
            group.data.erase(group.data.begin() + hdd - 1);
        }
        const auto count = cold.binding.legs == 2 ? 3U : 1U;
        for (unsigned lost = 0; lost < count; ++lost)
        {
            auto logs = cold.devices();
            std::optional<std::uint64_t> bytes;
            if (lost)
            {
                bytes = logs[lost - 1]->size();
                logs[lost - 1].reset();
            }
            for (unsigned attempt = 0; attempt < 2; ++attempt)
            {
                const session fs(group, "vol", logs, mode::read_only, bytes);
                expected.verify(fs);
                check(!seen[lost] || *seen[lost] == fs.stats().committed, "unstable replay");
                seen[lost] = fs.stats().committed;
            }
        }
    }
    check(events == cold.rig.metadata.scheduler->events, "read-only replay mutated media");
    for (unsigned attempt = 0; attempt < 2; ++attempt)
    {
        const session fs(cold.members(), "vol", cold.devices(), mode::writable);
        expected.verify(fs);
        check(seen[0] == fs.stats().committed, "repair changed the selected group");
    }
}

template <class Run>
void enumerate(const images& base, const history& start, std::size_t events, Run run)
{
    for (std::size_t site = 0; site < events; ++site)
    {
        for (const auto fault :
             {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
        {
            images live(base, policy::drop_all);
            auto expected = start;
            auto& scheduler = *live.rig.metadata.scheduler;
            constexpr std::array<std::size_t, 6> tears{7, 128, 511, 1024, 4095, 8180};
            scheduler.plan = fault_plan{site, fault, tears[site % tears.size()]};
            try
            {
                run(live, expected);
                check(false, "missed logged cut");
            }
            catch (const power_cut_event&)
            {
                check(scheduler.events == site + 1, "wrong logged cut");
            }
            for (auto how : {policy::drop_all, policy::persist_all, policy::prefix, policy::random_subset})
            {
                images cold(live, how, site * 59 + 13);
                recover(cold, expected);
            }
        }
    }
}

template <class F>
void fails(errc expected, F call)
{
    try
    {
        call();
        check(false, "expected logged refusal");
    }
    catch (const error& e)
    {
        check(e.code == expected, "wrong logged error");
    }
}

void refusals()
{
    const images base(true);
    images disk(base, policy::drop_all);
    const auto group = disk.members();
    const auto logs = disk.devices();
    auto swapped = logs;
    std::swap(swapped[0], swapped[1]);
    rejects([&] { session(group, "vol", swapped, mode::writable); });
    rejects([&] { session(group, "vol", {}, mode::read_only); });
    rejects([&] { session(group, "vol", {logs[0], nullptr}, mode::read_only); });
    rejects([&] { session(group, "vol", {logs[0], nullptr}, mode::read_only, logs[0]->size()); });
    rejects([&] { session(group, "vol", {nullptr, logs[1]}, mode::writable, logs[0]->size()); });
    rejects([&] { session(group, "other", logs, mode::writable); });
    auto degraded = group;
    degraded.data.pop_back();
    degraded.metadata.pop_back();
    rejects([&] { session(degraded, "vol", logs, mode::writable); });
    {
        session fs(group, "vol", logs, mode::read_only);
        fails(errc::read_only, [&] { fs.create("new"); });
    }
    {
        session fs(group, "vol", logs, mode::writable);
        rejects([&] { session(group, "vol", logs, mode::writable); });
        rejects([&] { fence::detach(group, "vol", logs); });
        rejects([&] { fs.create(".."); });
        fs.mkdir("p");
        fs.mkdir("q", 3);
        rejects([&] { fs.rename("p", "cycle", 1, 4); });
        rejects([&] { fs.rmdir("p"); });
        rejects([&] { fs.rename("base", "p"); });
        fails(errc::unsupported, [&] { fs.write(2, 0, byte_buffer(64_KiB + 1)); });
        check(fs.stats().visible == 2, "refusal changed V");
        fs.truncate(2, 4098);
        fs.truncate(2, 10_KiB);
        fs.sync();
        fs.unlink("base");
    }
    rejects([&] { fence::detach(group, "vol", logs); });
    for (bool writable : {false, true})
    {
        fails(errc::unsupported, [&] { checkpoint_store::assemble(group.metadata, writable); });
    }
    {
        session fs(group, "vol", logs, mode::writable);
        byte_buffer bytes(10_KiB);
        bytes[4096] = bytes[4097] = 77;
        check(fs.read(2, 0, 12_KiB) == bytes && fs.stats().committed == 4, "clean boundary resurrected");
        fs.write(2, 4101, byte_buffer(1, 80));
        auto& scheduler = *disk.rig.metadata.scheduler;
        scheduler.plan = fault_plan{scheduler.events + 1, fault_kind::io_error};
        fails(errc::io, [&] { fs.sync(); });
        fails(errc::io, [&] { fs.sync(); });
        fails(errc::io, [&] { fs.read(2, 4101, 1); });
        fails(errc::io, [&] { fs.lookup("p"); });
        fails(errc::io, [&] { fs.create("blocked"); });
    }
    {
        const session fs(group, "vol", logs, mode::read_only);
        check(fs.stats().committed == 4 && fs.read(2, 4101, 1) == byte_buffer(1), "failed commit became visible");
    }
    // Valid media checksums cannot legitimize a duplicate CREATE. Reject
    // the logical history before repairing even one bad head.
    {
        byte_buffer duplicate;
        wl::inspect(
            disk.binding,
            logs,
            {},
            [&](const auto& point, auto, auto frame)
            {
                if (point.lsn == 1)
                {
                    duplicate.assign(frame.front().bytes.begin(), frame.front().bytes.end());
                }
            }
        );
        wl::writer writer(disk.binding, logs);
        const wl::item item{wl::item_type::metadata, duplicate};
        writer.append(wl::operation::mkdir, {&item, 1});
        writer.commit();
    }
    logs[0]->write_fua(0, byte_buffer(4096));
    rejects([&] { session(group, "vol", logs, mode::writable); });
    check(logs[0]->read(0, 4096) == byte_buffer(4096), "repaired invalid logical history");
    rejects([&] { session(group, "vol", logs, mode::read_only); });
    images empty(base, policy::drop_all);
    fence::detach(empty.members(), "vol", empty.devices());
    rejects([&] { session(empty.members(), "vol", empty.devices(), mode::writable); });
}

void degraded_copy()
{
    for (auto layout : {raid_layout::raid5, raid_layout::raid6, raid_layout::raid10})
    {
        const images base(true, 128_KiB, 60, {layout, 4});
        images disk(base, policy::drop_all);
        model expected(base);
        {
            session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [] { return 101; });
            const byte_buffer bytes(5, 66);
            fs.write(2, 4094, bytes);
            expected.write(2, 4094, bytes);
            fs.sync();
        }
        const images cold(disk, policy::drop_all);
        for (unsigned mask = 1; mask < 16; ++mask)
        {
            // RAID10 stores the two copies two positions apart.
            const bool allowed = layout == raid_layout::raid10
                                     ? !(mask & (mask >> 2))
                                     : std::popcount(mask) <= (layout == raid_layout::raid6 ? 2 : 1);
            if (!allowed)
            {
                continue;
            }
            zoned_file_set group;
            for (unsigned i = 0; i < 4; ++i)
            {
                if (!(mask & (1U << i)))
                {
                    group.data.push_back(cold.rig.devices[i]);
                    group.metadata.push_back(cold.rig.metadata.devices[i]);
                }
            }
            const session copy(group, "vol", {nullptr, cold.logs[1]}, mode::read_only, cold.logs[0]->size());
            expected.verify(copy);
        }
    }
}

void data_credits()
{
    const images base(false, 256_KiB, 8);
    images disk(base, policy::drop_all);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        fs.create("full");
        check(fs.stats().free_pages == 24, "evacuation zone lent");
        fs.write(3, 0, byte_buffer(64_KiB, 16));
        fs.append(3, byte_buffer(32_KiB, 8));
        check(!fs.stats().free_pages && fs.stats().free_slots >= 25, "wrong exhausted resource");
        fails(errc::no_space, [&] { fs.append(3, byte_buffer(1)); });
        fs.write(3, 0, byte_buffer(1, 19));
        fs.sync();
    }
    const images cold(disk, policy::drop_all);
    const session fs(cold.members(), "vol", cold.devices(), mode::read_only);
    byte_buffer expected(64_KiB, 16);
    expected.resize(96_KiB, 8);
    expected[0] = 19;
    check(!fs.stats().free_pages && fs.read(3, 0, 100_KiB) == expected, "full data budget lost accepted writes");
}

// Logged pages past a shorter EOF must not return when the file grows
// again, neither in the live view nor after replay.
void dirty_shrink()
{
    const images base(false, 256_KiB);
    images disk(base, policy::drop_all);
    model expected(base);
    {
        std::int64_t clock = 100;
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return ++clock; });
        const byte_buffer bytes(16_KiB, 90);
        fs.write(2, 0, bytes);
        expected.write(2, 0, bytes);
        for (const std::uint64_t size : {5000U, 16384U, 4096U, 12288U})
        {
            fs.truncate(2, size);
            expected.resize(2, size);
            expected.verify(fs);
        }
        fs.sync();
    }
    const images cold(disk, policy::drop_all);
    expected.verify(session(cold.members(), "vol", cold.devices(), mode::read_only));
}

void group_limit()
{
    const images disk(false, 25_MiB);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        fs.create("hot");
        for (unsigned i = 0; i < 250; ++i)
        {
            fs.write(3, 1, byte_buffer(64_KiB, static_cast<std::uint8_t>(i)));
        }
        const auto stats = fs.stats();
        check(stats.committed && stats.committed < stats.visible, "pending group never closed");
        fs.sync();
    }
    const session fs(disk.members(), "vol", disk.devices(), mode::read_only);
    check(fs.stats().committed == 251 && fs.read(3, 1, 64_KiB) == byte_buffer(64_KiB, 249), "wrong final group");
}

void damaged_body()
{
    const images disk(true);
    const auto logs = disk.devices();
    {
        session fs(disk.members(), "vol", logs, mode::writable);
        fs.write(2, 0, byte_buffer(4096, 4));
        fs.sync();
    }
    const auto head = wl::inspect(disk.binding, logs).selected;
    const auto end = 2 * wl::block_bytes + head.committed.end;
    logs[1]->write_fua(end - 4096, byte_buffer(4096));
    for (auto access : {mode::writable, mode::read_only})
    {
        fails(errc::corrupt, [&] { session(disk.members(), "vol", logs, access); });
    }
    const session copy(disk.members(), "vol", {logs[0], nullptr}, mode::read_only, logs[1]->size());
    check(copy.read(2, 0, 4096) == byte_buffer(4096, 4), "survivor exposed old base");
}

void exhaustion(bool slots)
{
    const images base(false, slots ? 1_MiB : 32_KiB);
    images disk(base, policy::drop_all);
    session::statistics full{};
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        fs.create("ok");
        if (slots)
        {
            fs.write(3, 0, byte_buffer(64_KiB, 13));
            fails(errc::no_space, [&] { fs.append(3, byte_buffer(64_KiB, 14)); });
            check(fs.read(3, 0, 128_KiB) == byte_buffer(64_KiB, 13), "short append after slot refusal");
        }
        else
        {
            fs.write(3, 0, byte_buffer(4096, 13));
            fails(errc::no_space, [&] { fs.create("lost"); });
            check(!fs.lookup("lost"), "namespace changed on ring refusal");
        }
        full = fs.stats();
        check(full.visible == 2 && !full.committed && full.next_inode == 4, "ENOSPC changed prefix");
        fs.sync();
    }
    const images cold(disk, policy::drop_all);
    session fs(cold.members(), "vol", cold.devices(), mode::writable);
    const auto opened = fs.stats();
    check(
        opened.committed == full.visible && opened.next_inode == full.next_inode && opened.free_slots == full.free_slots
            && opened.free_pages == full.free_pages && opened.free_frames == full.free_frames,
        "lost admission credits"
    );
    check(fs.read(3, 0, 128_KiB) == byte_buffer(slots ? 64_KiB : 4096, 13), "accepted prefix not syncable");
    if (!slots)
    {
        fails(errc::no_space, [&] { fs.unlink("ok"); });
        fs.sync();
    }
}
} // namespace

void logged_session_cuts(bool mirror)
{
    if (per_request_durability)
    {
        return;
    }
    const images base(mirror);
    images control(base, policy::drop_all);
    history complete(base);
    exercise(control, complete);
    const auto& trace = control.rig.metadata.scheduler->trace;
    const auto first = std::ranges::find(trace, "log-0:fua:0");
    check(first != trace.end(), "missing log commit");
    const auto head = std::find(first + 1, trace.end(), "log-0:fua:0");
    check(head != trace.end(), "missing second commit");
    const auto events = trace.size();
    history start(base);
    images split(base, policy::drop_all);
    const auto site = static_cast<std::size_t>(head - trace.begin());
    recover(control, complete);
    split.rig.metadata.scheduler->plan = fault_plan{site, fault_kind::crash_after};
    try
    {
        exercise(split, start);
        check(false, "missed partial publication");
    }
    catch (const power_cut_event&)
    {
    }
    check(start.ack && start.cuts.back().lsn > start.ack, "missing earlier acknowledgement");
    const auto reopen = [](images& disk, history& expected)
    {
        const session fs(disk.members(), "vol", disk.devices(), mode::writable);
        expected.verify(fs);
        check(fs.stats().committed == expected.cuts.back().lsn, "repair discarded highest valid head");
    };
    images repaired(split, policy::drop_all);
    reopen(repaired, start);
    const auto repair_events = repaired.rig.metadata.scheduler->events;
    check(repair_events > 2 + base.binding.legs, "missing head repair");
    std::cout << "log events " << events << ", recovery events " << repair_events << '\n';
    enumerate(base, history(base), events, exercise);
    enumerate(split, start, repair_events, reopen);
}

void logged_session_tests()
{
    if (per_request_durability)
    {
        return;
    }
    refusals();
    degraded_copy();
    data_credits();
    dirty_shrink();
    group_limit();
    damaged_body();
    exhaustion(false);
    exhaustion(true);
}
} // namespace tau::shora::test
