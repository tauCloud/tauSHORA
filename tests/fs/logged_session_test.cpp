#include <tau/shora/fs/logged_session.hpp>
#include "../../apps/shorafs/log_group.hpp"
#include "../../src/fs/ownership.hpp"
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <bit>
#include <chrono>
#include <future>
#include <iostream>
#include <random>
#include <ranges>
#include <set>
#include <thread>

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
        raid_config config = {raid_layout::mirror, 2},
        std::uint32_t sector = 4096,
        std::uint32_t arena = 32,
        std::uint32_t active = 4,
        std::size_t background = 0,
        bool orphan = false,
        std::uint32_t unit = 0,
        unsigned files = 0,
        unsigned indexes = 0,
        std::uint32_t open = 2
    )
        : rig(config, 7, capacity > 2048 ? 256_MiB : 16_MiB, {sector, std::bit_ceil(capacity), capacity, open, active})
    {
        {
            auto array = rig.create(5, unit ? unit : sector);
            array->create_volume("vol", 5);
            // All indexes share one overlay budget. More of them lower
            // the dirty page limit of each.
            for (unsigned i = 0; i < indexes; ++i)
            {
                array->create_index("vol", "spare" + std::to_string(i), 64, 4, {});
            }
            shora_fs fs(*array, "vol", shora_fs::mode::format, arena, 3);
            fs.write(fs.create("base").ino, 4096, byte_buffer(5_KiB, 77));
            if (background)
            {
                const auto ino = fs.create("background").ino;
                for (std::size_t offset = 0; offset < background; offset += 64_KiB)
                {
                    fs.write(ino, offset, byte_buffer(64_KiB, 51));
                }
            }
            for (unsigned i = 0; i < files; ++i)
            {
                fs.create(std::to_string(i));
            }
            if (orphan)
            {
                fs.write(fs.create("open").ino, 0, byte_buffer(9_KiB, 33));
                fs.unlink("open", shora_fs::root, true);
            }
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
        check(fs.stats().free_frames + (lsn - fs.stats().applied) == 16384, "lost backlog credits");
        std::uint64_t live = 0;
        for (const auto& f : std::views::values(files))
        {
            live += f.allocated;
        }
        check(fs.usage().live == live && fs.usage().used == live, "wrong visible usage");
        verify_entries(fs);
    }

    template <class Filesystem>
    void verify_entries(const Filesystem& fs) const
    {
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
    std::int64_t clock = 100 + static_cast<std::int64_t>(m.lsn);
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

void enumerate(
    const images& base,
    const history& start,
    std::size_t events,
    void (*run)(images&, history&),
    void (*verify)(images&, const history&) = recover,
    std::size_t extra_tear = 0
)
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
            const auto tear = extra_tear && site % 2 ? extra_tear : tears[site % tears.size()];
            scheduler.plan = fault_plan{site, fault, tear};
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
                verify(cold, expected);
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

// One sector-aligned frame contains two unaligned images. Neither
// earlier RAM bytes nor an older HDD mapping can satisfy a cache miss.
void image_refill()
{
    const images disk(true, 1_MiB, 256, {raid_layout::mirror, 2}, 4096, 256);
    const auto& source = disk.logs[0];
    const auto media = std::make_shared<v9_media>(source->identity(), source->size());
    media->overwrite(0, source->read(0, 8192));
    const auto log = std::make_shared<v9_device>(media, disk.rig.metadata.scheduler);
    const wl::devices logs{log, disk.logs[1]};
    const byte_buffer first(4_KiB, 21);
    const byte_buffer second(4_KiB, 22);
    constexpr auto damage = 12_KiB + 2048;
    {
        session fs(disk.members(), "vol", logs, mode::writable);
        auto both = first;
        both.insert(both.end(), second.begin(), second.end());
        fs.write(2, 0, both);
        auto pending = fs.prepare_image(2, 0);
        check(pending.has_value() && !fs.prepare_image(2, 1), "prepare only whole aligned images");
        fs.sync();
        for (unsigned i = 2; i < 70; ++i)
        {
            fs.write(2, i * 4_KiB, byte_buffer(4_KiB, 33));
        }
        const auto before = log->reads;
        check(fs.read(2, 2 * 4_KiB, 4_KiB) == byte_buffer(4_KiB, 33) && log->reads == before, "read pending media");
        media->corrupt(damage);
        check(fs.read(2, 0, 4_KiB) == first && log->reads == before + 1, "did not retry bad image on mirror");
        media->corrupt(damage);
        log->fail_reads = true;
        check(fs.read(2, 4_KiB, 4_KiB) == second, "did not retry unreadable log");
        log->fail_reads = false;
        pending->fetch();
        const auto held = pending->finish();
        check(held && *held == first, "recycling a committed slot changed a pending read");
        fs.sync();
    }
    {
        session fs(disk.members(), "vol", logs, mode::writable);
        const auto before = log->reads;
        for (unsigned i = 2; i < 69; ++i)
        {
            check(fs.read(2, i * 4_KiB, 1) == byte_buffer{33}, "wrong replay refill");
            check(fs.read(2, 0, 4_KiB) == first, "lost hot image");
        }
        check(log->reads == before + 68, "did not retain recently read page");
        check(fs.read(2, 4_KiB, 4_KiB) == second, "refill before partial overwrite");
        auto old = fs.prepare_image(2, 4_KiB);
        check(old.has_value(), "expected resident image");
        fs.write(2, 4_KiB + 77, byte_buffer{46});
        fs.sync();
        old->fetch();
        check(!old->finish(), "stale image after partial overwrite");
    }
    {
        session fs(disk.members(), "vol", logs, mode::writable);
        auto partial = second;
        partial[77] = 46;
        check(fs.read(2, 4_KiB, 4_KiB) == partial, "lost partial update on evicted page");
        // The partial replay checked the second page. The first is cold.
        media->corrupt(damage);
        auto bad = disk.logs[1]->read(12_KiB, 4_KiB);
        bad[2048] ^= 1;
        disk.logs[1]->write_fua(12_KiB, bad);
        fails(errc::io, [&] { fs.read(2, 0, 1); });
        fails(errc::io, [&] { fs.sync(); });
        media->corrupt(damage);
        bad[2048] ^= 1;
        disk.logs[1]->write_fua(12_KiB, bad);
    }
    {
        const session fs(disk.members(), "vol", {nullptr, logs[1]}, mode::read_only, logs[0]->size());
        check(fs.read(2, 0, 4_KiB) == first, "could not refill from known survivor");
    }
}

// Drop the whole image cache before splitting a multi-page frame.
// The first log read must gather all fifteen forward copies together.
void cold_split()
{
    const images disk(false, 1_MiB, 256, {raid_layout::mirror, 2}, 4096, 256);
    const auto& source = disk.logs[0];
    const auto media = std::make_shared<v9_media>(source->identity(), source->size());
    media->overwrite(0, source->read(0, 8192));
    const auto log = std::make_shared<v9_device>(media, disk.rig.metadata.scheduler);
    const wl::devices logs{log, nullptr};
    byte_buffer data(64_KiB);
    for (std::size_t i = 0; i < data.size(); ++i)
    {
        data[i] = static_cast<std::uint8_t>(1 + i / 4_KiB);
    }
    {
        session fs(disk.members(), "vol", logs, mode::writable);
        fs.write(2, 0, data);
        fs.sync();
    }
    {
        session fs(disk.members(), "vol", logs, mode::writable);
        std::size_t first = 0;
        log->before_read = [&](auto, auto length)
        {
            if (!first)
            {
                first = length;
            }
        };
        const auto step = fs.drain_step(1, true);
        log->before_read = {};
        check(step.pages == 1 && step.carried == 15 && first >= 60_KiB, "unbatched cold split");
        check(fs.read(2, 0, data.size()) == data, "bad split across installed and carried pages");
    }
    {
        const session fs(disk.members(), "vol", logs, mode::writable);
        check(fs.read(2, 0, data.size()) == data, "lost carried pages after restart");
    }
}

void refusals()
{
    {
        const images tiny(false, 24_KiB);
        const auto before = tiny.rig.metadata.scheduler->events;
        fails(
            errc::unsupported,
            [&] { session(tiny.members(), "vol", tiny.devices(), mode::writable, {}, shora_fs::unix_ns, 4_KiB); }
        );
        check(tiny.rig.metadata.scheduler->events == before, "repaired heads before checking mount request size");
    }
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
        fails(errc::read_only, [&] { fs.drain(); });
        fails(errc::read_only, [&] { fs.audit(); });
    }
    {
        session fs(group, "vol", logs, mode::writable);
        rejects([&] { session(group, "vol", logs, mode::writable); });
        rejects([&] { fence::detach(group, "vol", logs); });
        rejects([&] { fs.create(".."); });
        fs.mkdir("p");
        fs.mkdir("q", 3);
        fs.audit();
        check(fs.stats().visible == 2 && !fs.stats().committed, "audit published pending writes");
        rejects([&] { fs.rename("p", "cycle", 1, 4); });
        rejects([&] { fs.rmdir("p"); });
        rejects([&] { fs.rename("base", "p"); });
        fails(errc::unsupported, [&] { fs.write(2, 0, byte_buffer(1_MiB + 1)); });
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
    {
        images interrupted(disk, policy::drop_all);
        {
            session fs(interrupted.members(), "vol", interrupted.devices(), mode::writable);
            auto& scheduler = *interrupted.rig.metadata.scheduler;
            scheduler.plan = fault_plan{scheduler.events, fault_kind::io_error};
            fails(errc::io, [&] { fs.drain(); });
            fails(errc::io, [&] { fs.stats(); });
            fails(errc::io, [&] { fs.drain(); });
            fails(errc::io, [&] { fs.create("blocked"); });
            check(!interrupted.logs[0]->try_acquire_writer(), "lost log lease after failed drain");
        }
        session fs(interrupted.members(), "vol", interrupted.devices(), mode::writable);
        check(fs.drain().edits == 1 && fs.stats().applied == 4, "failed drain lost prefix");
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

void ordinary(const images& disk, const model& expected)
{
    const auto members = disk.members();
    stripe_array array(checkpoint_store::assemble(members.metadata, false), members.data);
    check(shora_fs::fsck(array, "vol").clean(), "detached checker failed");
    const shora_fs fs(array, "vol", shora_fs::mode::check);
    check(fs.format_version() == 3, "detach did not restore Format 3");
    check(fs.orphans().empty(), "kept a file without a name");
    expected.verify_entries(fs);
}

void data_credits()
{
    const images base(false, 1_MiB, 8, {raid_layout::mirror, 2}, 4096, 32, 2);
    images disk(base, policy::drop_all);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        fs.create("full");
        check(fs.stats().free_pages == 30, "stranded tail or empty zones");
        fs.write(3, 0, byte_buffer(64_KiB, 16));
        fs.append(3, byte_buffer(32_KiB, 8));
        check(fs.stats().free_pages == 6, "lost remaining append budget");
        fails(errc::no_space, [&] { fs.append(3, byte_buffer(28_KiB)); });
        fs.write(3, 64_KiB, byte_buffer(1, 19));
        fs.sync();
    }
    images cold(disk, policy::drop_all);
    byte_buffer expected(64_KiB, 16);
    expected.resize(96_KiB, 8);
    expected[64_KiB] = 19;
    {
        session fs(cold.members(), "vol", cold.devices(), mode::writable);
        check(fs.stats().free_pages == 6 && fs.read(3, 0, 100_KiB) == expected, "multi-zone replay");
        // The first frame exceeds the initial six-page tail and one
        // complete zone. Fund every page before releasing any segment.
        fs.append(3, byte_buffer(24_KiB, 21));
        check(!fs.stats().free_pages && fs.stats().free_slots >= 25, "wrong exhausted resource");
        fails(errc::no_space, [&] { fs.append(3, byte_buffer(1)); });
        fs.sync();
        const auto split = fs.drain_step(64, true);
        check(split.pages == 6 && split.carried == 10, "wrong first tail split");
        check(!fs.stats().free_pages && fs.stats().reserved_pages == 24, "evacuation zone lent");
    }
    {
        session fs(cold.members(), "vol", cold.devices(), mode::writable);
        check(fs.drain().pages == 24, "lost charges across restart");
        check(!fs.stats().free_pages, "evacuation zone borrowed after drain");
    }
    fence::detach(cold.members(), "vol", cold.devices());
    expected.resize(120_KiB, 21);
    const auto array = cold.rig.open(false);
    check(shora_fs::fsck(*array, "vol").clean(), "full checker failed");
    const shora_fs fs(*array, "vol", shora_fs::mode::check);
    check(fs.read(3, 0, 128_KiB) == expected, "full volume lost data");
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
    {
        session fs(cold.members(), "vol", cold.devices(), mode::writable);
        fs.drain();
        expected.verify(fs);
    }
    fence::detach(cold.members(), "vol", cold.devices());
    ordinary(cold, expected);
}

// Removing a file changes the link of the next higher inode, even when
// nothing else touched that one. The first pack also has to free a file
// that lost its name before the log was bound.
void untouched_links()
{
    const images disk(false, 256_KiB, 128, {raid_layout::mirror, 2}, 4096, 32, 4, 0, true);
    model expected(disk);
    expected.next = 4;
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + expected.lsn; });
        for (const auto* name : {"a", "b", "c", "d", "e"})
        {
            const auto ino = fs.create(name).ino;
            expected.add(name, 1, false, {0, 0, 0600});
            fs.write(ino, 0, byte_buffer(17, 5));
            expected.write(ino, 0, byte_buffer(17, 5));
        }
        fs.drain();
        for (const auto* name : {"b", "c", "e"})
        {
            const auto ino = fs.lookup(name).value().ino;
            fs.unlink(name);
            expected.remove(ino);
            fs.drain();
            expected.verify(fs);
            const images cold(disk, policy::drop_all);
            expected.verify(session(cold.members(), "vol", cold.devices(), mode::read_only));
        }
    }
    fence::detach(disk.members(), "vol", disk.devices());
    ordinary(disk, expected);
}

// Leave both slots full of valid old frames. The next append will
// overwrite the first header, even on the smallest two-segment logs.
void wrap(const images& disk, model& m, unsigned laps)
{
    session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
    const auto count =
        disk.binding.segments * ((disk.binding.segment_bytes - wl::block_bytes) / disk.binding.alignment);
    for (unsigned lap = 0; lap < laps; ++lap)
    {
        for (std::uint64_t i = 0; i < count; ++i)
        {
            fs.set_attributes(2, {});
            m.files.at(2).attrs.ctime_ns = m.tick();
        }
        fails(errc::no_space, [&] { fs.set_attributes(2, {}); });
        check(fs.drain().edits == 1, "metadata lap did not drain");
        const auto head = wl::inspect(disk.binding, disk.devices()).selected;
        check(head.floor == head.committed && head.floor.lsn == m.lsn, "floor did not advance");
        m.verify(fs);
    }
}

void reuse(bool mirror)
{
    // Leave room for four images after a partial floor segment.
    const images disk(mirror, 56_KiB);
    model m(disk);
    wrap(disk, m, 12);
    const images old(disk, policy::drop_all);
    for (unsigned lap = 0; lap < 32; ++lap)
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        m.verify(fs);
        for (unsigned i = 0; i < 4; ++i)
        {
            const auto offset = 4090 + (i * 47 + lap) % 200;
            const byte_buffer bytes(1, static_cast<std::uint8_t>(lap + i));
            fs.write(2, offset, bytes);
            m.write(2, offset, bytes);
        }
        fs.sync();
        if (!lap)
        {
            images stale(disk, policy::drop_all);
            stale.logs[0]->write_fua(12_KiB, old.logs[0]->read(12_KiB, 4096));
            rejects([&] { session(stale.members(), "vol", stale.devices(), mode::writable); });
            m.verify(session(old.members(), "vol", disk.devices(), mode::read_only));
        }
        check(fs.drain().pages <= 2 && fs.stats().applied == m.lsn, "wrapped pack did not drain");
        m.verify(fs);
    }
    rejects([&] { session(disk.members(), "vol", old.devices(), mode::read_only); });
    rejects([&] { session(old.members(), "vol", disk.devices(), mode::read_only); });
    fence::detach(disk.members(), "vol", disk.devices());
    ordinary(disk, m);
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
    const images base(false, slots ? 8_MiB : 32_KiB, 60, {raid_layout::mirror, 2}, 4096, slots ? 128 : 32);
    images disk(base, policy::drop_all);
    session::statistics full{};
    unsigned padding = 0;
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        fs.create("ok");
        if (slots)
        {
            while (fs.stats().free_slots >= 50)
            {
                fs.create(std::to_string(++padding));
            }
            fs.drain();
            fs.write(3, 0, byte_buffer(64_KiB, 13));
            fails(errc::no_space, [&] { fs.append(3, byte_buffer(64_KiB, 14)); });
            check(fs.read(3, 0, 128_KiB) == byte_buffer(64_KiB, 13), "short append after slot refusal");
        }
        else
        {
            fs.write(3, 0, byte_buffer(4096, 13));
            // Two 12 KiB segments, each with 16 sectors after its header.
            // Fill the remaining six sectors here and all 16 in the next.
            for (unsigned i = 0; i < 22; ++i)
            {
                fs.set_attributes(3, {});
            }
            check(fs.stats().occupied_bytes == fs.stats().ring_bytes, "loose ring fixture");
            fails(errc::no_space, [&] { fs.create("lost"); });
            check(!fs.lookup("lost"), "namespace changed on ring refusal");
        }
        check(fs.needs_service(), "refused request did not trigger service");
        full = fs.stats();
        check(
            full.visible == 2 + (slots ? padding : 22) && full.committed == (slots ? 1 + padding : 0)
                && full.next_inode == 4 + padding,
            "ENOSPC changed prefix"
        );
        fs.sync();
    }
    const images cold(disk, policy::drop_all);
    {
        session fs(cold.members(), "vol", cold.devices(), mode::writable);
        const auto opened = fs.stats();
        check(
            opened.committed == full.visible && opened.next_inode == full.next_inode
                && opened.free_slots == full.free_slots && opened.free_pages == full.free_pages
                && opened.free_frames == full.free_frames,
            "lost admission credits"
        );
        check(fs.read(3, 0, 128_KiB) == byte_buffer(slots ? 64_KiB : 4096, 13), "accepted prefix not syncable");
        if (!slots)
        {
            fails(errc::no_space, [&] { fs.unlink("ok"); });
            fs.sync();
        }
        fs.drain();
        check(fs.stats().applied == full.visible, "full log did not drain");
    }
    fence::detach(cold.members(), "vol", cold.devices());
    stripe_array array(checkpoint_store::assemble(cold.members().metadata, false), cold.members().data);
    check(shora_fs::fsck(array, "vol").clean(), "full log checker failed");
    const shora_fs ordinary_fs(array, "vol", shora_fs::mode::check);
    check(ordinary_fs.read(3, 0, 128_KiB) == byte_buffer(slots ? 64_KiB : 4096, 13), "full log lost data");
}

// Fill the metadata reservation with real inode and attribute pairs.
// Leave enough log and data space that only the arena can refuse.
void dense_arena()
{
    const images disk(false, 2_MiB);
    model expected(disk);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + expected.lsn; });
        while (fs.stats().free_slots >= 2)
        {
            const auto name = std::to_string(expected.next);
            fs.create(name);
            expected.add(name, 1, false, {0, 0, 0600});
        }
        check(fs.stats().free_pages && expected.lsn > 100, "small arena fixture");
        fails(errc::no_space, [&] { fs.create("overflow"); });
        fs.sync();
    }
    const images cold(disk, policy::drop_all);
    {
        session fs(cold.members(), "vol", cold.devices(), mode::writable);
        const auto result = fs.drain();
        check(result.edits == 1 && !result.appends, "split dense metadata batch");
        fails(errc::no_space, [&] { fs.write(2, 0, byte_buffer(1)); });
        expected.verify(fs);
    }
    fence::detach(cold.members(), "vol", cold.devices());
    ordinary(cold, expected);
}

void shifted_install()
{
    // The base leaves two pages before the first installed extent.
    const images disk(true, 2_MiB, 512, {raid_layout::raid10, 4}, 4096, 128, 4, 0, false, 64_KiB);
    byte_buffer data;
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        for (unsigned i = 0; i < 5; ++i)
        {
            const byte_buffer piece(64_KiB, static_cast<std::uint8_t>(i + 10));
            fs.write(2, data.size(), piece);
            data.insert(data.end(), piece.begin(), piece.end());
            check(fs.drain().pages == 16, "shifted log extension changed page charges");
        }
    }
    images cold(disk, policy::drop_all);
    fence::detach(cold.members(), "vol", cold.devices());
    auto array = cold.rig.open();
    shora_fs fs(*array, "vol", shora_fs::mode::mount);
    const auto before = array->read_stats().member_reads;
    check(
        fs.read(2, 64_KiB, 4_KiB) == byte_buffer(4_KiB, 11) && array->read_stats().member_reads == before + 1,
        "installed proof crossed a shard"
    );
    check(fs.read(2, 0, data.size()) == data, "shifted log drain changed bytes");
}

void split_extents(raid_config layout)
{
    const images disk(true, 1_MiB, 96, layout, 4096, 128);
    model m(disk);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        for (std::size_t i = 0; i < 3; ++i)
        {
            const byte_buffer bytes(64_KiB, static_cast<std::uint8_t>(70 + i));
            fs.write(2, i * 64_KiB, bytes);
            m.write(2, i * 64_KiB, bytes);
        }
        check(fs.drain().appends == 1, "did not form a long run");
    }
    const images stale(disk, policy::drop_all);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        for (const auto offset : std::array<std::size_t, 3>{130_KiB, 4094, 63_KiB})
        {
            const byte_buffer bytes(17, 89);
            fs.write(2, offset, bytes);
            m.write(2, offset, bytes);
        }
        fs.truncate(2, 170_KiB + 23);
        m.resize(2, 170_KiB + 23);
        fs.truncate(2, 192_KiB);
        m.resize(2, 192_KiB);
        const std::string name(255, 'a');
        fs.rename("base", name);
        m.move(2, 1, name);
        fs.create("gone");
        m.add("gone", 1, false, {0, 0, 0600});
        fs.unlink("gone");
        m.remove(3);
        fs.drain();
        m.verify(fs);
    }
    rejects([&] { session(disk.members(), "vol", stale.devices(), mode::writable); });
    rejects([&] { fence::detach(disk.members(), "vol", stale.devices()); });
    {
        const session fs(disk.members(), "vol", {disk.logs[0], nullptr}, mode::read_only, disk.logs[1]->size());
        m.verify(fs);
    }
    fence::detach(disk.members(), "vol", disk.devices());
    ordinary(disk, m);
    stripe_array array(checkpoint_store::assemble(disk.members().metadata), disk.members().data);
    shora_fs fs(array, "vol", shora_fs::mode::mount);
    check(fs.create("later").ino == m.next, "detach recycled a committed inode");
    fs.sync();
}

void read_cost(std::uint64_t capacity)
{
    const images disk(false, 192_KiB, capacity, {raid_layout::mirror, 2}, 4096, 160, 4, capacity * 2048);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        fs.write(2, 0, byte_buffer(4096, 41));
        fs.drain();
        fs.write(2, 0, byte_buffer(31, 42));
        fs.sync();
    }
    const images cold(disk, policy::drop_all);
    auto total = [&]
    {
        std::uint64_t bytes = 0;
        for (const auto& device : cold.rig.metadata.simulated)
        {
            bytes += device->read_bytes;
        }
        for (const auto& device : cold.rig.simulated)
        {
            bytes += device->data.read_bytes;
        }
        return bytes;
    };
    // Use the same byte counters on both sides of the binding.
    const auto& source = cold.logs.front();
    auto media = std::make_shared<v9_media>(source->identity(), source->size());
    media->overwrite(0, source->read(0, source->size()));
    const auto log = std::make_shared<v9_device>(media, cold.rig.metadata.scheduler);
    session fs(cold.members(), "vol", {log, nullptr}, mode::writable);
    const auto opened = total();
    const auto log_opened = log->read_bytes;
    check(fs.drain().pages == 1, "wrong measured drain");
    const auto batch = total() - opened;
    std::cout << capacity * 5 * 4096 << " volume bytes, HDD reads " << opened << " open, " << batch
              << " drain, log reads " << log_opened << " open, " << log->read_bytes - log_opened << " drain\n";
    std::uint64_t data = 0;
    for (const auto& device : cold.rig.simulated)
    {
        data += device->data.read_bytes;
    }
    check(data <= 16_KiB && batch < 768_KiB, "unrelated file read during recovery or drain");
    fs.audit();
    check(total() - opened - batch > capacity * 2048, "full audit skipped background");
}

void delayed_damage()
{
    const images disk(false);
    // The original 5 KiB extent is the only data on the members.
    for (const auto& member : disk.rig.media)
    {
        member->corrupt(member->pages.begin()->first * 4096);
    }
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        fs.write(fs.create("new").ino, 0, byte_buffer(17, 35));
        fs.drain();
        check(fs.read(3, 0, 17) == byte_buffer(17, 35), "unrelated drain lost data");
        rejects([&] { fs.audit(); });
        fails(errc::io, [&] { fs.sync(); });
    }
    {
        const session fs(disk.members(), "vol", disk.devices(), mode::read_only);
        rejects([&] { fs.read(2, 4096, 1); });
        fails(errc::io, [&] { fs.read(3, 0, 1); });
    }
    rejects([&] { fence::detach(disk.members(), "vol", disk.devices()); });
}

void interrupted_verification()
{
    const images disk(true);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        fs.write(fs.create("partial").ino, 0, byte_buffer(17, 99));
        fs.sync();
    }
    const images before(disk, policy::drop_all);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        fs.drain();
    }
    // Recreate the cut immediately before F. Damage only the hidden
    // padding on one member. Even a correct mirror read cannot free it.
    const auto& member = disk.rig.media.front();
    const auto& original = before.rig.media.front();
    for (const auto& [number, bytes] : member->pages)
    {
        if (!original->pages.contains(number))
        {
            member->corrupt(number * 4096 + 4095);
            break;
        }
    }
    rejects([&] { session(disk.members(), "vol", before.devices(), mode::writable); });
    check(!wl::inspect(disk.binding, before.devices()).selected.floor.lsn, "released damaged append");
}

// An intact predecessor on a lagging member does not prove that it
// received the new CoW pages. Never fill in just its missing certificate.
void stale_replica()
{
    const images disk(false);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        fs.write(2, 0, byte_buffer(1, 44));
        fs.drain();
        fs.rename("base", "new");
        fs.sync();
    }
    const images prior(disk, policy::drop_all);
    std::vector<std::uint64_t> pages;
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        disk.rig.metadata.simulated[1]->observe_write = [&](auto at, auto size)
        {
            for (auto end = at + size; at >= checkpoint_store::media_size && at < end; at += 4096)
            {
                pages.push_back(at);
            }
        };
        fs.drain();
        disk.rig.metadata.simulated[1]->observe_write = {};
    }
    auto mixed = disk.members();
    mixed.metadata[1] = prior.members().metadata[1];
    rejects([&] { session(mixed, "vol", prior.devices(), mode::writable); });
    check(wl::inspect(disk.binding, prior.devices()).selected.floor.lsn == 1, "released with a stale replica");
    // The slots of the new pages can also hold nothing valid at all.
    check(!pages.empty(), "no new metadata pages");
    for (const auto at : pages)
    {
        prior.rig.metadata.media[1]->corrupt(at + 100);
    }
    rejects([&] { session(mixed, "vol", prior.devices(), mode::writable); });
    check(wl::inspect(disk.binding, prior.devices()).selected.floor.lsn == 1, "released with a damaged replica");
    for (unsigned missing = 0; missing < 2; ++missing)
    {
        auto group = disk.members();
        group.metadata.erase(group.metadata.begin() + missing);
        group.data.erase(group.data.begin() + missing);
        fails(errc::unsupported, [&] { checkpoint_store::assemble(group.metadata, false); });
        const session fs(group, "vol", disk.devices(), mode::read_only);
        check(fs.lookup("new") && fs.read(2, 0, 1) == byte_buffer(1, 44), "lost inline certificate");
    }
}

// A large v9 directory cannot fit in a certificate. Check the original
// preparation and invalidation path too, including a damaged shard at F.
void large_root()
{
    constexpr unsigned zones = 26000;
    v9_rig rig({raid_layout::mirror, 2}, zones + 4, 128_MiB, {4096, 8, 8, 0, 0});
    {
        array_options options{};
        options.journal_bytes = 4_MiB;
        auto array = rig.create(zones, 4096, options);
        array->create_volume("vol", 5);
        const shora_fs fs(*array, "vol", shora_fs::mode::format, 32, 3);
    }
    rig.restart();
    const zoned_file_set members{rig.metadata.devices, rig.devices};
    const auto leg =
        std::make_shared<memory_device>(std::make_shared<media_image>("log", 256_KiB), rig.metadata.scheduler);
    const wl::devices logs{leg, nullptr};
    const auto binding = fence::bind(members, "vol", logs, fence::mode::single);
    std::uint64_t preparation = 0;
    {
        session fs(members, "vol", logs, mode::writable);
        const auto ino = fs.create("file").ino;
        fs.drain();
        fs.write(ino, 0, byte_buffer(1, 42));
        fs.sync();
        rig.metadata.simulated.front()->observe_write = [&](auto at, auto)
        {
            if (at < checkpoint_store::media_size && at % checkpoint_store::bank_size == 4096)
            {
                preparation = at;
            }
        };
        check(fs.drain_step(1, true).pages == 1 && preparation, "missing large-root preparation");
    }
    const auto end = wl::inspect(binding, logs).selected;
    auto& replica = *rig.metadata.media.front();
    replica.corrupt(preparation + 200);
    rejects([&] { session(members, "vol", logs, mode::writable); });
    check(wl::inspect(binding, logs).selected == end, "repaired over missing preparation");
    replica.corrupt(preparation + 200);
    fence::detach(members, "vol", logs);
}

// Every member write of a drain silently stores one flipped bit, first
// while the session runs and then after a cut just before F moves.
// No write in this self-contained checkpoint replaces another.
void silent_damage(std::size_t length, raid_config config, std::uint32_t sector)
{
    images base(false, 256_KiB, 128, config, sector, 32, 2);
    model m(base);
    {
        session fs(base.members(), "vol", base.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        fs.write(2, 4096, byte_buffer(700, 3));
        m.write(2, 4096, byte_buffer(700, 3));
        fs.drain();
        fs.create("new");
        m.add("new", 1, false, {0, 0, 0600});
        fs.write(3, 0, byte_buffer(length, 9));
        m.write(3, 0, byte_buffer(length, 9));
        fs.sync();
    }
    const images start(base, policy::drop_all);
    const auto floor = [](const images& disk) { return wl::inspect(disk.binding, disk.devices()).selected.floor.lsn; };
    const auto before = floor(start);
    check(before < m.lsn, "nothing left to drain");
    auto open = [](const images& disk)
    { return std::make_unique<session>(disk.members(), "vol", disk.devices(), mode::writable); };

    struct target
    {
        std::size_t event, member;
        std::uint64_t offset;
        bool data;
    };

    std::vector<target> targets;
    std::size_t release = 0;
    {
        const images control(start, policy::drop_all);
        auto fs = open(control);
        const auto& trace = control.rig.metadata.scheduler->trace;
        const auto first = trace.size();
        fs->drain();
        for (auto i = first; i < trace.size(); ++i)
        {
            const std::string_view event(trace[i]);
            if (event.starts_with("log-0:fua:") && !release)
            {
                release = i;
            }
            const auto colon = event.rfind(':');
            const bool writes =
                event.find(":write:") != std::string_view::npos || event.find(":fua:") != std::string_view::npos;
            if (!event.starts_with("disk-") || !writes)
            {
                continue;
            }
            targets.push_back(
                {i,
                 static_cast<std::size_t>(event[5] - '0'),
                 std::stoull(std::string(event.substr(colon + 1))),
                 trace[i - 1].ends_with(":advance-wp")}
            );
        }
    }
    check(release && !targets.empty(), "missing drain writes");
    for (const auto& t : targets)
    {
        check(
            std::ranges::none_of(
                targets,
                [&](const auto& b)
                { return b.event > t.event && b.member == t.member && b.offset == t.offset && b.data == t.data; }
            ),
            "redundant certificate invalidation"
        );
    }

    for (const auto& t : targets)
    {
        for (const std::size_t byte : {0, 200})
        {
            const images disk(start, policy::drop_all);
            {
                auto fs = open(disk);
                auto& device = t.data ? disk.rig.simulated[t.member]->data : *disk.rig.metadata.simulated[t.member];
                device.silent = v9_device::damage{t.event, byte};
                rejects([&] { fs->drain(); });
                fails(errc::io, [&] { fs->sync(); });
            }
            check(floor(disk) == before, "released log space above a damaged write");
            m.verify(session(disk.members(), "vol", disk.devices(), mode::read_only));
        }
    }

    const images live(start, policy::drop_all);
    try
    {
        auto fs = open(live);
        live.rig.metadata.scheduler->plan = fault_plan{release, fault_kind::crash_before};
        fs->drain();
        check(false, "missed floor cut");
    }
    catch (const power_cut_event&)
    {
    }
    const images cut(live, policy::drop_all);
    rejects([&] { fence::detach(cut.members(), "vol", cut.devices()); });
    std::size_t refused = 0;
    for (const auto& t : targets)
    {
        const images disk(cut, policy::drop_all);
        (t.data ? disk.rig.media : disk.rig.metadata.media)[t.member]->corrupt(t.offset + 200);
        // The pack and the native root are checked on every member and
        // certificates are completed. The commit already compared all
        // copies of an index or journal page, so opening uses a good one
        // and leaves the damaged one to the full audit.
        try
        {
            open(disk);
        }
        catch (const error&)
        {
            ++refused;
            check(floor(disk) == before, "released log space above a damaged checkpoint");
            m.verify(session(disk.members(), "vol", disk.devices(), mode::read_only));
            continue;
        }
        check(!t.data && t.offset != 4096, "missed a damaged shard");
        auto audit = [&] { open(disk)->audit(); };
        if (t.offset)
        {
            rejects(audit);
            rejects([&] { fence::detach(disk.members(), "vol", disk.devices()); });
        }
        else
        {
            audit();
        }
        m.verify(session(disk.members(), "vol", disk.devices(), mode::read_only));
    }
    // Three pages precede this pack in its zone.
    const bool tail = (12_KiB + (length + 4095) / 4096 * 4096) % (config.data_members() * std::size_t{sector});
    const std::size_t data = std::ranges::count(targets, true, &target::data) ? 1 : 0;
    check(refused == config.members * (data + tail), "missed a damaged part of the pack");
    open(cut);
    check(floor(cut) == m.lsn, "writable open left the floor behind");
    fence::detach(cut.members(), "vol", cut.devices());
    ordinary(cut, m);
}

void mixed_writes()
{
    const images disk(false, 768_KiB, 256, {raid_layout::mirror, 2}, 4096, 160);
    model m(disk);
    const auto& trace = disk.rig.metadata.scheduler->trace;
    const auto first = trace.size();
    std::uint64_t appends = 0;
    std::uint64_t pages = 0;
    for (unsigned round = 0; round < 20; ++round)
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        m.verify(fs);
        for (unsigned i = 0; i < 40; ++i)
        {
            const auto offset = i % 5 ? (i % 5 - 1) * 4096 : (4 + (round * 8 + i / 5) * 37 % 160) * 8192;
            const byte_buffer bytes(4096, static_cast<std::uint8_t>(m.lsn));
            fs.write(2, offset, bytes);
            m.write(2, offset, bytes);
            fs.sync();
        }
        const auto result = fs.drain();
        pages += result.pages;
        appends += result.appends;
        m.verify(fs);
    }
    std::size_t data = 0;
    std::size_t writes = 0;
    std::size_t heads = 0;
    for (const auto& event : std::span(trace).subspan(first))
    {
        heads += event.starts_with("log-0:fua:") && std::stoull(event.substr(10)) < 8192;
        data += event.ends_with(":advance-wp");
        writes += event.starts_with("disk-")
                  && (event.find(":write:") != std::string::npos || event.find(":fua:") != std::string::npos);
    }
    const auto head = wl::inspect(disk.binding, disk.devices()).selected;
    check(head.committed.lsn == 800 && head.floor == head.committed, "unexpected extra log frames");
    check(heads == 800 + 2 * appends, "wrong number of commit or floor phases");
    check(appends == 20 && pages == 240 && data == 40, "wrong mixed placement");
    std::cout << "800 mixed writes, " << pages << " pages, " << appends << " appends, " << data
              << " member data writes, " << writes << " HDD writes\n";
    fence::detach(disk.members(), "vol", disk.devices());
    ordinary(disk, m);
}

void placements(bool hot)
{
    const images disk(false, hot ? 88_MiB : 1_MiB, 96, {raid_layout::mirror, 2}, 4096, 160);
    constexpr unsigned files = 8;
    const auto count = hot ? 10000U : 64U;
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        for (unsigned i = 0; i < (hot ? 1 : files); ++i)
        {
            fs.create(std::to_string(i));
        }
        for (unsigned i = 0; i < count; ++i)
        {
            const auto n = hot ? 0U : (i * 37) % count;
            fs.write(3 + n % files, n / files * 8_KiB, byte_buffer(4096, static_cast<std::uint8_t>(i)));
            fs.sync();
        }
    }
    const auto& trace = disk.rig.metadata.scheduler->trace;
    auto writes = [&]
    { return std::ranges::count_if(trace, [](const auto& event) { return event.ends_with(":advance-wp"); }); };
    auto member_writes = [&]
    {
        return std::ranges::count_if(
            trace,
            [](const auto& event)
            {
                return event.starts_with("disk-")
                       && (event.find(":write:") != std::string::npos || event.find(":fua:") != std::string::npos);
            }
        );
    };
    const auto before = writes();
    const auto initial = member_writes();
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        check(member_writes() == initial, "restart wrote member data");
        const auto result = fs.drain();
        const auto physical = writes() - before;
        std::cout << count << (hot ? " hot" : " scattered") << " 4 KiB writes, " << result.pages << " pages, "
                  << result.appends << " indexed append, " << physical << " member data writes, "
                  << member_writes() - initial << " total drain writes";
        check(result.appends == 1 && result.pages == (hot ? 1 : count) && physical == 2, "wrong pack");
        check(!fs.drain().edits, "repeated drain duplicated data");
    }
    const auto drained = member_writes();
    fence::detach(disk.members(), "vol", disk.devices());
    std::cout << ", " << member_writes() - drained << " detach writes\n";
    stripe_array array(checkpoint_store::assemble(disk.members().metadata, false), disk.members().data);
    check(shora_fs::fsck(array, "vol").clean(), "bad packed graph");
    const shora_fs fs(array, "vol", shora_fs::mode::check);
    for (unsigned i = hot ? count - 1 : 0; i < count; ++i)
    {
        const auto n = hot ? 0U : (i * 37) % count;
        check(
            fs.read(3 + n % files, n / files * 8_KiB, 4096) == byte_buffer(4096, static_cast<std::uint8_t>(i)),
            "wrong packed bytes"
        );
    }
}

void install(images& disk, const model& expected)
{
    session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 100 + expected.lsn; });
    fs.append(7, byte_buffer(3, 91));
    expected.verify(fs);
    const auto result = fs.drain();
    check(result.edits == 2 && result.appends == 2 && fs.stats().applied == expected.lsn, "wrong batch cuts");
    expected.verify(fs);
}

// Exhaust the last writable zone and leave less than one page's
// metadata credit. Neither a remap nor a retry may need a new ticket.
void last_page_cuts(bool mirror)
{
    const images seed(mirror, 48_KiB, 4);
    history expected(seed);
    auto& m = expected.cuts.front();
    {
        session fs(seed.members(), "vol", seed.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        for (unsigned i = 0; i < 13; ++i)
        {
            const byte_buffer bytes(1, static_cast<std::uint8_t>(i));
            fs.write(2, 4098, bytes);
            m.write(2, 4098, bytes);
            fs.drain();
        }
        while (fs.stats().free_slots >= 27)
        {
            auto name = std::to_string(m.next);
            if (fs.stats().free_slots >= 32)
            {
                name.resize(255, 'x');
            }
            fs.create(name);
            m.add(name, 1, false, {0, 0, 0600});
            fs.drain();
        }
        check(fs.stats().free_pages == 1, "expected last writable page");
        fs.write(2, 4098, byte_buffer(1, 94));
        m.write(2, 4098, {94});
        fs.sync();
        expected.ack = m.lsn;
        check(!fs.stats().free_pages && fs.stats().free_slots < 2, "loose last page fixture");
    }
    auto run = [](images& disk, history& want)
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        want.verify(fs);
        check(fs.drain().pages == 1, "missing last page");
    };
    images control(seed, policy::drop_all);
    run(control, expected);
    const auto events = control.rig.metadata.scheduler->events;
    std::cout << events << " last page sites, " << events * 16 << " images\n";
    enumerate(
        seed,
        expected,
        events,
        run,
        [](images& disk, const history& want)
        {
            auto final = want.cuts.front();
            for (unsigned i = 0; i < 2; ++i)
            {
                session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + final.lsn; });
                want.verify(fs);
                check(!fs.stats().free_pages, "last page charged twice or not at all");
                if (i)
                {
                    fs.set_attributes(2, {});
                    final.files.at(2).attrs.ctime_ns = final.tick();
                    fs.drain();
                    final.verify(fs);
                }
            }
            fence::detach(disk.members(), "vol", disk.devices());
            ordinary(disk, final);
        }
    );
}

void finish(images& disk, const model& acknowledged, const model& pending, bool detach)
{
    if (!detach)
    {
        // A cut in drain's initial sync can expose either entire group.
        // Later cuts have exactly the same view across both HDD roots.
        std::uint64_t seen = 0;
        for (unsigned i = 0; i < 2; ++i)
        {
            const session fs(disk.members(), "vol", disk.devices(), mode::read_only);
            const auto lsn = fs.stats().committed;
            check(!i || lsn == seen, "second restart changed prefix");
            seen = lsn;
            (lsn == acknowledged.lsn ? acknowledged : pending).verify(fs);
        }
        auto m = seen == acknowledged.lsn ? acknowledged : pending;
        {
            session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
            m.verify(fs);
            const auto at = m.data.at(7).size();
            check(fs.append(7, byte_buffer(17, 31)) == at, "append skipped or duplicated on resume");
            m.write(7, at, byte_buffer(17, 31));
            fs.sync();
        }
        {
            session fs(disk.members(), "vol", disk.devices(), mode::writable);
            m.verify(fs);
            fs.drain();
            m.verify(fs);
        }
        fence::detach(disk.members(), "vol", disk.devices());
        const images cold(disk, policy::drop_all);
        ordinary(cold, m);
        return;
    }
    for (unsigned i = 0; i < 2; ++i)
    {
        try
        {
            ordinary(disk, pending);
        }
        catch (const error& e)
        {
            check(e.code == errc::unsupported, "lost both ordinary and fenced images");
            try
            {
                const session fs(disk.members(), "vol", disk.devices(), mode::read_only);
                pending.verify(fs);
            }
            catch (const error& fenced)
            {
                // First ordinary certificate coexists with the opposite
                // fence. Only a retry of offline detach may finish it.
                check(fenced.code == errc::invalid, "bad intermediate detach");
            }
        }
    }
    fence::detach(disk.members(), "vol", disk.devices());
    const images cold(disk, policy::drop_all);
    ordinary(cold, pending);
    ordinary(cold, pending);
}

// A restart replays the suffix with every zone closed. It can select
// a larger span, but the charges and the slot and frame credits must agree.
void check_credits(const images& disk, const session& fs)
{
    const auto live = fs.stats();
    const auto cold = session(disk.members(), "vol", disk.devices(), mode::read_only).stats();
    check(
        live.applied == cold.applied && live.visible == cold.visible && live.free_frames == cold.free_frames
            && live.free_slots == cold.free_slots && live.free_pages <= cold.free_pages
            && live.reserved_pages == cold.reserved_pages && live.reserved_copies == cold.reserved_copies,
        "a step changed the credits"
    );
}

// Two 16 KiB segments have 48 sectors after headers. One two-page
// transaction uses 17. Leave exactly nine for its mandatory CARRY.
void last_copy()
{
    const images disk(true, 40_KiB);
    const byte_buffer value(8_KiB, 37);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        fs.write(2, 0, value);
        for (unsigned i = 0; i < 22; ++i)
        {
            fs.set_attributes(2, {});
        }
        const auto full = fs.stats();
        check(full.reserved_copies == 1 && full.occupied_bytes + 4608 == full.ring_bytes, "loose copy reserve");
        fails(errc::no_space, [&] { fs.set_attributes(2, {}); });
        check(fs.stats().visible == full.visible && fs.stats().free_frames == full.free_frames, "charged refusal");
        fs.sync();
        check_credits(disk, fs);
    }
    const images cold(disk, policy::drop_all);
    {
        session fs(cold.members(), "vol", cold.devices(), mode::writable);
        fails(errc::no_space, [&] { fs.set_attributes(2, {}); });
        const auto result = fs.drain_step(1, true);
        check(result.pages == 1 && result.carried == 1 && !fs.stats().reserved_copies, "lost final copy");
        check(wl::inspect(cold.binding, cold.devices()).selected.committed.end == 32_KiB, "copy missed ring end");
        check_credits(cold, fs);
    }
    for (unsigned leg : {0, 1})
    {
        auto logs = cold.devices();
        const auto bytes = logs[leg]->size();
        logs[leg].reset();
        const session fs(cold.members(), "vol", logs, mode::read_only, bytes);
        check(fs.read(2, 0, value.size()) == value, "lost copied page on survivor");
    }
}

// The same bound must work if ordinary allocation already passed the
// former logged ceiling. A scattered edit here cannot assume every
// radix leaf can be replaced in the remaining CoW space.
void ordinary_arena()
{
    const images disk(true, 2_MiB, 4096, {raid_layout::mirror, 2}, 4096, 2048, 4, 6_MiB, false, 0, 20000);
    byte_buffer expected(6_MiB, 51);
    const byte_buffer patch(64_KiB, 93);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        check(fs.list().size() == 20002 && fs.stats().free_frames == 16384, "large binding disabled admission");
        fs.write(3, 8191, patch);
        std::ranges::copy(patch, expected.begin() + 8191);
        fs.sync();
    }
    for (bool step : {false, true})
    {
        const images copy(disk, policy::drop_all);
        {
            session fs(copy.members(), "vol", copy.devices(), mode::writable);
            const auto result = step ? fs.drain_step(64, true) : fs.drain();
            check(result.carried && result.edits && (step || result.pages == 17), "unfunded wide frame");
            check(fs.read(3, 0, expected.size()) == expected, "wrong split frame");
        }
        const images cold(copy, policy::drop_all);
        {
            session fs(cold.members(), "vol", cold.devices(), mode::writable);
            check(fs.read(3, 0, expected.size()) == expected, "lost wide frame on restart");
            fs.drain();
            for (unsigned i = 0; i < 64; ++i)
            {
                fs.append(3, byte_buffer(4096, 42));
            }
            const auto appended = fs.drain_step(64, true);
            check(appended.pages == 64 && !appended.carried, "charged an AVL path per append");
            fs.rename("19999", std::string(255, 'r'));
            fs.unlink("0");
            const auto ino = fs.create("new").ino;
            fs.write(ino, 0, patch);
            fs.drain();
        }
        fence::detach(cold.members(), "vol", cold.devices());
        stripe_array array(checkpoint_store::assemble(cold.members().metadata, false), cold.members().data);
        const shora_fs fs(array, "vol", shora_fs::mode::check);
        check(fs.read(3, 0, expected.size()) == expected && fs.list().size() == 20002, "large detach failed");
        check(fs.read(3, expected.size(), 256_KiB) == byte_buffer(256_KiB, 42), "lost appended suffix");
        check(
            fs.lookup(std::string(255, 'r')) && !fs.lookup("0")
                && fs.read(fs.lookup("new")->ino, 0, patch.size()) == patch,
            "lost changes above old ceiling"
        );
    }
}

// Separate publication could grow this tree to over 18,000 slots
// before the last write. One pack from the actual 8,000-slot base
// fits the whole group and leaves no suffix for explicit drain.
void shared_paths()
{
    const images disk(false, 8_MiB, 4096, {raid_layout::mirror, 2}, 4096, 1024, 4, 4_MiB, false, 64_KiB, 4000);
    session fs(disk.members(), "vol", disk.devices(), mode::writable);
    for (std::size_t i = 0; i < 26; ++i)
    {
        fs.write(3, i * 64_KiB, byte_buffer(64_KiB, 21));
    }
    const auto result = fs.drain();
    check(result.edits == 1 && !result.carried && result.pages == 416, "split affordable edit");
    check(fs.read(3, 0, 26 * 64_KiB) == byte_buffer(26 * 64_KiB, 21), "wrong shared paths");
}

// Simulate one reusable open and active slot, including a native tail.
// The soft target falls as data becomes live. The last zone never lends.
void serial_zones()
{
    v9_rig rig({raid_layout::mirror, 2}, 44, 64_MiB, {4096, 8, 8, 1, 2});
    {
        auto array = rig.create(40, 8192);
        array->create_volume("vol", 40);
        const shora_fs fs(*array, "vol", shora_fs::mode::format, 256, 3);
    }
    rig.restart();
    const zoned_file_set members{rig.metadata.devices, rig.devices};
    auto media = std::make_shared<v9_media>("log", 4096_MiB);
    const wl::devices logs{std::make_shared<v9_device>(media, rig.metadata.scheduler), nullptr};
    fence::bind(members, "vol", logs, fence::mode::single);
    const byte_buffer data(39 * 32_KiB, 17);
    {
        session fs(members, "vol", logs, mode::writable);
        check(fs.stats().free_frames == 510ULL * 1819, "small frame index on a 4 GiB log");
        check(fs.stats().free_pages == 36ULL * 8 && fs.usage().reserve == 4 * 32_KiB, "lost soft GC reserve");
        fs.create("serial");
        for (unsigned i = 0; i < 18; ++i)
        {
            fs.append(2, byte_buffer(64_KiB, 17));
        }
        fs.sync();
        check(!fs.stats().free_pages && fs.stats().reserved_pages == 36ULL * 8, "overcommitted GC space");
        fails(errc::no_space, [&] { fs.append(2, byte_buffer(1)); });
        check(fs.drain_step(1, true).pages == 1, "did not open partial stripe");
    }
    {
        session fs(members, "vol", logs, mode::writable);
        check(fs.stats().reserved_pages == 36ULL * 8 - 1, "lost promise after reopen");
        fs.drain();
        for (const std::size_t pages : {16U, 8U})
        {
            check(fs.stats().free_pages == pages, "wrong reserve after placement");
            fs.append(2, byte_buffer(pages * 4096, 17));
            fs.drain();
        }
        fails(errc::no_space, [&] { fs.write(2, 0, byte_buffer(4096)); });
        check(!fs.stats().free_pages && fs.read(2, 0, data.size()) == data, "serial placement failed");
    }
    fence::detach(members, "vol", logs);
    const auto array = rig.open(false);
    const auto zones = array->report_volume("vol");
    check(
        std::ranges::count(zones, zone_state::full, &stripe_zone_report::state) == 39
            && std::ranges::count(zones, zone_state::empty, &stripe_zone_report::state) == 1,
        "used evacuation zone"
    );
    const shora_fs fs(*array, "vol", shora_fs::mode::check);
    check(fs.read(2, 0, data.size()) == data, "wrong detached stream");
}

// Reservations belong to the array. Closing a zone on another
// volume returns an open slot but keeps its active and tail slots.
void foreign_zones(bool tails)
{
    const unsigned count = tails ? 1024 : 1;
    const auto zones = count + 5;
    v9_rig rig({raid_layout::mirror, 2}, zones + 4, 128_MiB, {4096, 8, 8, 1, tails ? 1030U : 2U});
    {
        auto array = rig.create(zones, 8192);
        array->create_volume("other", count);
        array->create_volume("vol", 5);
        for (unsigned i = 0; i < count; ++i)
        {
            array->append_volume("other", i, byte_buffer(4096, 19));
            array->manage_volume("other", i, zone_op::close);
        }
        array->checkpoint();
        const shora_fs fs(*array, "vol", shora_fs::mode::format, 32, 3);
    }
    rig.restart();
    const zoned_file_set members{rig.metadata.devices, rig.devices};
    const auto leg =
        std::make_shared<memory_device>(std::make_shared<media_image>("log", 256_KiB), rig.metadata.scheduler);
    const wl::devices logs{leg, nullptr};
    fence::bind(members, "vol", logs, fence::mode::single);
    {
        session fs(members, "vol", logs, mode::writable);
        check(!fs.stats().free_pages, "spent another volume's active or tail slot");
        fs.create("empty");
        fails(errc::no_space, [&] { fs.append(2, byte_buffer(1)); });
        check(fs.drain().edits == 1, "blocked a metadata edit");
    }
    fence::detach(members, "vol", logs);
}

void available_space()
{
    const images disk(false, 32_MiB, 262144, {raid_layout::mirror, 2}, 4096, 2200, 4, 0, false, 64_KiB);
    session fs(disk.members(), "vol", disk.devices(), mode::writable);
    auto available = [&]
    {
        const auto usage = fs.usage();
        return usage.capacity - usage.used - usage.reserve;
    };
    const auto start = available();
    check(start == 4ULL * 1024_MiB - 8192 && start == fs.stats().free_pages * 4096, "stranded empty zones");
    const auto ino = fs.create("new").ino;
    check(available() == start, "creation spent data pages");
    fs.write(ino, 0, byte_buffer(1, 4));
    check(available() == start - 4096, "charged a new page twice");
    fs.write(2, 4096, byte_buffer(1, 6));
    fs.write(2, 4096, byte_buffer(1, 7));
    check(available() == start - 8192, "wrong replacement charge");
    fs.sync();
    check(available() == start - 8192, "sync released append charge");
    fs.drain();
    check(available() == start - 4096, "retained replacement charge");
    fs.unlink("new");
    check(available() == start - 4096, "borrowed pending removal");
    fs.drain();
    check(available() == start, "failed to release removed data");

    // Exceed the old dirty index and reservation limits together.
    // Numerous short steps should still produce one sequential run.
    const auto file = fs.create("stream").ino;
    const auto slots = fs.stats().free_slots;
    for (unsigned i = 0; i < 100; ++i)
    {
        fs.append(file, byte_buffer(64_KiB, 17));
    }
    const byte_buffer expected(100 * 64_KiB, 17);
    fs.sync();
    check(fs.stats().reserved_pages == 1600 && available() == start - expected.size(), "large backlog");
    while (fs.stats().applied < fs.stats().visible)
    {
        check(fs.drain_step(64, true).edits == 1, "stalled stream");
        check(available() == start - expected.size(), "step charged pages twice");
    }
    check(fs.stats().free_slots + 12 >= slots, "one mapping per ticket");
    const images cold(disk, policy::drop_all);
    const session reopened(cold.members(), "vol", cold.devices(), mode::read_only);
    check(reopened.read(file, 0, expected.size()) == expected, "wrong sequential proofs");
}

// Install a random mixture of islands and cuts in a fragmented tree.
// Compare with the independent byte and allocation model at every site.
void range_cuts(bool mirror)
{
    const images seed(mirror, 768_KiB, 256, {raid_layout::mirror, 2}, 4096, 128);
    history expected(seed);
    auto& m = expected.cuts.front();
    {
        session fs(seed.members(), "vol", seed.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        std::mt19937 rng(7047); // NOLINT(bugprone-random-generator-seed) Reproducible cuts.
        auto write = [&](std::size_t pos)
        {
            const byte_buffer value(1 + rng() % 4096, static_cast<std::uint8_t>(rng()));
            fs.write(2, pos, value);
            m.write(2, pos, value);
        };
        for (std::size_t i = 0; i < 48; ++i)
        {
            write(i * 8192);
        }
        fs.drain();
        fs.punch_hole(2, 64_KiB, 128_KiB);
        std::ranges::fill(std::span(m.data.at(2)).subspan(64_KiB, 128_KiB), 0);
        std::erase_if(m.pages.at(2), [](auto n) { return n >= 16 && n < 48; });
        m.files.at(2).allocated = m.pages.at(2).size() * 4096;
        m.stamp(2, m.tick());
        for (unsigned i = 0; i < 12; ++i)
        {
            if (rng() % 4 == 0)
            {
                const auto length = 200_KiB + rng() % 100_KiB;
                fs.truncate(2, length);
                m.resize(2, length);
            }
            else
            {
                write(rng() % 310_KiB);
            }
        }
        fs.sync();
        m.verify(fs);
        expected.ack = m.lsn;
    }
    auto run = [](images& disk, history&)
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        check(fs.drain_step(64, true).edits == 1, "missing range installation");
    };
    images control(seed, policy::drop_all);
    run(control, expected);
    const auto events = control.rig.metadata.scheduler->events;
    std::cout << events << " range sites, " << events * 16 << " images\n";
    enumerate(
        seed,
        expected,
        events,
        run,
        [](images& disk, const history& want)
        {
            {
                session fs(disk.members(), "vol", disk.devices(), mode::writable);
                want.verify(fs);
                fs.drain();
                want.verify(fs);
            }
            fence::detach(disk.members(), "vol", disk.devices());
            ordinary(disk, want.cuts.front());
        }
    );
}

// One active zone. The first ticket leaves four of its six pages
// on the log. Recover on either side of its copy commit and of the
// second checkpoint, which must use the next zone.
void zone_cuts(bool mirror)
{
    const images seed(mirror, 256_KiB, 4, {raid_layout::mirror, 2}, 4096, 32, 2);
    history expected(seed);
    {
        auto& m = expected.cuts.front();
        session fs(seed.members(), "vol", seed.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        const byte_buffer value(24_KiB, 71);
        fs.write(2, 0, value);
        m.write(2, 0, value);
        fs.sync();
        expected.ack = m.lsn;
        auto copied = m;
        copied.lsn += 4;
        expected.cuts.push_back(copied);
    }
    auto run = [](images& disk, history& want)
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        const auto result = fs.drain();
        check(result.pages == 6 && result.carried == 4 && result.appends == 2, "wrong cross-zone drain");
        want.cuts.back().verify(fs);
    };
    images control(seed, policy::drop_all);
    run(control, expected);
    const auto events = control.rig.metadata.scheduler->events;
    std::cout << events << " zone sites, " << events * 16 << " images\n";
    enumerate(
        seed,
        expected,
        events,
        run,
        [](images& disk, const history& want)
        {
            {
                session fs(disk.members(), "vol", disk.devices(), mode::writable);
                want.verify(fs);
                fs.drain();
                want.cuts.back().verify(fs);
                check(fs.stats().free_pages == 8, "failed to recover zone charges");
            }
            fence::detach(disk.members(), "vol", disk.devices());
            ordinary(disk, want.cuts.back());
        }
    );
}

// Reproduce the stalled append after restart. The acknowledged prefix
// ends in a long run of creates. No placement can reach data yet.
void namespace_backlog()
{
    const images disk(false, 64_MiB, 512, {raid_layout::mirror, 2}, 4096, 2048);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        for (unsigned i = 1; i < 18000; ++i)
        {
            fs.create(std::to_string(i));
            if (i == 6144)
            {
                fs.drain();
            }
        }
        fs.write(2, 0, byte_buffer(4096, 77));
        fs.sync();
    }
    images cold(disk, policy::drop_all);
    constexpr auto length = 600 * 4_KiB;
    {
        session fs(cold.members(), "vol", cold.devices(), mode::writable);
        check(fs.needs_service() && fs.stats().applied == 6144, "did not work ahead after restart");
        std::mutex mutex;
        std::unique_lock guard(mutex);
        bool entered = false;
        auto& hook = cold.rig.metadata.simulated.front()->before_write;
        hook = [&]
        {
            if (std::exchange(entered, true))
            {
                return;
            }
            check(!guard.owns_lock(), "installer kept the request guard");
            std::async(
                std::launch::async,
                [&]
                {
                    const std::scoped_lock request(mutex);
                    for (unsigned i = 1; i < 600; ++i)
                    {
                        fs.write(2, i * 4_KiB, byte_buffer(4096, 77));
                    }
                    fs.sync();
                    check(fs.stats().applied == 6144 && fs.stats().reserved_pages == 600, "waited for metadata");
                }
            ).get();
        };
        const auto result = fs.background_step(guard);
        hook = {};
        check(entered && !result.pages && fs.stats().applied == 8192, "short namespace prefix");
    }
    {
        session fs(cold.members(), "vol", cold.devices(), mode::writable);
        fs.drain();
    }
    fence::detach(cold.members(), "vol", cold.devices());
    const auto array = cold.rig.open(false);
    const shora_fs fs(*array, "vol", shora_fs::mode::check);
    check(fs.list().size() == 18000 && fs.read(2, 0, length) == byte_buffer(length, 77), "lost mixed backlog");
}

// Hold two directory snapshots across namespace edits and physical
// retirement. Read the first one for the first time after draining.
void sparse_namespace()
{
    const images disk(false, 4_MiB, 512, {raid_layout::mirror, 2}, 4096, 512, 4, 0, false, 0, 300);
    session fs(disk.members(), "vol", disk.devices(), mode::writable);
    const auto original = fs.list();
    const auto read = [&](std::uint64_t handle, const std::vector<file>& expected)
    {
        std::vector<shora_fs::directory_entry> out;
        fs.read_directory(1, handle, 0, out);
        check(out.size() == 64 && out[0].name == "." && out[1].name == "..", "bad directory header");
        for (std::size_t offset = 0; offset < expected.size(); offset += 23)
        {
            fs.read_directory(1, handle, offset + 2, out);
            check(out.size() == std::min<std::size_t>(64, expected.size() - offset), "short page");
            for (std::size_t i = 0; i < out.size(); ++i)
            {
                const auto& f = expected[offset + i];
                check(out[i].name == f.name && out[i].ino == f.ino && out[i].directory == f.directory, "stale cookie");
            }
        }
        fs.read_directory(1, handle, expected.size() + 2, out);
        check(out.empty(), "extra directory entries");
        fs.read_directory(1, handle, 65, out);
        check(out.front().name == expected[63].name, "backward directory seek");
        fs.close_directory(1, handle);
    };
    fs.open_directory(1, 3);
    check(!fs.stats().overlay_inodes, "open copied clean namespace");
    fs.rename("29", "20");
    fs.unlink("123");
    fs.mkdir("21a");
    fs.open_directory(1, 4);
    const auto middle = fs.list();
    fs.exchange(2, fs.lookup("1")->ino);
    fs.create("123");
    fs.rmdir("21a");
    fs.sync();
    std::mutex mutex;
    std::unique_lock lock(mutex);
    check(fs.background_step(lock, 1, true).edits == 1, "missing namespace edit");
    fs.rename("base", "new");
    fs.drain();
    read(3, original);
    read(4, middle);
    check(!fs.stats().overlay_inodes && fs.list().size() == 300, "clean name leaked");
    check(fs.usage().files - fs.usage().free_files == 301, "wrong visible inode count");
}

// Hide a long base prefix, then insert a new prefix in reverse order
// while an old handle still sees only the suffix.
void directory_work()
{
    constexpr unsigned count = 1536;
    const images disk(false, 32_MiB, 2048, {raid_layout::mirror, 2}, 4096, 1024, 4, 0, false, 0, count);
    session fs(disk.members(), "vol", disk.devices(), mode::writable);
    for (unsigned i = 0; i < count; ++i)
    {
        fs.unlink(std::to_string(i));
    }
    const auto before = fs.stats();
    check(fs.list().size() == 1 && !fs.directory_empty(1), "wrong surviving child");
    check(fs.stats().directory_visits - before.directory_visits == 2, "walked deleted names");
    fs.open_directory(1, 7);
    for (unsigned i = count; i; --i)
    {
        fs.create(std::to_string(i + 10000));
    }
    fs.rename("base", "z");
    fs.create("base");
    fs.mkdir("y");
    fs.open_directory(1, 8);
    std::vector<shora_fs::directory_entry> out;
    const auto old = [&]
    {
        const auto start = fs.stats().directory_visits;
        fs.read_directory(1, 7, 0, out);
        check(out.size() == 3 && out[2].ino == 2 && out[2].name == "base", "lost saved successor");
        check(fs.stats().directory_visits - start <= 2, "walked a gap in an old view");
    };
    old();
    const auto eof = fs.stats().directory_visits;
    fs.read_directory(1, 7, 3, out);
    check(out.empty() && fs.stats().directory_visits == eof, "walked the saved suffix at EOF");
    auto visits = fs.stats().directory_visits;
    std::size_t pos = 0;
    do
    {
        fs.read_directory(1, 8, pos, out);
        pos += out.size();
        const auto current = fs.stats().directory_visits;
        check(current - visits <= 64, "rescanned an earlier directory block");
        visits = current;
    } while (!out.empty());
    check(pos == count + 5, "short paged listing");
    check(visits - eof == count + 3, "walked the final page twice");
    const auto start = fs.stats();
    check(fs.lookup("base")->ino != 2 && fs.stat(2)->name == "z", "wrong replacement");
    fs.rename("z", "target");
    fs.unlink("target");
    check(fs.stats().directory_visits == start.directory_visits, "point operation enumerated siblings");
    std::mutex mutex;
    std::unique_lock lock(mutex);
    unsigned slices = 0;
    const auto step = fs.background_step(
        lock,
        64,
        true,
        [&]
        {
            const std::scoped_lock request(mutex);
            ++slices;
            old();
        }
    );
    check(step.edits && slices >= 2 * (count / 128) - 1, "unsliced namespace retirement");
    fs.drain();
    old();
    const auto end = fs.stats().directory_visits;
    fs.read_directory(1, 8, pos, out);
    check(out.empty() && fs.stats().directory_visits == end, "lost EOF across a namespace change");
    fs.read_directory(1, 8, pos - 1, out);
    check(out.size() == 1 && out.front().name == "z" && out.front().ino == 2, "stale last cookie");
    fs.close_directory(1, 7);
    fs.close_directory(1, 8);
}

// One unlink must not retire a large file synchronously. Repeat with
// rename over a victim halfway through removing the installed pages.
void removal_work()
{
    const images disk(false, 16_MiB, 2048, {raid_layout::mirror, 2}, 4096, 1024);
    session fs(disk.members(), "vol", disk.devices(), mode::writable);
    const auto populate = [&]
    {
        const auto ino = fs.create("victim").ino;
        for (unsigned i = 0; i < 32; ++i)
        {
            fs.write(ino, i * 64_KiB, byte_buffer(64_KiB, 11));
        }
        fs.write(ino, 0, byte_buffer(4_KiB, 22));
        check(fs.stats().reserved_copies == 32 * 15 - 1 && fs.stats().retained_bytes == 4_KiB, "bad victim charges");
        return ino;
    };
    const auto gone = [&](std::uint64_t ino)
    {
        const auto s = fs.stats();
        check(!fs.stat(ino) && !s.dirty_bytes && !s.retained_bytes && !s.reserved_copies, "dead page visible");
    };
    auto victim = populate();
    fs.unlink("victim");
    gone(victim);
    check(!fs.stats().removal_visits, "unlink walked the victim");
    fs.sync();
    check_credits(disk, fs);
    std::mutex mutex;
    std::unique_lock lock(mutex);
    std::uint64_t visits = 0;
    auto progress = [&]
    {
        const auto current = fs.stats().removal_visits;
        check(current - visits <= 128, "unbounded removal slice");
        visits = current;
        gone(victim);
    };
    const auto first = fs.background_step(
        lock,
        512,
        true,
        [&]
        {
            const std::scoped_lock request(mutex);
            progress();
        }
    );
    progress();
    check(first.edits && !first.pages && visits == 512, "installed a dead page");
    const auto winner = fs.create("winner").ino;
    victim = populate();
    std::uint64_t pending = 0;
    const auto second = fs.background_step(
        lock,
        512,
        true,
        [&]
        {
            const std::scoped_lock request(mutex);
            if (fs.stat(victim))
            {
                pending = fs.stats().dirty_bytes / 4_KiB;
                fs.rename("winner", "victim");
                check(fs.stats().removal_visits == visits, "rename walked its victim");
            }
            progress();
        }
    );
    progress();
    check(
        second.pages > 128 && pending > 128 && visits == 512 + pending && fs.lookup("victim")->ino == winner,
        "wrong racing retirement"
    );
    fs.sync();
    check_credits(disk, fs);
    fs.drain();
    check(!fs.stats().reserved_pages && fs.lookup("victim")->ino == winner, "lost replacement");
}

void physical_claims()
{
    constexpr auto span = 128_MiB / 4_KiB;
    constexpr auto high = 1ULL << 32;
    detail::extent_ownership claims;
    claims.claim(high + span - 1, 3);
    claims.claim(high + span - 3, 2);
    claims.claim(high + span + 2, 3);
    check(!claims.bitmap_bytes(), "adjacent runs needed bitmaps");
    rejects([&] { claims.claim(high + span - 4, 2); });
    rejects([&] { claims.claim(high + span + 4, 1); });
    claims.claim(high, 1);
    claims.claim(high + span + 63, 2);
    check(claims.bitmap_bytes() == 8_KiB, "missing exact ownership after gaps");
    rejects([&] { claims.claim(high + span - 1, 1); });
    rejects([&] { claims.claim(high + span + 64, 1); });
    claims.claim(high + 1, span - 4);
    check(claims.bitmap_bytes() == 4_KiB, "full region kept its bitmap");
    rejects([&] { claims.claim(high + span / 2, 1); });

    // Compare shuffled page runs against a dense oracle. Include
    // overlaps at both ends and runs spanning two regions.
    std::mt19937 rng(4721); // NOLINT(bugprone-random-generator-seed) Reproducible claims.
    for (unsigned trial = 0; trial < 100; ++trial)
    {
        detail::extent_ownership actual;
        std::vector<bool> used(3 * span);
        for (;;)
        {
            const std::size_t size = rng() % 256 + 1;
            const std::size_t first = rng() % (used.size() - size);
            const auto start = used.begin() + first;
            if (std::find(start, start + size, true) != start + size)
            {
                rejects([&] { actual.claim(first, size); });
                break;
            }
            actual.claim(first, size);
            std::fill_n(start, size, true);
        }
    }
}

void sparse_allocation()
{
    images disk(false, 16_MiB, 4096, {raid_layout::mirror, 2}, 4096, 1024);
    constexpr auto page = 4_KiB;
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        fs.create("islands");
        for (unsigned i = 0; i < 512; ++i)
        {
            fs.write(3, i * page * 2, byte_buffer(page, 7));
        }
        fs.drain();
    }
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        check(fs.stat(3)->allocated == 512 * page && !fs.stats().overlay_inodes, "bad sparse open");
        const auto& open = fs.open_tree_stats();
        check(open.nodes_read == 513 && !open.overlap_bitmap_bytes, "extra walk or bitmap for adjacent mappings");
        fs.write(3, page, byte_buffer(page, 2));
        fs.sync();
        std::mutex mutex;
        std::unique_lock lock(mutex);
        check(fs.background_step(lock, 1, true).pages == 1, "missing island");
        fs.punch_hole(3, 64 * page, 896 * page);
        check(fs.stat(3)->allocated == 65 * page && fs.stats().range_nodes <= 24, "punch scanned sparse tree");
        fs.drain();
        fs.zero_range(3, 32 * page, 64 * page, true);
        check(fs.stat(3)->allocated == 113 * page, "bad native range");
        const auto before = fs.stats().range_nodes;
        fs.truncate(3, 80 * page);
        check(fs.stat(3)->allocated == 65 * page && fs.stats().range_nodes - before <= 12, "extra truncate path");
        // The dirty EOF now hides 48 pages from the original tree.
        fs.truncate(3, 96 * page);
        fs.truncate(3, 79 * page);
        check(fs.stat(3)->allocated == 64 * page, "counted the clipped tail twice");
        fs.write(3, 79 * page, byte_buffer(page));
        fs.sync();
    }
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        check(fs.stat(3)->allocated == 65 * page, "logged counts changed on replay");
        fs.drain();
    }
    fence::detach(disk.members(), "vol", disk.devices());
    const auto array = disk.rig.open(false);
    const shora_fs fs(*array, "vol", shora_fs::mode::check);
    check(fs.stat(3)->allocated == 65 * page, "detached allocation disagrees");
}

void step_namespace()
{
    images disk(false, 96_MiB, 256, {raid_layout::mirror, 2}, 4096, 2200);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        // Two thousand 255-byte names cost five more slots each. The
        // 16,000-frame group then exceeds the 65,536-key limit by itself.
        const auto limit = 1 + (fs.stats().free_slots - 10000) / 2;
        check(limit == 21399, "logged mount lost ordinary slots");
        std::uint64_t files = 1;
        for (const auto target : std::array<std::uint64_t, 4>{100, 1000, 17000, limit})
        {
            while (files < target)
            {
                auto name = std::to_string(++files);
                if (files > 15000 && files <= 17000)
                {
                    name.resize(255, 'x');
                }
                fs.create(name);
            }
            const auto result = fs.drain();
            check(target != 17000 || result.edits > 1, "oversized group did not split");
            if (target == limit)
            {
                fails(errc::no_space, [&] { fs.create("overflow"); });
            }
            // Metadata-only frames fit even at the slot ceiling. Cut just
            // before a change to a different file, then consume the suffix.
            for (unsigned i = 0; i < 128; ++i)
            {
                fs.set_attributes(2, {});
            }
            fs.set_attributes(3, {});
            const auto first = fs.drain_step(1, true);
            check(first.edits && first.rewound == 1 && first.rebased == 1, "step visited unrelated inodes");
            check(fs.stats().overlay_inodes == 1, "step kept clean shadows");
            check_credits(disk, fs);
            const auto last = fs.drain_step(1, true);
            check(!fs.stats().overlay_inodes, "step retained namespace");
            check(last.edits && last.rewound == 1 && last.rebased == 1, "step retained historical touches");
            check(fs.list().size() == files && fs.stats().applied == fs.stats().visible, "lost untouched names");
            std::cout << files << " files, rewind/rebase " << first.rewound << '/' << first.rebased << " then "
                      << last.rewound << '/' << last.rebased << '\n';
        }
    }
    fence::detach(disk.members(), "vol", disk.devices());
    const auto array = disk.rig.open(false);
    const shora_fs ordinary_fs(*array, "vol", shora_fs::mode::check);
    check(ordinary_fs.list().size() == 21399 && !ordinary_fs.stats().free_files, "wrong detached slot count");
}

// A synced page, then one buffered group across both segment and
// transfer boundaries. Check every persistence site through release.
void buffered_cuts()
{
    const images disk(true, 2_MiB, 256, {raid_layout::mirror, 2}, 4096, 256, 4, 0, false, 16_KiB);
    history start(disk);
    auto& first = start.cuts.front();
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + first.lsn; });
        const byte_buffer data(4096, 77);
        fs.write(2, 0, data);
        first.write(2, 0, data);
        fs.sync();
    }
    start.ack = first.lsn;
    auto run = [](images& live, history& want)
    {
        auto m = want.cuts.front();
        session fs(live.members(), "vol", live.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        for (unsigned i = 1; i < 160; ++i)
        {
            const byte_buffer data(4096, static_cast<std::uint8_t>(i));
            fs.write(2, i * 4_KiB, data);
            m.write(2, i * 4_KiB, data);
        }
        want.cuts.push_back(m);
        fs.sync();
        want.ack = m.lsn;
        std::mutex mutex;
        std::unique_lock guard(mutex);
        const auto step = fs.background_step(guard, 256, true);
        check(step.pages == 160 && step.appends == 1 && !step.carried, "split adjacent buffered writes");
        check(fs.stats().applied == m.lsn, "short buffered retirement");
        m.verify(fs);
    };
    images control(disk, policy::drop_all);
    auto reference = start;
    run(control, reference);
    const auto& trace = control.rig.metadata.scheduler->trace;
    const auto bodies = std::ranges::count_if(trace, [](const auto& e) { return e.starts_with("log-0:write:"); });
    check(bodies <= 13, "one body write per frame");
    std::cout << bodies << " buffered body writes per leg, " << trace.size() << " sites, " << trace.size() * 16
              << " images\n";
    enumerate(
        disk,
        start,
        trace.size(),
        run,
        [](images& cold, const history& want)
        {
            for (unsigned lost = 0; lost < 3; ++lost)
            {
                auto logs = cold.devices();
                std::optional<std::uint64_t> bytes;
                if (lost)
                {
                    bytes = logs[lost - 1]->size();
                    logs[lost - 1].reset();
                }
                const session fs(cold.members(), "vol", logs, mode::read_only, bytes);
                want.verify(fs);
            }
        },
        8 * (4_KiB + wl::sector_bytes) + 511 // Tear inside the ninth frame of a joined body.
    );
}

void retained_writes()
{
    const images disk(true, 8_MiB, 512, {raid_layout::mirror, 2}, 4096, 256);
    session fs(disk.members(), "vol", disk.devices(), mode::writable);
    for (unsigned i = 0; i < 64; ++i)
    {
        fs.write(2, i * 4_KiB, byte_buffer(4096, 11));
        fs.write(2, i * 4_KiB, byte_buffer(4096, 12));
    }
    check(fs.stats().retained_bytes == 64 * 4_KiB && !fs.needs_service(), "hot pages requested an idle turn");
    fs.sync();
    check(!fs.drain_step().edits, "early hot placement");
}

// Cross the batch threshold with a hot predecessor. A later file edit
// and a replacement belong to the suffix, even though both are visible.
void batch_cuts(bool mirror)
{
    const images disk(mirror, 2_MiB, 256, {raid_layout::mirror, 2}, 4096, 256);
    history start(disk);
    auto& m = start.cuts.front();
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        fs.mkdir("d");
        m.add("d", 1, true, {0, 0, 0700});
        fs.create("source");
        m.add("source", 1, false, {0, 0, 0600});
        fs.create("victim", 3);
        m.add("victim", 3, false, {0, 0, 0600});
        for (unsigned i = 0; i < 2; ++i)
        {
            fs.write(2, 0, byte_buffer(1, 55));
            m.write(2, 0, {55});
        }
        for (unsigned i = 0; i < 64; ++i)
        {
            const byte_buffer data(4096, static_cast<std::uint8_t>(i));
            fs.write(4, i * 4_KiB, data);
            m.write(4, i * 4_KiB, data);
            if (i == 62)
            {
                check(!fs.drain_step().edits, "short batch paid for a checkpoint");
                check_credits(disk, fs);
            }
        }
        fs.write(2, 8192, byte_buffer(1, 71));
        m.write(2, 8192, {71});
        fs.rename("source", "victim", 1, 3);
        m.move(4, 3, "victim");
        fs.create("source");
        m.add("source", 1, false, {0, 0, 0600});
        fs.sync();
    }
    start.ack = m.lsn;
    auto copy = m;
    ++copy.lsn;
    start.cuts.push_back(copy);
    auto run = [](images& live, history& want)
    {
        session fs(live.members(), "vol", live.devices(), mode::writable, {}, [] { return 1000; });
        const auto step = fs.drain_step();
        check(step.pages == 64 && step.carried == 1 && fs.stats().applied == want.ack - 3, "wrong cold batch");
        want.cuts.back().verify(fs);
        check_credits(live, fs);
    };
    images control(disk, policy::drop_all);
    run(control, start);
    const auto events = control.rig.metadata.scheduler->events;
    std::cout << events << " batch sites, " << events * 16 << " images\n";
    enumerate(
        disk,
        start,
        events,
        run,
        [](images& cold, const history& want)
        {
            auto final = want.cuts.front();
            {
                session fs(cold.members(), "vol", cold.devices(), mode::writable);
                want.verify(fs);
                final.lsn = fs.stats().committed;
                fs.drain();
                final.verify(fs);
            }
            fence::detach(cold.members(), "vol", cold.devices());
            ordinary(cold, final);
        }
    );
}

// The tiny rings in random_steps force pressure first. Give a random
// stream room to cross the cold target and compare every selected cut.
void random_batches()
{
    const images disk(true, 4_MiB, 512, {raid_layout::mirror, 2}, 4096, 512);
    model m(disk);
    std::mt19937 rng(47); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
    unsigned batches = 0;
    unsigned waits = 0;
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        for (unsigned i = 0; i < 600; ++i)
        {
            const auto offset = rng() % 256 * 4096;
            const byte_buffer value(1 + rng() % 4096, static_cast<std::uint8_t>(i));
            fs.write(2, offset, value);
            m.write(2, offset, value);
            if (i % 20 == 19)
            {
                const auto step = fs.drain_step();
                m.lsn += step.carried;
                batches += step.pages == 64;
                waits += !step.edits;
                m.verify(fs);
                check_credits(disk, fs);
            }
        }
        check(batches && waits, "random stream missed cold batching");
        fs.drain();
        m.verify(fs);
    }
    fence::detach(disk.members(), "vol", disk.devices());
    ordinary(disk, m);
}

// Independently timestamp user requests. Internal copies advance the
// media sequence, but must not change any visible byte or timestamp.
void random_steps(bool mirror)
{
    const images disk(mirror, 128_KiB, 256, {raid_layout::mirror, 2}, 4096, 96);
    model m(disk);
    std::mt19937 rng(47); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
    unsigned refused = 0;
    std::uint64_t carried = 0;
    for (unsigned lap = 0; lap < 32; ++lap)
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        m.verify(fs);
        auto step = [&](bool force)
        {
            const auto budget = 1 + rng() % 3;
            const auto previous = fs.stats();
            const auto result = fs.drain_step(budget, force);
            check(
                result.edits <= 1 && result.appends <= 1 && result.pages <= budget && result.carried <= 16,
                "step exceeded budget"
            );
            check(
                !force || previous.applied == previous.visible || fs.stats().applied > previous.applied,
                "forced turn stalled"
            );
            m.lsn += result.carried;
            carried += result.carried;
            m.verify(fs);
            check_credits(disk, fs);
        };
        for (unsigned i = 0; i < 16; ++i)
        {
            const auto op = rng() % 9;
            const auto file = fs.lookup("temp");
            const auto ino = file && rng() % 2 ? file->ino : 2;
            const auto at = rng() % 18000;
            const byte_buffer value(1 + rng() % 6000, static_cast<std::uint8_t>(i + lap));
            auto request = [&]
            {
                if (op < 4)
                {
                    fs.write(ino, at, value);
                    m.write(ino, at, value);
                }
                else if (op == 4)
                {
                    check(fs.append(ino, value) == m.files.at(ino).size, "wrong append after step");
                    m.write(ino, m.data.at(ino).size(), value);
                }
                else if (op < 7)
                {
                    const auto size = m.files.at(ino).size == at ? at + 1 : at;
                    fs.truncate(ino, size);
                    m.resize(ino, size);
                }
                else if (!file)
                {
                    fs.create("temp");
                    m.add("temp", 1, false, {0, 0, 0600});
                }
                else if (op == 7)
                {
                    fs.unlink("temp");
                    m.remove(file->ino);
                }
                else
                {
                    fs.rename("temp", "victim");
                    m.move(file->ino, 1, "victim");
                }
            };
            for (unsigned retry = 0;; ++retry)
            {
                try
                {
                    request();
                    break;
                }
                catch (const error& e)
                {
                    if (e.code != errc::no_space || retry > 32)
                    {
                        throw;
                    }
                    ++refused;
                    m.verify(fs);
                    step(true);
                }
            }
            m.verify(fs);
            if (rng() % 4 == 0)
            {
                step(false);
            }
        }
        fs.sync();
    }
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        m.verify(fs);
        fs.drain();
        m.verify(fs);
    }
    const auto head = wl::inspect(disk.binding, disk.devices()).selected;
    const auto wraps = head.committed.end / (disk.binding.segments * disk.binding.segment_bytes);
    check(refused && carried && wraps > 20, "short randomized step trace");
    std::cout << disk.binding.legs << " legs, " << wraps << " laps, " << refused << " refusals, " << carried
              << " copies\n";
    fence::detach(disk.members(), "vol", disk.devices());
    ordinary(disk, m);
}

void partial_stripes()
{
    const images disk(false, 192_KiB, 128, {raid_layout::raid5, 4}, 512, 32, 2, 0, false, 2048);
    model m(disk);
    {
        std::int64_t delay = 0;
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn + delay; });
        // The initial file occupies two pages. Three pages fill two
        // physical stripes. Start the next stripe on a forced turn.
        for (unsigned i = 0; i < 4; ++i)
        {
            const byte_buffer value(4096, static_cast<std::uint8_t>(i + 1));
            fs.write(2, i * 8_KiB, value);
            m.write(2, i * 8_KiB, value);
            constexpr std::array<unsigned, 4> expected{1, 1, 0, 2};
            delay = i == 0 || i == 3 ? 30'000'000'000 : 0;
            check(fs.drain_step(2, i == 1).pages == expected[i], "misaligned stripe budget");
            delay = 0;
            m.verify(fs);
        }
    }
    fence::detach(disk.members(), "vol", disk.devices());
    ordinary(disk, m);
}

// One cold page, then more hot pages than can be copied in one
// turn. The cold suffix meets the batch target but the prefix cannot
// complete a stripe until the first page ages out.
void service_work()
{
    v9_rig rig({raid_layout::raid10, 4}, 134);
    {
        auto array = rig.create(130);
        array->create_volume("vol", 130);
        shora_fs fs(*array, "vol", shora_fs::mode::format, 65536, 3);
        fs.create("base");
        fs.sync();
        array->checkpoint();
    }
    rig.restart();
    const zoned_file_set members{rig.metadata.devices, rig.devices};
    const auto log = std::make_shared<v9_device>(std::make_shared<v9_media>("log", 4_GiB), rig.metadata.scheduler);
    const wl::devices logs{log, nullptr};
    fence::bind(members, "vol", logs, fence::mode::single);
    std::int64_t now = 0;
    session fs(members, "vol", logs, mode::writable, {}, [&] { return now; });
    std::mutex mutex;
    std::unique_lock guard(mutex);
    auto step = [&] { return fs.background_step(guard, fs.background_budget()); };
    const byte_buffer data(4_KiB, 42);
    fs.write(2, 0, data);
    const auto start = rig.metadata.scheduler->events;
    check(fs.service_delay_ms() == 29000 && !step().edits, "early cold turn");
    check(!fs.stats().committed && rig.metadata.scheduler->events == start, "idle worker committed a write");
    check(!fs.stats().selection_scans, "idle worker scanned the log");
    for (unsigned i = 1; i <= 17; ++i)
    {
        fs.write(2, i * 4_KiB, data);
        fs.write(2, i * 4_KiB, data);
    }
    unsigned cold = 1;
    for (auto count : {100U, 10000U, 100000U})
    {
        while (cold < count)
        {
            fs.write(2, (17 + cold) * 4_KiB, data);
            ++cold;
        }
        now += 20'000'000;
        const auto before = fs.stats();
        check(before.dirty_bytes - before.retained_bytes == count * 4_KiB, "wrong cold backlog");
        check(fs.needs_service() && !step().edits, "missed unfunded prefix");
        const auto blocked = fs.stats();
        check(blocked.committed == before.committed, "empty selection committed the suffix");
        check(
            blocked.selection_scans == before.selection_scans + 1
                && blocked.selection_records - before.selection_records <= 8193,
            "rescanned trial prefix"
        );
        for (unsigned i = 0; i < 1000; ++i)
        {
            check(fs.lookup("base")->ino == 2 && !fs.needs_service(), "lookup requested another scan");
        }
        check(
            !step().edits && fs.stats().selection_records == blocked.selection_records
                && fs.stats().selection_scans == blocked.selection_scans,
            "unchanged prefix scanned again"
        );
    }
    now = 29'500'000'000;
    const auto before = fs.stats();
    check(fs.needs_service() && !step().edits && fs.stats().committed == before.visible, "missed pending group");
    check(fs.stats().selection_scans == before.selection_scans, "commit scanned blocked prefix");
    now = 29'999'000'000;
    check(fs.service_delay_ms() == 1, "missed first placement deadline");
    now += 1'000'000;
    check(fs.needs_service() && step().pages && fs.stats().applied, "expired prefix did not leave");
}

// Isolate the high watermark for each short resource. With a roomy
// ring and arena the same request rate should hit the age limit first.
void batch_triggers()
{
    auto run = [](std::size_t bytes, std::uint64_t capacity, std::uint32_t arena)
    {
        const auto mapped = arena == 32 ? 256_KiB : 0;
        const images disk(false, bytes, capacity, {raid_layout::mirror, 2}, 4096, arena, 4, mapped);
        std::int64_t now = 0;
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return now; });
        const auto start = fs.stats();
        const auto ring = disk.binding.segment_bytes * disk.binding.segments;
        for (unsigned count = 1; count <= 30; ++count)
        {
            fs.write(mapped ? 3 : 2, count * 8_KiB, byte_buffer(4096, 42));
            fs.sync();
            const auto head = wl::inspect(disk.binding, disk.devices()).selected;
            const bool high = count * 100ULL >= 70 * start.free_pages
                              || (start.free_slots - fs.stats().free_slots) * 100 >= 70 * start.free_slots
                              || head.committed.end * 100 >= 70 * ring;
            check(!high || fs.needs_service(), "worker missed high watermark");
            const auto step = fs.drain_step();
            if (high)
            {
                check(
                    count < 30 && step.pages == std::min<std::uint64_t>(count, capacity - 2),
                    "ignored early pressure"
                );
                check_credits(disk, fs);
                return count;
            }
            check(!step.edits, "premature short batch");
            now += 1'000'000'000;
        }
        check(fs.drain_step().pages == 30, "cold timeout failed to batch");
        check_credits(disk, fs);
        return 30U;
    };
    check(run(128_KiB, 512, 256) < 30, "missing ring pressure");
    check(run(4_MiB, 8, 256) < 30, "missing page pressure");
    check(run(4_MiB, 512, 32) < 30, "missing slot pressure");
    check(run(4_MiB, 512, 256) == 30, "missing age trigger");

    const images disk(false, 4_MiB, 512, {raid_layout::mirror, 2}, 4096, 256);
    std::int64_t stamp = 0;
    session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return stamp; });
    std::mutex mutex;
    std::unique_lock guard(mutex);
    fs.create("name");
    check(fs.service_delay_ms() == 10 && !fs.background_step(guard).edits, "early namespace turn");
    stamp = 10'000'000;
    check(fs.needs_service() && fs.background_step(guard).edits, "missed namespace deadline");
    check(fs.stats().committed == fs.stats().visible, "namespace group still volatile");

    // FORGET may arrive after the unlink has already been installed.
    // The internal removal starts a new group just like a named removal.
    const auto ino = fs.create("held").ino;
    fs.unlink("held", session::root, true);
    // The hook below takes these locks in the other order.
    guard.unlock();
    fs.drain();
    guard.lock();
    stamp += 60'000'000'000;
    fs.reclaim(ino);
    check(!fs.stat(ino) && fs.service_delay_ms() == 10, "reclaim started an expired group");
    check(!fs.background_step(guard).edits && fs.stats().committed < fs.stats().visible, "early reclaim commit");
    fs.create("next");
    fs.sync();
    check(fs.stats().committed == fs.stats().visible, "sync missed a reclaim group");

    // The name arriving during member I/O belongs to the next group.
    bool arrived = false;
    auto& hook = disk.rig.metadata.simulated.front()->before_write;
    hook = [&]
    {
        if (!std::exchange(arrived, true))
        {
            check(!guard.owns_lock(), "installer kept the request guard");
            const std::scoped_lock request(mutex);
            fs.create("suffix");
        }
    };
    stamp += 10'000'000;
    check(fs.background_step(guard).edits && arrived, "missed reclaim deadline");
    hook = {};
    check(fs.service_delay_ms() == 10, "name inherited an expired deadline");
    stamp += 10'000'000;
    check(fs.background_step(guard).edits && !fs.needs_service(), "missed suffix deadline");

    // Heat may delay placement, never the first unsynced frame. Keep
    // rewriting the page until one millisecond before the group expires.
    const auto before = fs.stats();
    const auto deadline = stamp + 29'000'000'000;
    const byte_buffer data(4_KiB, 37);
    for (; stamp < deadline; stamp += 5'000'000'000)
    {
        fs.write(2, 0, data);
    }
    stamp = deadline - 1'000'000;
    fs.write(2, 0, data);
    check(fs.service_delay_ms() == 1 && !fs.background_step(guard).edits, "hot group deadline moved");
    check(fs.stats().committed == before.committed, "early hot commit");
    stamp = deadline;
    check(fs.needs_service() && !fs.background_step(guard).edits, "hot expiry forced placement");
    const auto after = fs.stats();
    check(after.committed == after.visible && after.applied == before.applied, "missed hot group commit");
    check(after.selection_scans == before.selection_scans && !fs.needs_service(), "scanned hot prefix on expiry");
}

void step_age()
{
    const images disk(true, 256_KiB);
    std::int64_t now = 0;
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return now; });
        fails(errc::invalid, [&] { fs.drain_step(0); });
        fs.write(2, 0, byte_buffer(4096, 12));
        now = 1000000000;
        fs.write(2, 2, byte_buffer(1, 18));
        check(!fs.drain_step(1).edits, "early hot placement");
        fs.write(2, 20_KiB, byte_buffer(1, 9));
        now = 30'999'999'999;
        check(!fs.drain_step(1).edits, "one stripe triggered a checkpoint");
        ++now;
        const auto result = fs.drain_step(1);
        check(result.pages == 1 && result.carried == 1 && fs.stats().applied == 3, "failed cold selection");
    }
    wl::inspect(
        disk.binding,
        disk.devices(),
        {},
        [&](const auto& point, auto type, auto frame)
        {
            check(type == wl::operation::carry && point.lsn == 4 && frame.size() == 2, "wrong carry record");
            const auto& p = frame.back();
            check(!p.offset && p.user_lsn == 2 && !p.dirty_since && p.bytes[2] == 18, "refreshed or stale copy");
        }
    );
    rejects([&] { fence::detach(disk.members(), "vol", disk.devices()); });
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return now; });
        now = 60999999999;
        check(!fs.drain_step(1).edits, "copy lost heat across restart");
        now += 1;
        check(fs.drain_step(1).pages == 1, "idle deadline moved");
        for (unsigned i = 0; i <= 180; ++i)
        {
            now += 10000000000;
            fs.write(2, 0, byte_buffer(1, 55));
            if (i % 5 == 2)
            {
                fs.write(2, 20_KiB, byte_buffer(1, 44));
            }
            if (i && i % 5 == 0)
            {
                const auto result = fs.drain_step(2);
                check(result.pages == (i == 180 ? 2U : 1U), "wrong first-dirty deadline");
            }
        }
        check(fs.stats().applied == fs.stats().visible, "hot page never expired");
        fs.write(2, 0, byte_buffer(1, 56));
        now += 1000000000;
        fs.write(2, 0, byte_buffer(1, 57));
        check(!fs.drain_step(1).edits, "early placement before the clock moved");
        now -= 500000000;
        check(fs.drain_step(1).pages == 1, "kept a page whose age is unknown");
    }
    fence::detach(disk.members(), "vol", disk.devices());
}

// A later partial update depends on a skipped page. Its old HDD
// mapping is a hole. Also cut between a dirty shrink and regrowth.
void covered_page()
{
    const images disk(false, 512_KiB);
    model m(disk);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        for (auto offset : {0U, 12288U, 16384U})
        {
            const byte_buffer data(4096, 81);
            fs.write(2, offset, data);
            m.write(2, offset, data);
        }
        fs.write(2, 5, byte_buffer(1, 19));
        m.write(2, 5, {19});
        const auto first = fs.drain_step(1, true);
        check(first.pages == 1 && fs.stats().applied == 2, "did not skip superseded source");
        m.verify(fs);
    }
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        m.verify(fs);
        fs.truncate(2, 808);
        m.resize(2, 808);
        fs.truncate(2, 8192);
        m.resize(2, 8192);
        fs.write(2, 4102, byte_buffer(1, 94));
        m.write(2, 4102, {94});
        const auto step = fs.drain_step(1, true);
        check(step.pages == 1 && !step.carried && fs.stats().applied == 6, "wrong partial prefix");
        m.verify(fs);
    }
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        m.verify(fs);
        fs.drain();
    }
    fence::detach(disk.members(), "vol", disk.devices());
    ordinary(disk, m);
}

// A single hot key fills the frame index without consuming HDD space.
// Count the actual log reads separately from the write/flush trace.
void backlog_step()
{
    images disk(false, 80_MiB + 8192);
    const auto& source = disk.logs.front();
    auto media = std::make_shared<v9_media>(source->identity(), source->size());
    media->overwrite(0, source->read(0, 8192));
    const auto log = std::make_shared<v9_device>(media, disk.rig.metadata.scheduler);
    const wl::devices logs{log, nullptr};
    std::uint64_t last = 0;
    {
        session fs(disk.members(), "vol", logs, mode::writable);
        for (unsigned i = 0; i < 16384; ++i)
        {
            fs.write(2, 0, byte_buffer(4096, static_cast<std::uint8_t>(i)));
        }
        fails(errc::no_space, [&] { fs.set_attributes(2, {}); });
        fs.sync();
        last = 2 * wl::block_bytes + fs.stats().occupied_bytes - 4096;
        media->corrupt(last);
    }
    // Fail the last batch of the parallel scan with one torn head.
    // A valid prefix must not authorize head repair or a shorter replay.
    media->corrupt(0);
    const auto writes = log->write_bytes;
    fails(errc::corrupt, [&] { session(disk.members(), "vol", logs, mode::writable); });
    check(log->write_bytes == writes, "repaired head before checking last image");
    media->corrupt(0);
    media->corrupt(last);
    {
        const auto reads = log->reads;
        session fs(disk.members(), "vol", logs, mode::writable);
        check(log->reads - reads < 48, "small reads during replay");
        const auto before = log->read_bytes;
        const auto events = disk.rig.metadata.scheduler->events;
        const auto start = std::chrono::steady_clock::now();
        const auto step = fs.drain_step(1);
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
        check(step.edits == 1 && !step.carried && !step.pages && fs.stats().applied == 128, "wrong obsolete prefix");
        check(log->read_bytes - before < 2_MiB, "one step scanned the backlog");
        std::cout << "16,384 frames, " << log->read_bytes - before << " log bytes read, "
                  << disk.rig.metadata.scheduler->events - events << " events, " << elapsed.count() << " us\n";
        check(fs.drain().pages == 1, "lost last dirty page");
    }
    fence::detach(disk.members(), "vol", logs);
    auto array = disk.rig.open(false);
    const shora_fs fs(*array, "vol", shora_fs::mode::check);
    check(fs.read(2, 0, 4096) == byte_buffer(4096, 255), "lost hot data after prefix step");
}

std::ptrdiff_t step_measurement(std::size_t budget)
{
    const bool retain = budget != 0;
    // Reach cleaning pressure within two rounds of single-page frames.
    const images disk(false, 512_KiB, 256, {raid_layout::mirror, 2}, 4096, 160);
    model m(disk);
    const auto& trace = disk.rig.metadata.scheduler->trace;
    const auto first = trace.size();
    std::uint64_t pages = 0;
    std::uint64_t copies = 0;
    std::uint64_t writes = 0;
    std::uint64_t longest = 0;
    std::uint64_t intervals = 0;
    std::size_t log_writes = 0;
    std::size_t max_events = 0;
    std::int64_t max_us = 0;
    {
        auto now = [&] { return static_cast<std::int64_t>(writes) * 1000000; };
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, now);
        std::map<std::uint64_t, std::uint64_t> first_write;
        auto service = [&](bool step)
        {
            const auto before = trace.size();
            const auto start = std::chrono::steady_clock::now();
            const auto result = step ? fs.drain_step(budget) : fs.drain();
            const auto elapsed =
                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
            if (step == retain)
            {
                max_us = std::max<std::int64_t>(max_us, elapsed.count());
                max_events = std::max(max_events, trace.size() - before);
            }
            if (result.carried)
            {
                for (const auto& event : std::span(trace).subspan(before))
                {
                    log_writes += event.starts_with("log-0:write:") || event.starts_with("log-0:fua:");
                }
                log_writes -= 2; // ordinary floor release
            }
            m.lsn += result.carried;
            pages += result.pages;
            copies += result.carried;
            std::set<std::uint64_t> remaining;
            wl::inspect(
                disk.binding,
                disk.devices(),
                {},
                [&](const auto&, auto, auto frame)
                {
                    for (const auto& p : frame.subspan(1))
                    {
                        remaining.insert(p.offset);
                    }
                }
            );
            std::erase_if(
                first_write,
                [&](const auto& p)
                {
                    if (remaining.contains(p.first))
                    {
                        return false;
                    }
                    ++intervals;
                    longest = std::max(longest, writes - p.second);
                    return true;
                }
            );
            m.verify(fs);
            check_credits(disk, fs);
        };
        for (unsigned round = 0; round < 20; ++round)
        {
            for (unsigned i = 0; i < 40; ++i)
            {
                const auto offset = i % 5 < 4 ? (i % 5) * 4096 : (4 + (round * 8 + i / 5) * 37 % 160) * 8192;
                if (offset < 16384)
                {
                    first_write.try_emplace(offset, writes);
                }
                const byte_buffer bytes(4096, static_cast<std::uint8_t>(++writes));
                fs.write(2, offset, bytes);
                m.write(2, offset, bytes);
                m.stamp(2, now());
                fs.sync();
            }
            service(retain);
        }
        service(false);
        check(first_write.empty(), "unpaid write-back debt");
    }
    const auto members = std::ranges::count_if(
        std::span(trace).subspan(first),
        [](const auto& event)
        {
            return event.starts_with("disk-")
                   && (event.find(":write:") != std::string::npos || event.find(":fua:") != std::string::npos);
        }
    );
    std::cout << "budget " << budget << ", " << pages << " HDD pages, " << members << " member writes, " << copies
              << " CARRY, " << log_writes << " extra log writes, " << intervals << " hot placements, longest "
              << longest << " requests, max " << max_events << " events, " << max_us << " us\n";
    check(
        retain ? pages == 164 && intervals == 4 && longest == 800 && copies : pages == 240 && longest == 40 && !copies,
        "no hot retention"
    );
    fence::detach(disk.members(), "vol", disk.devices());
    ordinary(disk, m);
    return members;
}

// An unaligned maximum inline request spans 17 pages. With a one-page
// budget all 16 reserved copies must fit before any source is released.
void widest_step()
{
    const images disk(true, 32_MiB + 8192, 64, {raid_layout::mirror, 2}, 4096, 96);
    model m(disk);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        // Fill the pending group exactly. The first 128 frames belong
        // to one file. All 17 of its final images survive that cut.
        for (unsigned i = 0; i < 234; ++i)
        {
            if (i == 128)
            {
                fs.create("later");
                m.add("later", 1, false, {0, 0, 0600});
            }
            const auto ino = i < 128 ? 2U : 3U;
            const byte_buffer data(64_KiB, static_cast<std::uint8_t>(i));
            fs.write(ino, 1, data);
            m.write(ino, 1, data);
        }
        // Each segment takes 117 frames of 139 sectors. In the second
        // segment CREATE has used one of the remaining 113 sectors.
        for (unsigned i = 0; i < 112; ++i)
        {
            fs.set_attributes(3, {});
            m.files.at(3).attrs.ctime_ns = m.tick();
        }
        check(!fs.stats().committed, "premature group commit");
        const auto events = disk.rig.metadata.scheduler->events;
        const auto start = std::chrono::steady_clock::now();
        const auto step = fs.drain_step(1, true);
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
        std::cout << "16 MiB pending, 128 maximum frames, 16 copies, " << disk.rig.metadata.scheduler->events - events
                  << " events, " << elapsed.count() << " us\n";
        const auto head = wl::inspect(disk.binding, disk.devices()).selected;
        check(head.committed.end == 16_MiB + 4_KiB + 16 * (4_KiB + wl::sector_bytes), "short pending group");
        check(step.pages == 1 && step.carried == 16 && fs.stats().applied == 128, "wrong maximum split");
        m.lsn += 16;
        m.verify(fs);
    }
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        m.verify(fs);
        fs.truncate(2, 4100);
        m.resize(2, 4100);
        fs.truncate(2, 8192);
        m.resize(2, 8192);
        fs.drain();
    }
    fence::detach(disk.members(), "vol", disk.devices());
    ordinary(disk, m);
}

// Accept requests until the log refuses. Every accepted prefix must
// remain drainable, whole or one page at a time, live or after a cut.
// Scattered small extents make the index the first limit.
void tight_arenas(std::uint32_t arena, unsigned seed, unsigned indexes)
{
    const images base(false, 16_MiB, 4096, {raid_layout::mirror, 2}, 4096, arena, 4, 0, false, 64_KiB, 0, indexes);
    images disk(base, policy::drop_all);
    model m(disk);
    std::mt19937 rng(seed);
    unsigned refused = 0;
    std::uint64_t accepted = 0;
    for (unsigned lap = 0; lap < 6; ++lap)
    {
        {
            session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
            for (unsigned i = 0, full = 0; i < 1200 && full < 12; ++i)
            {
                auto it = std::next(m.data.begin(), static_cast<std::ptrdiff_t>(rng() % m.data.size()));
                const auto ino = it->first;
                const auto op = rng() % 16;
                const auto offset = std::size_t{rng() % 256} * 4096;
                const byte_buffer value(1 + rng() % (op ? 4096 : 60000), static_cast<std::uint8_t>(i + lap));
                try
                {
                    if (op == 1 && m.files.size() < 40)
                    {
                        const auto name = "f" + std::to_string(m.next);
                        fs.create(name);
                        m.add(name, 1, false, {0, 0, 0600});
                    }
                    else if (op == 2 && m.files.at(ino).size != offset)
                    {
                        fs.truncate(ino, offset);
                        m.resize(ino, offset);
                    }
                    else
                    {
                        fs.write(ino, offset, value);
                        m.write(ino, offset, value);
                    }
                }
                catch (const error& e)
                {
                    if (e.code != errc::no_space)
                    {
                        throw;
                    }
                    ++refused;
                    ++full;
                }
            }
            accepted += fs.stats().visible - fs.stats().applied;
            if (lap % 3 == 0)
            {
                m.lsn += fs.drain().carried;
                m.verify(fs);
                continue;
            }
            fs.sync();
        }
        const images cold(disk, policy::drop_all);
        {
            // Mandatory copies belong to this fork only.
            auto fork = m;
            session fs(cold.members(), "vol", cold.devices(), mode::writable, {}, [&] { return 101 + fork.lsn; });
            fork.lsn += fs.drain().carried;
            fork.verify(fs);
        }
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        for (unsigned turn = 0; fs.stats().applied < fs.stats().visible; ++turn)
        {
            check(turn < 20000, "accepted requests never drain");
            m.lsn += fs.drain_step(1, true).carried;
        }
        m.verify(fs);
    }
    std::cout << arena << " pages, seed " << seed << ", " << accepted << " accepted, " << refused << " refused\n";
    check(refused && accepted > 100, "the index never became the limit");
    fence::detach(disk.members(), "vol", disk.devices());
    ordinary(disk, m);
}

// Mix punched and clipped base data, dirty edges and holes that
// survive both a one-page cut and a restart. Model only visible bytes.
void sparse_steps()
{
    const images disk(true, 2_MiB, 512, {raid_layout::mirror, 2}, 4096, 256);
    byte_buffer data(4_KiB);
    data.resize(9_KiB, 77);
    std::mt19937 rng(4703); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
    for (unsigned group = 0; group < 16; ++group)
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        auto verify = [&]
        { check(fs.stat(2)->size == data.size() && fs.read(2, 0, 128_KiB) == data, "wrong sparse view"); };
        verify();
        for (unsigned i = 0; i < 12; ++i)
        {
            const auto first = rng() % 64_KiB;
            const auto length = 1 + rng() % 16_KiB;
            switch (rng() % 4)
            {
                case 0:
                    fs.truncate(2, first);
                    data.resize(first);
                    break;
                case 1:
                    fs.punch_hole(2, first, length);
                    if (first < data.size())
                    {
                        std::ranges::fill(std::span(data).subspan(first, std::min(length, data.size() - first)), 0);
                    }
                    break;
                default:
                {
                    const byte_buffer bytes(length, static_cast<std::uint8_t>(rng()));
                    fs.write(2, first, bytes);
                    data.resize(std::max(data.size(), first + length));
                    std::ranges::copy(bytes, std::span(data).subspan(first).begin());
                    break;
                }
            }
            verify();
        }
        fs.sync();
        fs.drain_step(1, true);
        verify();
        if (group % 2)
        {
            fs.drain();
            verify();
        }
    }
}

// One step can only take a prefix of these pages. The punches after
// them stay in the overlay and must keep hiding the checkpointed data.
void suffix_holes()
{
    const images disk(true, 2_MiB, 512, {raid_layout::mirror, 2}, 4096, 256);
    byte_buffer data(256_KiB, 19);
    std::uint64_t allocated = 0;
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        const auto verify = [&] { check(fs.read(2, 0, SIZE_MAX) == data, "punch lost by a step"); };
        const auto punch = [&](std::uint64_t first, std::uint64_t length)
        {
            fs.punch_hole(2, first, length);
            std::ranges::fill(std::span(data).subspan(first, length), 0);
            verify();
        };
        const auto put = [&](std::uint64_t first, std::uint8_t value)
        {
            fs.write(2, first, byte_buffer(9, value));
            std::ranges::fill(std::span(data).subspan(first, 9), value);
            verify();
        };
        for (std::uint64_t at = 0; at < data.size(); at += 64_KiB)
        {
            fs.write(2, at, std::span(data).subspan(at, 64_KiB));
        }
        fs.drain();
        for (unsigned i = 0; i < 24; ++i)
        {
            put(128_KiB + i * 4_KiB, static_cast<std::uint8_t>(i + 1));
        }
        shora_fs::attribute_change change;
        change.mode = 06755;
        fs.set_attributes(2, change);
        punch(16_KiB, 24_KiB);
        check(fs.stat(2)->attrs.mode == 0755, "punch kept setuid");
        put(20_KiB + 100, 88);
        // Cover only the rewritten page inside the wider hole again.
        punch(20_KiB, 4_KiB);
        punch(40_KiB, 8_KiB);
        fs.sync();
        const auto before = fs.stats();
        const auto step = fs.drain_step(1, true);
        check(step.edits && fs.stats().applied + 4 < before.visible, "no punch left after the cut");
        verify();
        check(fs.seek(2, 16_KiB, shora_fs::seek_target::data) == 48_KiB, "holes were not joined");
        const auto old = fs.stat(2)->allocated;
        put(28_KiB, 5);
        check(fs.stat(2)->allocated == old + 4_KiB, "hidden data counted as allocated");
        while (fs.drain_step(1, true).edits)
        {
            verify();
        }
        fs.drain();
        verify();
        allocated = fs.stat(2)->allocated;
    }
    const session cold(disk.members(), "vol", disk.devices(), mode::read_only);
    check(cold.read(2, 0, SIZE_MAX) == data && cold.stat(2)->allocated == allocated, "wrong punched file");
    check(allocated == data.size() - 28_KiB, "punch did not free its pages");
    cold.check();
}

void exchange_cycles()
{
    const images disk(false, 1_MiB, 128, {raid_layout::mirror, 2}, 4096, 128);
    session fs(disk.members(), "vol", disk.devices(), mode::writable);
    const auto a = fs.mkdir("a").ino;
    const auto b = fs.mkdir("b", a).ino;
    const auto c = fs.mkdir("c", b).ino;
    const auto prior = fs.stats().visible;
    fails(errc::invalid, [&] { fs.exchange(a, c); });
    fails(errc::invalid, [&] { fs.exchange(c, a); });
    check(fs.stats().visible == prior && fs.lookup("c", b)->ino == c, "refused exchange changed a name");
    fs.exchange(b, 2);
    check(fs.lookup("base")->ino == b && fs.lookup("b", a)->ino == 2 && fs.lookup("c", b)->ino == c, "wrong exchange");
}

void mounted_operations()
{
    const images disk(true, 1_MiB, 128, {raid_layout::mirror, 2}, 4096, 128);
    const auto open = [&](mode access) { return session(disk.members(), "vol", disk.devices(), access); };
    using target = shora_fs::seek_target;
    byte_buffer expected(24_KiB, 91);
    {
        auto fs = open(mode::writable);
        auto file = fs.create("file").ino;
        fs.write(file, 0, expected);
        fs.exchange(2, file);
        fs.rename("base", "file", 1, 1, true);
        fs.write(2, 0, byte_buffer{1, 2});
        fs.sync();
    }
    const auto verify = [&](const session& fs)
    {
        const auto ino = fs.lookup("file")->ino;
        check(!fs.lookup("base") && fs.list().size() == 1 && ino == 3, "wrong exchange");
        check(fs.orphans() == std::vector<std::uint64_t>{2} && fs.read(2, 0, 2) == byte_buffer{1, 2}, "lost victim");
        check(fs.read(ino, 0, expected.size()) == expected, "lost file contents");
    };
    {
        auto fs = open(mode::writable);
        verify(fs);
        fs.drain();
        fs.punch_hole(3, 13, 16_KiB);
        std::ranges::fill(std::span(expected).subspan(13, 16_KiB), 0);
        fs.write(3, 8_KiB, byte_buffer{71});
        expected[8_KiB] = 71;
        fs.truncate(3, 20_KiB + 7);
        expected.resize(20_KiB + 7);
        fs.truncate(3, 24_KiB);
        expected.resize(24_KiB);
        fs.sync();
        check(fs.seek(3, 0, target::hole) == 13 && fs.seek(3, 4_KiB, target::data) == 8_KiB, "wrong punch");
        while (fs.drain_step(1, true).edits)
        {
            verify(fs);
        }
    }
    {
        auto fs = open(mode::read_only);
        verify(fs);
        check(fs.stat(3)->allocated == 16_KiB, "wrong allocation after punch");
    }
    {
        auto fs = open(mode::writable);
        fs.reclaim(2);
        fs.drain();
        fs.zero_range(3, 0, 96_KiB, false);
        fs.sync();
    }
    auto fs = open(mode::read_only);
    check(fs.orphans().empty() && !fs.stat(2) && fs.read(3, 0, 96_KiB) == byte_buffer(96_KiB), "native zero");
    fs.check();
}

void bad_copy()
{
    const images disk(true);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [] { return 101; });
        fs.write(2, 0, byte_buffer(4096, 12));
        fs.sync();
    }
    // Legitimate chain, wrong source bytes. Reject before repairing a head.
    {
        wl::writer writer(disk.binding, disk.devices());
        encoder e;
        e.u32(3);
        e.u64(1);
        e.u64(0);
        e.u32(0);
        e.u8(0);
        e.u64(4096);
        const byte_buffer stale(4096, 13);
        const std::array frame{
            wl::item{wl::item_type::metadata, e.bytes},
            wl::item{wl::item_type::page, stale, 2, 0, 1, 101}
        };
        writer.append(wl::operation::carry, frame);
        writer.commit();
    }
    disk.logs[0]->write_fua(0, byte_buffer(4096));
    fails(errc::corrupt, [&] { session(disk.members(), "vol", disk.devices(), mode::writable); });
    check(disk.logs[0]->read(0, 4096) == byte_buffer(4096), "repaired a bad copy");
}

// A record may refer to a page below H only while R covers the record.
void uncovered_source(bool copy)
{
    const images disk(false);
    session::file f;
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [] { return 101; });
        fs.write(2, 0, byte_buffer(4096, 12));
        fs.drain();
        f = fs.stat(2).value();
    }
    {
        wl::writer writer(disk.binding, disk.devices());
        encoder e;
        e.u32(3);
        if (copy)
        {
            e.u64(1);
            e.u64(0);
            e.u32(0);
            e.u8(0);
            e.u64(4096);
        }
        else
        {
            e.u64(f.ino);
            e.u64(f.parent);
            e.string(f.name);
            e.u8(0);
            e.u64(f.size);
            e.u32(f.attrs.uid);
            e.u32(f.attrs.gid);
            e.u32(f.attrs.mode);
            // Same times and size, offset zero, one page, previous LSN one.
            for (auto time : {f.attrs.atime_ns, f.attrs.mtime_ns, f.attrs.ctime_ns})
            {
                e.u64(static_cast<std::uint64_t>(time));
            }
            for (std::uint64_t value : {f.size, std::uint64_t{0}, std::uint64_t{4096}, std::uint64_t{1}})
            {
                e.u64(value);
            }
        }
        const byte_buffer data(4096, 12);
        const std::array frame{
            wl::item{wl::item_type::metadata, e.bytes},
            wl::item{wl::item_type::page, data, 2, 0, copy ? 1U : 2U, 101}
        };
        writer.append(copy ? wl::operation::carry : wl::operation::write, frame);
        writer.commit();
    }
    fails(errc::corrupt, [&] { session(disk.members(), "vol", disk.devices(), mode::read_only); });
}

// Both legs must still hold the whole prefix before a step replaces it.
void damaged_leg(unsigned leg)
{
    const images disk(true);
    session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [] { return 101; });
    fs.write(2, 0, byte_buffer(4096, 12));
    fs.write(2, 16384, byte_buffer(4096, 13));
    fs.sync();
    const auto good = disk.logs[leg]->read(12_KiB, 4096);
    auto bad = good;
    bad[100] ^= 1;
    disk.logs[leg]->write_fua(12_KiB, bad);
    rejects([&] { fs.drain_step(1, true); });
    fails(errc::io, [&] { fs.sync(); });
    disk.logs[leg]->write_fua(12_KiB, good);
    check(!wl::inspect(disk.binding, disk.devices()).selected.floor.lsn, "released a damaged source");
}

// Run after selection and before the simulator assigns a persistence
// site to each member write. A nested cut must stop both operations.
void overlap_cuts(bool mirror)
{
    const images disk(mirror, 1_MiB, 128, {raid_layout::mirror, 2}, 4096, 128);
    history start(disk);
    auto& first = start.cuts.front();
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + first.lsn; });
        const byte_buffer bytes(8192, 12);
        fs.write(2, 0, bytes);
        first.write(2, 0, bytes);
        fs.sync();
    }
    start.ack = first.lsn;
    auto run = [](images& live, history& want)
    {
        auto m = want.cuts.front();
        session fs(live.members(), "vol", live.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        const auto cut = m.lsn;
        ++m.lsn; // The second page has to be copied before this one-page step.
        want.cuts.push_back(m);
        std::mutex mutex;
        std::unique_lock guard(mutex);
        auto commit = [&]
        {
            check(!guard.owns_lock(), "member write held the request lock");
            const std::scoped_lock request(mutex);
            check(fs.stats().committed == m.lsn && fs.stats().applied < cut, "unexpected in-flight head");
            const byte_buffer byte{static_cast<std::uint8_t>(m.lsn)};
            // Alternate the installed page and the forward copy.
            const auto offset = (m.lsn % 2) * 4096 + m.lsn;
            fs.write(2, offset, byte);
            m.write(2, offset, byte);
            if (m.lsn >= cut + 3)
            {
                check(fs.stats().reserved_pages == 3, "lost in-flight charge or recharged a copy");
            }
            want.cuts.push_back(m);
            fs.sync();
            want.ack = m.lsn;
        };
        for (auto& device : live.rig.metadata.simulated)
        {
            device->before_write = commit;
        }
        for (auto& device : live.rig.simulated)
        {
            device->data.before_write = commit;
        }
        const auto step = fs.background_step(guard, 1, true);
        check(guard.owns_lock() && step.pages == 1 && step.carried == 1 && m.lsn > cut + 5, "short overlap");
        check(fs.stats().applied == cut, "step included a racing frame");
        m.verify(fs);
        check_credits(live, fs);
    };
    images control(disk, policy::drop_all);
    auto reference = start;
    run(control, reference);
    const auto events = control.rig.metadata.scheduler->events;
    std::cout << reference.cuts.size() - 2 << " overlapping commits, " << events << " sites, " << events * 16
              << " images\n";
    enumerate(
        disk,
        start,
        events,
        run,
        [](images& cold, const history& want)
        {
            const session reader(cold.members(), "vol", cold.devices(), mode::read_only);
            want.verify(reader);
            session fs(cold.members(), "vol", cold.devices(), mode::writable);
            want.verify(fs);
            const auto selected = fs.stats().committed;
            check(selected == reader.stats().committed, "head repair changed overlap cut");
            fs.drain();
            std::ranges::find(want.cuts, selected, &model::lsn)->verify(fs);
        }
    );
}

// Both owners must fence after ambiguity, even if the other owner
// has just completed a successful barrier on different media.
void overlap_error(bool log_failure)
{
    const images disk(true, 1_MiB);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        fs.write(2, 0, byte_buffer(4096, 33));
        fs.sync();
        std::mutex mutex;
        std::unique_lock guard(mutex);
        bool entered = false;
        auto& callback = disk.rig.metadata.simulated.front()->before_write;
        callback = [&]
        {
            if (std::exchange(entered, true))
            {
                return;
            }
            const std::scoped_lock request(mutex);
            fs.write(2, 0, byte_buffer(4096, 44));
            auto& scheduler = *disk.rig.metadata.scheduler;
            if (log_failure)
            {
                scheduler.plan = fault_plan{scheduler.events, fault_kind::io_error};
                fails(errc::io, [&] { fs.sync(); });
            }
            else
            {
                fs.sync();
                scheduler.plan = fault_plan{scheduler.events, fault_kind::io_error};
            }
        };
        fails(errc::io, [&] { fs.background_step(guard, 1, true); });
        callback = {};
        check(entered && guard.owns_lock(), "failed step lost ownership");
        fails(errc::io, [&] { fs.sync(); });
        fails(errc::io, [&] { fs.stat(2); });
        fails(errc::io, [&] { fs.create("after"); });
    }
    const images cold(disk, policy::drop_all);
    session fs(cold.members(), "vol", cold.devices(), mode::writable);
    check(fs.read(2, 0, 4096) == byte_buffer(4096, log_failure ? 33 : 44), "lost acknowledged group");
    fs.drain();
}

void group_commit(bool fail)
{
    const images disk(true, 1_MiB);
    cli::log_group group;
    std::mutex mutex;
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        auto guard = group.acquire(mutex, fs);
        fs.write(2, 0, byte_buffer{7});
        group.sync(fs, mutex);
        check(wl::inspect(disk.binding, disk.devices()).selected.generation == 2, "lone writer deferred");
        const auto sync = [&]
        {
            try
            {
                group.sync(fs, mutex);
                return !fail && fs.stats().committed == 7;
            }
            catch (const error& e)
            {
                return fail && e.code == errc::io;
            }
        };
        fs.write(2, 1, byte_buffer{8});
        std::vector<std::future<bool>> clients;
        for (unsigned i = 2; i < 7; ++i)
        {
            clients.push_back(
                std::async(
                    std::launch::async,
                    [&, i]
                    {
                        const auto lock = group.acquire(mutex, fs);
                        fs.write(2, i, byte_buffer{9});
                        return sync();
                    }
                )
            );
        }
        while (group.queued() != clients.size())
        {
            std::this_thread::yield();
        }
        if (fail)
        {
            auto& scheduler = *disk.rig.metadata.scheduler;
            scheduler.plan = fault_plan{scheduler.events, fault_kind::io_error};
        }
        const auto done = sync();
        guard.unlock();
        check(done, "leader saw wrong group outcome");
        for (auto& client : clients)
        {
            check(client.get(), "waiter saw wrong group outcome");
        }
    }
    const auto head = wl::inspect(disk.binding, disk.devices()).selected;
    check(head.generation == (fail ? 2U : 3U), "wrong number of commits");
    const session reader(disk.members(), "vol", disk.devices(), mode::read_only);
    const byte_buffer expected = fail ? byte_buffer{7, 0, 0, 0, 0, 0, 0} : byte_buffer{7, 8, 9, 9, 9, 9, 9};
    check(reader.read(2, 0, 7) == expected, "partial sync group");
}

// Consume one truncate and leave a second pending across later steps.
// Each switch restores the old EOF of the new base, so the pending clip
// has to stay on the inode's list or a later extension exposes old data.
void pending_clip()
{
    const images disk(true, 4_MiB, 512, {raid_layout::mirror, 2}, 4096, 512);
    model m(disk);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        const auto write = [&](std::uint64_t offset, std::size_t size, std::uint8_t value)
        {
            const byte_buffer data(size, value);
            fs.write(2, offset, data);
            m.write(2, offset, data);
        };
        const auto truncate = [&](std::uint64_t size)
        {
            fs.truncate(2, size);
            m.resize(2, size);
        };
        write(0, 60_KiB, 55);
        fs.drain();
        truncate(40_KiB);
        for (std::uint8_t i = 0; i < 4; ++i)
        {
            write(i * 4_KiB, 4096, i);
        }
        truncate(20_KiB);
        const auto clip = m.lsn;
        truncate(48_KiB);
        fs.sync();
        std::mutex mutex;
        std::unique_lock guard(mutex);
        unsigned before = 0;
        while (fs.stats().applied < fs.stats().committed)
        {
            fs.background_step(guard, 1, true);
            before += fs.stats().applied < clip;
            m.verify(fs);
        }
        check(before > 1, "no step kept the clip pending");
    }
    fence::detach(disk.members(), "vol", disk.devices());
    ordinary(disk, m);
}

// A prefix of punches leaves a long suffix on one inode. Race a
// truncate with rebuilding that suffix, then check the installed tree.
void clip_slices()
{
    const images disk(false, 16_MiB, 2048, {raid_layout::mirror, 2}, 4096, 1024);
    session fs(disk.members(), "vol", disk.devices(), mode::writable);
    for (unsigned i = 0; i < 32; ++i)
    {
        fs.write(2, i * 64_KiB, byte_buffer(64_KiB, 11));
    }
    fs.drain();
    for (unsigned i = 0; i < 256; ++i)
    {
        fs.punch_hole(2, i * 8_KiB, 4_KiB);
    }
    const auto verify = [&](bool truncated)
    {
        check(fs.read(2, 0, 4_KiB) == byte_buffer(4_KiB), "lost installed punch");
        check(fs.read(2, 4_KiB, 4_KiB) == byte_buffer(4_KiB, 11), "lost intact page");
        check(fs.read(2, 2_MiB - 8_KiB, 4_KiB) == byte_buffer(4_KiB), "lost pending punch");
        check(fs.read(2, 2_MiB - 4_KiB, 4_KiB) == byte_buffer(4_KiB, truncated ? 0 : 11), "lost racing clip");
    };
    std::mutex mutex;
    std::unique_lock lock(mutex);
    unsigned slices = 0;
    const auto step = fs.background_step(
        lock,
        1,
        true,
        [&]
        {
            const std::scoped_lock request(mutex);
            verify(slices != 0);
            if (!slices++)
            {
                fs.truncate(2, 2_MiB - 4_KiB);
                fs.truncate(2, 2_MiB);
            }
        }
    );
    check(step.edits && slices >= 2, "unsliced clip retirement");
    verify(true);
    fs.drain();
    verify(true);
}

// Hold the first metadata write in each step. The second thread uses
// the ordinary request mutex, including on cold reads and tree lookups.
void random_overlap()
{
    const images disk(true, 4_MiB, 512, {raid_layout::mirror, 2}, 4096, 512);
    model m(disk);
    std::mt19937 rng(481); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
    std::mutex mutex;
    for (unsigned round = 0; round < 48; ++round)
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        std::unique_lock guard(mutex);
        m.verify(fs);
        auto write = [&](auto ino)
        {
            const auto offset = rng() % 60000;
            const byte_buffer data(1 + rng() % 5000, static_cast<std::uint8_t>(rng()));
            fs.write(ino, offset, data);
            m.write(ino, offset, data);
        };
        // Later steps start from trees and clips that an earlier step in
        // the same session replaced. Reopening would rebuild both.
        for (unsigned step = 0; step < 4; ++step)
        {
            write(2U);
            const auto before = fs.stats().visible;
            bool entered = false;
            auto& callback = disk.rig.metadata.simulated.front()->before_write;
            callback = [&]
            {
                if (std::exchange(entered, true))
                {
                    return;
                }
                check(!guard.owns_lock(), "overlap still serialized");
                std::async(
                    std::launch::async,
                    [&]
                    {
                        const std::scoped_lock request(mutex);
                        m.lsn = fs.stats().visible;
                        m.verify(fs);
                        for (unsigned j = 0; j < 6; ++j)
                        {
                            const auto file = fs.lookup("temp");
                            const auto ino = file && rng() % 2 ? file->ino : 2;
                            const auto op = rng() % 8;
                            if (op < 4)
                            {
                                write(ino);
                            }
                            else if (op < 6)
                            {
                                const auto size = rng() % 65536;
                                fs.truncate(ino, size);
                                m.resize(ino, size);
                            }
                            else if (!file)
                            {
                                fs.create("temp");
                                m.add("temp", 1, false, {0, 0, 0600});
                            }
                            else if (op == 6)
                            {
                                fs.unlink("temp");
                                m.remove(file->ino);
                            }
                            else
                            {
                                fs.rename("temp", "old");
                                m.move(file->ino, 1, "old");
                            }
                            m.verify(fs);
                            if (rng() % 2)
                            {
                                fs.sync();
                            }
                        }
                    }
                ).get();
            };
            const auto result = fs.background_step(guard, 1 + rng() % 8, true);
            callback = {};
            check(entered && result.edits && fs.stats().applied <= before, "missing concurrent step");
            fs.sync();
            m.verify(fs);
            check_credits(disk, fs);
        }
        if (round % 6 == 5)
        {
            fs.drain();
            m.verify(fs);
        }
    }
    fence::detach(disk.members(), "vol", disk.devices());
    ordinary(disk, m);
}

void step_cuts(bool mirror, bool tight)
{
    // Fill even the tight ring within one 128-frame selection.
    const images disk(mirror, tight ? 80_KiB : 128_KiB, tight ? 4 : 60);
    history start(disk);
    auto& m = start.cuts.front();
    wrap(disk, m, 3);
    const images stale(disk, policy::drop_all);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        if (tight)
        {
            // Leave two pages before the evacuation reserve and 50 slots.
            // A single atomic write needs both, plus a copy on a one-page turn.
            for (unsigned i = 0; i < 3; ++i)
            {
                const byte_buffer value(16_KiB, static_cast<std::uint8_t>(i));
                fs.write(2, 0, value);
                m.write(2, 0, value);
                m.lsn += fs.drain().carried;
            }
            while (fs.stats().free_slots >= 52)
            {
                auto name = std::to_string(m.next);
                if (fs.stats().free_slots >= 57)
                {
                    name.resize(255, 'y');
                }
                fs.create(name);
                m.add(name, 1, false, {0, 0, 0600});
                fs.drain();
            }
            const byte_buffer value(8192, 15);
            fs.write(2, 0, value);
            m.write(2, 0, value);
            check(!fs.stats().free_pages && fs.stats().free_slots < 2, "loose copy credits");
            for (;;)
            {
                try
                {
                    fs.set_attributes(2, {});
                    m.files.at(2).attrs.ctime_ns = m.tick();
                }
                catch (const error& e)
                {
                    check(e.code == errc::no_space, "wrong refusal filling ring");
                    break;
                }
            }
        }
        else
        {
            // Of 112 sectors leave one after 83 metadata frames, three
            // pages and the pending edit. CARRY crosses PAD and a header.
            for (unsigned i = 0; i < 83; ++i)
            {
                fs.set_attributes(2, {});
                m.files.at(2).attrs.ctime_ns = m.tick();
            }
            for (auto at : {0U, 2U, 12345U})
            {
                fs.write(2, at, byte_buffer(1, 77));
                m.write(2, at, {77});
            }
        }
        fs.sync();
        m.verify(fs);
    }
    start.ack = m.lsn;
    auto copy = m;
    if (!tight)
    {
        copy.files.at(2).attrs.ctime_ns = copy.tick();
        start.cuts.push_back(copy);
    }
    ++copy.lsn;
    start.cuts.push_back(copy);
    auto run = [](images& live, history& want)
    {
        auto now = 101 + static_cast<std::int64_t>(want.ack);
        session fs(live.members(), "vol", live.devices(), mode::writable, {}, [&] { return now; });
        if (want.cuts.size() == 3)
        {
            fs.set_attributes(2, {});
            now += 30'000'000'000;
        }
        const auto step = fs.drain_step(1);
        check(step.carried == 1 && step.pages == 1 && step.edits == 1, "expected one copy and one placement");
        want.cuts.back().verify(fs);
    };
    images control(disk, policy::drop_all);
    run(control, start);
    const auto events = control.rig.metadata.scheduler->events;
    const auto head = wl::inspect(disk.binding, control.devices()).selected;
    check(head.floor.lsn == copy.lsn - 1 && head.committed.lsn == copy.lsn, "wrong copied floor");
    rejects([&] { session(control.members(), "vol", disk.devices(), mode::writable); });
    images damaged(control, policy::drop_all);
    const auto at = 8192 + (head.committed.end - 4096) % (disk.binding.segments * disk.binding.segment_bytes);
    damaged.logs[0]->write_fua(at, stale.logs[0]->read(at, 4096));
    rejects([&] { session(damaged.members(), "vol", damaged.devices(), mode::read_only); });
    std::cout << events << (tight ? " tight" : " hot") << " step sites, " << events * 16 << " images\n";
    enumerate(
        disk,
        start,
        events,
        run,
        [](images& cold, const history& want)
        {
            auto final = want.cuts.front();
            for (unsigned i = 0; i < 2; ++i)
            {
                session fs(cold.members(), "vol", cold.devices(), mode::writable, {}, [&] { return 101 + final.lsn; });
                want.verify(fs);
                if (!i)
                {
                    final = *std::ranges::find(want.cuts, fs.stats().committed, &model::lsn);
                    continue;
                }
                final.verify(fs);
                for (unsigned n = 0; fs.stats().applied != fs.stats().visible; ++n)
                {
                    const auto step = fs.drain_step(1, true);
                    check(n < 8 && (step.edits || step.remap) && step.pages <= 1, "no step recovery progress");
                    final.lsn += step.carried;
                    final.verify(fs);
                }
                fs.set_attributes(2, {});
                final.files.at(2).attrs.ctime_ns = final.tick();
                fs.drain();
                final.verify(fs);
            }
            fence::detach(cold.members(), "vol", cold.devices());
            ordinary(cold, final);
        }
    );
}

constexpr std::array direct_layouts{raid_layout::raid10, raid_layout::raid5, raid_layout::raid6};

void direct_run(images& disk, history& expected)
{
    auto m = expected.cuts.front();
    session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
    // Fill a zone, then retain a new partial stripe on both 4 KiB
    // and 64 KiB layouts. Cut through an old mapping.
    const byte_buffer data(51 * 4_KiB, 123);
    fs.write(2, 0, data);
    m.write(2, 0, data);
    expected.cuts.push_back(m);
    fs.sync();
    expected.ack = m.lsn;
    fs.write(2, 8191, byte_buffer(3, 39));
    m.write(2, 8191, byte_buffer(3, 39));
    expected.cuts.push_back(m);
    fs.sync();
    expected.ack = m.lsn;
    fs.drain();
}

void direct_recovery(images& disk, const history& expected)
{
    for (unsigned lost = 0; lost <= (disk.binding.legs == 2 ? 2U : 0U); ++lost)
    {
        auto logs = disk.devices();
        std::optional<std::uint64_t> size;
        if (lost)
        {
            size = logs[lost - 1]->size();
            logs[lost - 1].reset();
        }
        const session fs(disk.members(), "vol", logs, mode::read_only, size);
        expected.verify(fs);
    }
    session fs(disk.members(), "vol", disk.devices(), mode::writable);
    expected.verify(fs);
    const auto old = fs.stats().committed;
    fs.drain();
    check(fs.stats().applied == old, "uninstalled direct cut");
    expected.verify(fs);
}

void direct_mixed(raid_layout layout, unsigned unit)
{
    images disk(true, 4_MiB, 512, {layout, 4}, 4096, 512, 4, 0, false, unit);
    std::mt19937 rng(4707); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
    std::array<byte_buffer, 2> files{};
    auto verify = [&](const session& fs)
    {
        for (std::size_t i = 0; i < files.size(); ++i)
        {
            check(fs.read(3 + i, 0, files[i].size() + 1) == files[i], "mixed direct data");
        }
    };
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        fs.create("a");
        fs.create("b");
        for (unsigned i = 0; i < 80; ++i)
        {
            const auto index = rng() % files.size();
            auto& data = files[index];
            const auto ino = 3 + index;
            const auto pos = rng() % 512_KiB;
            if (i % 13 == 7)
            {
                fs.truncate(ino, pos);
                data.resize(pos);
            }
            else if (i % 11 == 3 && data.size() > pos)
            {
                const auto n = std::min(data.size() - pos, 71_KiB);
                fs.punch_hole(ino, pos, n);
                std::ranges::fill(std::span(data).subspan(pos, n), 0);
            }
            else
            {
                const byte_buffer part(i % 3 ? 4_KiB : 129_KiB + rng() % 64_KiB, static_cast<std::uint8_t>(i + 1));
                fs.write(ino, pos, part);
                data.resize(std::max(data.size(), pos + part.size()));
                std::ranges::copy(part, data.data() + pos);
            }
            if (i % 3)
            {
                fs.sync();
            }
            if (i % 10 == 9)
            {
                fs.drain_step(3, true);
                verify(fs);
            }
        }
        fs.exchange(3, 4);
        fs.sync();
        verify(fs);
        fails(errc::resource, [&] { fs.collect(); });
    }
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        verify(fs);
        fs.rename("b", "a");
        fs.create("c");
        fs.write(5, 0, byte_buffer(128_KiB, 14));
        fs.unlink("c");
        fs.drain();
        check(fs.lookup("a")->ino == 3 && !fs.stat(4) && !fs.stat(5), "direct victim survived");
    }
    fence::detach(disk.members(), "vol", disk.devices());
    auto a = disk.rig.open(false);
    const shora_fs fs(*a, "vol", shora_fs::mode::check);
    check(fs.read(3, 0, files[0].size()) == files[0], "mixed detached data");
}

void direct_full()
{
    images disk(true, 512_KiB, 128, {raid_layout::raid10, 4}, 4096, 128, 4, 0, false, 64_KiB);
    const byte_buffer data(1_MiB, 31);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        const auto file = fs.create("stream").ino;
        for (unsigned i = 0; i < 3; ++i)
        {
            fs.append(file, data);
        }
        fs.append(file, std::span(data).subspan(8192));
        check(!fs.stats().free_pages && !fs.stats().reserved_pages, "charged a reference twice");
        const auto s = fs.usage();
        check(s.capacity == s.used + s.reserve, "statfs overstates space");
        const auto end = fs.stats().visible;
        fails(errc::no_space, [&] { fs.append(file, data); });
        fails(errc::no_space, [&] { fs.write(file, 0, data); });
        check(fs.stats().visible == end, "failed direct write changed V");
        fs.sync();
        fails(errc::resource, [&] { fs.collect(); });
        check(fs.drain().pages == 0, "copied a direct extent");
        fs.unlink("stream");
        fs.drain();
        check(fs.collect() && fs.stats().free_pages, "failed to reclaim direct zones");
    }
    fence::detach(disk.members(), "vol", disk.devices());
}

void direct_overlap()
{
    using namespace std::chrono_literals;
    images disk(false, 4_MiB, 2048, {raid_layout::raid10, 4}, 4096, 256, 4, 0, false, 64_KiB);
    auto lane = std::make_shared<native_io_counts>();
    disk.rig.devices[0] = std::make_shared<counted_zoned_device>(disk.rig.devices[0], lane);
    std::mutex mutex;
    session fs(disk.members(), "vol", disk.devices(), mode::writable);
    fs.enable_pipeline(mutex);
    {
        std::unique_lock guard(mutex);
        check(fs.remap_pending(), "missing recovery fold");
        const auto before = fs.stats().visible;
        fails(errc::no_space, [&] { fs.write(2, 0, byte_buffer(1_MiB)); });
        check(fs.stats().visible == before, "refused append changed V");
        check(fs.background_step(guard, 64, true).remap && !fs.remap_pending(), "recovery fold");
    }
    const auto ino = fs.create("stream").ino;
    // The eighth request closes the native batch. A ninth can
    // enter the next batch while the first member write is blocked.
    for (unsigned i = 0; i < 7; ++i)
    {
        const std::scoped_lock lock(mutex);
        fs.append(ino, byte_buffer(1_MiB));
    }
    const auto before = fs.stats().visible;
    std::promise<void> entered;
    std::promise<void> release;
    const auto resume = release.get_future().share();
    std::atomic_bool first = true;
    std::atomic_bool stalled = false;
    lane->before_write = [&]
    {
        if (first.exchange(false))
        {
            entered.set_value();
            stalled = resume.wait_for(5s) != std::future_status::ready;
        }
    };
    const auto append = [&](std::uint8_t pattern)
    {
        const byte_buffer data(1_MiB, pattern);
        const std::scoped_lock lock(mutex);
        return fs.append(ino, data);
    };
    auto a = std::async(std::launch::async, append, 23);
    check(entered.get_future().wait_for(5s) == std::future_status::ready, "missing member write");
    auto b = std::async(std::launch::async, append, 45);
    bool overlapped = false;
    for (unsigned i = 0; i < 1000 && !overlapped; ++i)
    {
        std::this_thread::sleep_for(1ms);
        const std::scoped_lock lock(mutex);
        if (fs.stats().visible == before + 2)
        {
            fails(errc::resource, [&] { fs.collect(); });
            overlapped = true;
        }
    }
    std::promise<void> syncing;
    auto barrier = std::async(
        std::launch::async,
        [&]
        {
            const std::scoped_lock lock(mutex);
            syncing.set_value();
            fs.sync();
        }
    );
    syncing.get_future().wait();
    const auto blocked = barrier.wait_for(10ms) == std::future_status::timeout;
    release.set_value();
    check(a.get() == 7_MiB && b.get() == 8_MiB && overlapped && !stalled, "serialized native writes");
    barrier.get();
    check(blocked && fs.stats().committed == before + 2, "sync passed an unfinished batch");
    lane->before_write = {};
    check(fs.read(ino, 8_MiB - 1, 2) == byte_buffer({23, 45}), "wrong append order");
    fs.drain();
}

void direct_orphan()
{
    const images base(false, 1_MiB, 128, {raid_layout::raid10, 4}, 4096, 128, 4, 0, false, 64_KiB);
    const auto run = [](images& disk)
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        fs.write(2, 0, byte_buffer(1_MiB - 8192, 33));
        fs.write(2, 0, byte_buffer(1_MiB, 34));
        fs.sync();
    };
    images control(base, policy::drop_all);
    run(control);
    const auto& trace = control.rig.metadata.scheduler->trace;
    const auto first = std::ranges::find_if(trace, [](const auto& e) { return e.starts_with("log-0:write:"); });
    check(first != trace.end(), "no reference body");
    images live(base, policy::drop_all);
    const auto site = static_cast<std::size_t>(first - trace.begin());
    live.rig.metadata.scheduler->plan = fault_plan{site, fault_kind::crash_before, 0};
    try
    {
        run(live);
        check(false, "missed pre-reference crash");
    }
    catch (const power_cut_event&)
    {
        images cold(live, policy::drop_all);
        session fs(cold.members(), "vol", cold.devices(), mode::writable);
        check(!fs.stats().visible && fs.usage().written == 2_MiB, "orphan not accounted");
        const auto before = fs.stats().free_pages;
        check(fs.collect() && fs.stats().free_pages > before, "orphaned zone unavailable");
        check(fs.read(2, 4096, 1) == byte_buffer{77}, "collection lost base");
    }
}

void direct_close()
{
    // Four open slots leave the recovery margin needed for retention.
    const images base(false, 1_MiB, 4096, {raid_layout::raid10, 4}, 4096, 256, 4, 0, false, 64_KiB, 0, 0, 4);
    const byte_buffer data(1_MiB, 37);
    for (auto fault : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::io_error})
    {
        images live(base, policy::drop_all);
        session fs(live.members(), "vol", live.devices(), mode::writable);
        auto& scheduler = *live.rig.metadata.scheduler;
        for (unsigned i = 0; i < 16; ++i)
        {
            fs.write(2, i * 1_MiB, data);
            if (i == 7 || i == 8)
            {
                // Cut on either side of handing the CLOSE to an
                // incomplete successor. Neither batch has a log body.
                images cold(live, policy::persist_all);
                const session reader(cold.members(), "vol", cold.devices(), mode::read_only);
                check(reader.read(2, 4096, 1) == byte_buffer{77}, "uncommitted batch visible");
            }
        }
        const auto first = scheduler.events;
        scheduler.plan = fault_plan{first + 2, fault};
        if (fault == fault_kind::io_error)
        {
            fails(errc::io, [&] { fs.sync(); });
            fails(errc::io, [&] { fs.sync(); });
        }
        else
        {
            try
            {
                fs.sync();
                check(false, "missed CLOSE cut");
            }
            catch (const power_cut_event&)
            {
            }
        }
        check(scheduler.trace.at(first + 2).ends_with(":zone-management"), "missing deferred CLOSE");
        for (auto how : {policy::drop_all, policy::persist_all})
        {
            images cold(live, how);
            const session reader(cold.members(), "vol", cold.devices(), mode::read_only);
            check(!reader.stats().visible && reader.read(2, 4096, 1) == byte_buffer{77}, "reference before CLOSE");
        }
    }
}

void direct_failure()
{
    images disk(false, 1_MiB, 128, {raid_layout::raid10, 4}, 4096, 128, 4, 0, false, 64_KiB);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        fs.write(2, 0, byte_buffer(1_MiB, 33));
        auto& barrier = disk.rig.metadata.simulated[0]->before_barrier;
        barrier = [] { throw error(errc::io, "member barrier"); };
        fails(errc::io, [&] { fs.sync(); });
        barrier = {};
        fails(errc::io, [&] { fs.write(2, 0, byte_buffer{1}); });
        fails(errc::io, [&] { fs.sync(); });
    }
    images cold(disk, policy::drop_all);
    session fs(cold.members(), "vol", cold.devices(), mode::writable);
    check(!fs.stats().visible && fs.read(2, 4096, 1) == byte_buffer{77}, "inferred uncommitted reference");
}

std::size_t direct_stream(unsigned packet)
{
    constexpr auto mib = 32;
    v9_rig rig({raid_layout::raid10, 4}, 9, 64_MiB, {4096, 8192, 8192, 0, 0});
    const byte_buffer data(1_MiB, 42);
    const zoned_file_set members{rig.metadata.devices, rig.devices};
    std::size_t calls = 0;
    std::size_t bytes = 0;
    const auto measure = [&](auto& fs)
    {
        for (auto& lane : rig.simulated)
        {
            lane->data.observe_write = [&](auto, auto n)
            {
                ++calls;
                bytes += n;
            };
        }
        const auto begin = std::chrono::steady_clock::now();
        for (auto at = 0_KiB; at < mib * 1_MiB; at += packet ? packet : data.size())
        {
            if constexpr (std::is_same_v<std::remove_cvref_t<decltype(fs)>, session>)
            {
                fs.write(2, at, std::span(data).first(packet), true);
            }
            else
            {
                fs.write(2, at, data);
            }
        }
        fs.sync();
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - begin;
        check(calls != 0, "missing member traffic");
        std::cout << (packet ? "logged" : "stage") << " " << (packet ? packet : 1_MiB) << " bytes, "
                  << mib / elapsed.count() << " MiB/s through sync, " << calls << " member writes, " << bytes / calls
                  << " mean bytes\n";
        for (auto& lane : rig.simulated)
        {
            lane->data.observe_write = {};
        }
    };
    {
        auto array = rig.create(6, 64_KiB);
        array->create_volume("vol", 6);
        shora_fs fs(*array, "vol", shora_fs::mode::format, 1024, 3);
        fs.create("stream");
        fs.sync();
        if (!packet)
        {
            auto scratch = std::make_shared<v9_media>("scratch", 16_MiB);
            fs.enable_staging(std::make_shared<v9_device>(scratch, std::make_shared<simulation_scheduler>()));
            fs.enable_append_batching(true, 8_MiB, true);
            measure(fs);
        }
    }
    if (packet)
    {
        const wl::devices logs{
            std::make_shared<memory_device>(std::make_shared<media_image>("log", 4_MiB), rig.metadata.scheduler)
        };
        fence::bind(members, "vol", logs, fence::mode::single);
        session fs(members, "vol", logs, mode::writable);
        measure(fs);
        check(
            fs.stats().dirty_bytes == (packet > session::inline_limit ? 0 : packet),
            "buffered continuation stayed inline"
        );
        fs.drain();
        check(fs.read(2, (mib - 1) * 1_MiB, 1_MiB) == data, "bad stream tail");
    }
    check(bytes <= mib * 2_MiB && bytes >= (mib - 1) * 2_MiB, "unexpected member data");
    return calls;
}

// Replay the same valid overwrite twice. The second frame has correct
// inode state, generation, payload proofs and a fresh log chain. Only
// ownership distinguishes it from a newly appended identical extent.
void aliased_reference(bool installed)
{
    const images disk(true, 1_MiB, 256, {raid_layout::raid10, 4}, 4096, 128);
    byte_buffer metadata;
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        fs.truncate(2, 80_KiB);
        fs.write(2, 0, byte_buffer(80_KiB, 17));
        fs.sync();
        wl::inspect(
            disk.binding,
            disk.devices(),
            {},
            [&](const auto&, wl::operation op, auto items)
            {
                if (op == wl::operation::write)
                {
                    check(items.size() == 1, "expected a single direct reference");
                    const auto bytes = items.front().bytes;
                    metadata.assign(bytes.begin(), bytes.end());
                }
            }
        );
        if (installed)
        {
            fs.drain();
        }
    }
    {
        const session clean(disk.members(), "vol", disk.devices(), mode::read_only);
        check(clean.read(2, 0, 80_KiB) == byte_buffer(80_KiB, 17), "invalid original reference");
    }
    {
        wl::writer writer(disk.binding, disk.devices());
        const wl::item item{wl::item_type::metadata, metadata};
        writer.append(wl::operation::write, {&item, 1});
        writer.commit();
    }
    for (auto access : {mode::read_only, mode::writable})
    {
        fails(errc::corrupt, [&] { session(disk.members(), "vol", disk.devices(), access); });
    }
}

void buffered_overwrite()
{
    const images disk(false, 1_MiB, 256);
    session fs(disk.members(), "vol", disk.devices(), mode::writable);
    const auto ino = fs.create("stream").ino;
    const byte_buffer page(4_KiB, 23);
    fs.write(ino, 0, byte_buffer(64_KiB, 71), true);
    fs.write(ino, 64_KiB, page, true);
    check(fs.stats().referenced_pages == 1, "exact buffered continuation did not append");
    // The second overwrite continues the first, but both are below EOF.
    for (auto at : {8_KiB, 12_KiB, 0_KiB})
    {
        fs.write(ino, at, page, true);
        check(
            fs.stats().referenced_pages == 1 && fs.stats().dirty_bytes == 64_KiB,
            "buffered overwrite bypassed the log"
        );
    }
    fs.sync();
}

// Queue behind a pack, then let automatic repair move the band before
// the queued record retires. Its physical pin must survive submission.
void queued_pin()
{
    using namespace std::chrono_literals;
    const images disk(false, 1_MiB, 256, {raid_layout::raid5, 3}, 4096, 256);
    std::mutex mutex;
    session fs(disk.members(), "vol", disk.devices(), mode::writable);
    fs.enable_pipeline(mutex, io::backend::inline_only);
    std::unique_lock guard(mutex);
    if (fs.remap_pending())
    {
        fs.background_step(guard, 64, true);
    }
    fs.write(2, 32_KiB, byte_buffer(520_KiB, 17));
    fs.sync();
    const byte_buffer queued(80_KiB, 33);
    bool submitted = false;
    fs.background_step(
        guard,
        64,
        true,
        [&]
        {
            const std::scoped_lock lock(mutex);
            if (!std::exchange(submitted, true))
            {
                fs.write(2, 1_MiB, queued);
                check(fs.stats().queued_pages == 20, "missing queued run");
                // Keep a hot inline page so an idle turn can service repair
                // before selecting the queued reference for installation.
                fs.write(2, 1_MiB, std::span(queued).first(4_KiB));
            }
        }
    );
    fs.sync();
    check(submitted && fs.stats().referenced_pages == 20 && !fs.stats().queued_pages, "lost queued reference");
    auto& media = *disk.rig.media[0];
    const auto wp = media.zones[0].wp;
    media.corrupt(17);
    check(fs.read(2, 4096, 4096) == byte_buffer(4096, 77) && fs.read_repair_pending(), "missing repair");
    for (unsigned i = 0; i < 256 && fs.read_repair_pending(); ++i)
    {
        check(!fs.background_step(guard).edits, "retired the queued record during repair");
        std::this_thread::sleep_for(1ms);
    }
    check(!fs.read_repair_pending() && fs.read_stats().repairs[0].repaired == 1, "did not move queued band");
    check(wp && media.zones[0].wp == wp && fs.stats().referenced_pages == 20, "queued band reset before retirement");
    check(fs.read(2, 1_MiB, queued.size()) == queued, "wrong queued data after relocation");
    fs.drain();
    fs.audit();
}

void direct_counts()
{
    images disk(true, 1_MiB, 1024, {raid_layout::raid10, 4}, 4096, 256, 4, 0, false, 64_KiB);
    const byte_buffer data(1_MiB, 47);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        const auto ino = fs.create("stream").ino;
        const auto start = fs.stats();
        fs.write(ino, 0, data);
        check(
            fs.stats().visible == start.visible + 1 && !fs.stats().dirty_bytes
                && fs.stats().occupied_bytes == start.occupied_bytes + 3ULL * wl::sector_bytes,
            "direct write logged images"
        );
        check(fs.read(ino, 0, data.size()) == data, "pending direct read");
        fs.sync();
        auto hint = fs.prepare_read_hint(ino, 512_KiB, 4_KiB);
        check(static_cast<bool>(hint), "no direct read hint");
        hint();
        const auto reads = fs.read_stats().member_reads;
        check(
            fs.read(ino, 512_KiB, 4_KiB) == byte_buffer(4_KiB, 47) && fs.read_stats().member_reads == reads,
            "guarded direct member read"
        );
        const auto& scheduler = *disk.rig.metadata.scheduler;
        const auto before = scheduler.events;
        fs.write(2, 4096, byte_buffer(4096, 34));
        fs.sync();
        for (auto i = before; i < scheduler.events; ++i)
        {
            check(scheduler.trace.at(i).starts_with("log-"), "independent small sync accessed members");
        }
    }
    auto frames = 0;
    wl::inspect(
        disk.binding,
        disk.devices(),
        {},
        [&](const auto&, wl::operation op, auto items)
        {
            if (op == wl::operation::write && ++frames == 1)
            {
                check(
                    items.size() == 1 && items.front().type == wl::item_type::metadata
                        && items.front().bytes.size() < 4096,
                    "direct frame contains payload"
                );
            }
        }
    );
    check(frames == 2, "missing reference or small overwrite");
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        fs.drain();
        fs.write(3, data.size(), data);
        fs.sync();
        for (const auto& member : disk.rig.simulated)
        {
            member->data.fail_reads = true;
        }
        check(!fs.drain().appends, "direct install resubmitted data");
        for (const auto& member : disk.rig.simulated)
        {
            member->data.fail_reads = false;
        }
        fs.audit();
    }
    fence::detach(disk.members(), "vol", disk.devices());
}

void mixed_slices()
{
    images disk(false, 4_MiB, 2048, {raid_layout::raid10, 4}, 4096, 512, 4, 0, false, 64_KiB);
    byte_buffer expected(1_MiB, 17);
    const byte_buffer page(4_KiB, 31);
    const auto verify = [&](const session& fs)
    {
        check(fs.read(3, 0, 2_MiB) == expected && fs.read(6, 0, 4_KiB) == page, "wrong mixed images");
        check(!fs.stat(4) && !fs.stat(5) && fs.lookup("victim")->ino == 6, "resurrected a retired inode");
    };
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        std::mutex mutex;
        std::unique_lock guard(mutex);
        for (const auto* name : {"keep", "remove", "victim", "source"})
        {
            fs.create(name);
        }
        // Two installed singletons. Only the second is eligible for
        // the leaf rewrite when the first file also gets a reference.
        fs.write(3, 0, page);
        fs.write(6, 0, page);
        fs.drain();
        const auto clean = fs.stats();
        for (unsigned i = 3; i <= 5; ++i)
        {
            fs.write(i, 0, expected);
        }
        fs.write(3, 0, page);
        fs.write(6, 0, page);
        fs.punch_hole(3, 4_KiB, 4_KiB);
        std::ranges::copy(page, expected.begin());
        std::fill_n(expected.begin() + 4096, 4096, 0);
        fs.sync();
        const auto cut = fs.stats();
        unsigned slices = 0;
        auto between = [&]
        {
            const std::scoped_lock lock(mutex);
            const auto before = fs.stats();
            check(before.applied == clean.applied && before.referenced_pages == 3ULL * 256, "early reference credit");
            check(before.free_frames + before.visible - before.applied == clean.free_frames, "early frame credit");
            const auto usage = fs.usage();
            check(usage.used + usage.reserve <= usage.capacity, "statfs overflow during retirement");
            fails(errc::resource, [&] { fs.collect(); });
            ++slices;
            if (slices == 2)
            {
                check(fs.read(3, 0, expected.size()) == expected, "read across retirement slice");
                fs.write(3, 0, page);
                fs.punch_hole(3, 516_KiB, 4_KiB);
                std::fill_n(expected.begin() + 516_KiB, 4096, 0);
            }
            if (slices == 4)
            {
                fs.unlink("remove");
                fs.rename("source", "victim");
                fs.truncate(3, 900_KiB + 7);
                expected.resize(900_KiB + 7);
                fs.sync();
            }
            if (slices >= 5)
            {
                // The first reference has popped. Replace the suffix
                // again and extend the surviving clip chain.
                fs.write(3, 0, page);
                fs.punch_hole(3, 12_KiB, 4_KiB);
                std::fill_n(expected.begin() + 12_KiB, 4096, 0);
                verify(fs);
            }
        };
        const auto edit = fs.background_step(guard, 512, true, between);
        const auto after = fs.stats();
        check(slices >= 5 && edit.edits == 1 && edit.pages == 2, "unsliced mixed installation");
        check(after.applied == cut.visible && !after.referenced_pages, "wrong retired reference count");
        check(after.free_frames + after.visible - after.applied == clean.free_frames, "double frame credit");
        verify(fs);
        fs.sync();
    }
    session cold(disk.members(), "vol", disk.devices(), mode::writable);
    verify(cold);
    cold.drain();
    const auto end = cold.stats();
    check(
        !end.reserved_pages && !end.reserved_copies && !end.referenced_pages && end.free_frames == 16384,
        "retirement leaked credits"
    );
    verify(cold);
    cold.check();
}

void queued_stream()
{
    using namespace std::chrono_literals;
    images disk(true, 8_MiB, 4096, {raid_layout::raid10, 4}, 4096, 512, 4, 0, false, 64_KiB);
    auto lane = std::make_shared<native_io_counts>();
    disk.rig.devices[0] = std::make_shared<counted_zoned_device>(disk.rig.devices[0], lane);
    const byte_buffer chunk(1_MiB, 43);
    const byte_buffer page(4_KiB, 53);
    {
        std::mutex mutex;
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        fs.enable_pipeline(mutex);
        fs.create("stream");
        fs.drain();
        fs.write(2, 0, page);
        fs.sync();
        const auto cut = fs.stats();
        std::promise<void> entered;
        std::promise<void> release;
        const auto resume = release.get_future().share();
        std::atomic_bool first = true;
        auto& barrier = disk.rig.metadata.simulated[0]->before_barrier;
        barrier = [&]
        {
            if (first.exchange(false))
            {
                entered.set_value();
                check(resume.wait_for(10s) == std::future_status::ready, "foreground blocked by member");
            }
        };
        auto worker = std::async(
            std::launch::async,
            [&]
            {
                std::unique_lock guard(mutex);
                return fs.background_step(guard, 64, true);
            }
        );
        check(entered.get_future().wait_for(5s) == std::future_status::ready, "missing installer barrier");
        {
            const std::scoped_lock lock(mutex);
            // A request needing a drained log waits for this turn.
            fails(errc::no_space, [&] { fs.drain(); });
            // Commit an inline replacement above R before admitting
            // the queue. Its D must survive the subsequent F update.
            fs.write(2, 4_KiB, byte_buffer(4_KiB, 75));
            fs.sync();
            for (unsigned i = 0; i < 16; ++i)
            {
                check(fs.append(3, chunk) == i * 1_MiB, "queued append order");
            }
            fails(errc::no_space, [&] { fs.append(3, chunk); });
            fs.write(3, 1_MiB, page);
            check(fs.read(3, 0, chunk.size()) == chunk && fs.read(3, 1_MiB, page.size()) == page, "queued read");
            const auto pending = fs.stats();
            check(
                pending.committed == cut.committed + 1 && pending.visible == cut.visible + 18
                    && pending.queued_pages == 4096 && pending.referenced_pages == 4096 && pending.direct_retries == 1,
                "wrong reserved span"
            );
        }
        std::promise<void> syncing;
        auto sync = std::async(
            std::launch::async,
            [&]
            {
                const std::scoped_lock lock(mutex);
                syncing.set_value();
                fs.sync();
            }
        );
        syncing.get_future().wait();
        const auto held = sync.wait_for(10ms) == std::future_status::timeout;
        std::promise<void> writing;
        std::promise<void> proceed;
        const auto ready = proceed.get_future().share();
        std::atomic_bool started = false;
        std::atomic_bool stalled = false;
        lane->before_write = [&]
        {
            if (!started.exchange(true))
            {
                writing.set_value();
                stalled = ready.wait_for(10s) != std::future_status::ready;
            }
        };
        release.set_value();
        check(writing.get_future().wait_for(5s) == std::future_status::ready, "missing queued submission");
        {
            const std::scoped_lock lock(mutex);
            check(fs.stats().applied == cut.visible && fs.read(2, 0, page.size()) == page, "stale pack reader");
            check(fs.read(3, 0, chunk.size()) == chunk, "lost staged data during submission");
            fs.write(3, 1_MiB, page);
        }
        proceed.set_value();
        check(worker.get().pages == 1 && held, "sync passed a queued dependency");
        sync.get();
        lane->before_write = {};
        check(!stalled, "foreground blocked by queued submission");
        barrier = {};
        const auto end = fs.stats();
        check(
            !end.queued_pages && end.committed == end.visible && end.applied == cut.visible
                && end.free_pages + 4096 + 2 == cut.free_pages,
            "charged queued pages twice"
        );
    }
    session cold(disk.members(), "vol", disk.devices(), mode::writable);
    check(cold.read(3, 15_MiB, chunk.size()) == chunk && cold.read(3, 1_MiB, page.size()) == page, "queued replay");
    check(cold.read(2, 4_KiB, 4_KiB) == byte_buffer(4_KiB, 75), "rolled back a racing commit");
    cold.unlink("stream");
    fails(errc::resource, [&] { cold.collect(); });
    cold.drain();
    cold.check();
}

void stream_heat()
{
    images disk(false, 16_MiB, 16384, {raid_layout::raid10, 4}, 4096, 4096, 4, 0, false, 64_KiB);
    session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [] { return 100; });
    std::mutex mutex;
    std::unique_lock guard(mutex);
    const auto ino = fs.create("stream").ino;
    fs.drain();
    const byte_buffer chunk(1_MiB);
    const byte_buffer hot(4_KiB, 65);
    fs.write(2, 0, hot);
    fs.write(2, 0, hot);
    unsigned turns = 0;
    for (unsigned i = 0; i < 256; ++i)
    {
        fs.append(ino, chunk);
        if (fs.needs_service())
        {
            const auto edit = fs.background_step(guard, fs.background_budget());
            const auto s = fs.stats();
            check(edit.edits == 1 && !edit.pages && !edit.appends && edit.carried == 1, "copied stream or hot page");
            check(s.retained_bytes == 4_KiB && !s.referenced_pages && fs.read(2, 0, 4_KiB) == hot, "evicted hot page");
            ++turns;
        }
    }
    check(turns == 4 && fs.drain().pages == 1, "wrong reference sweep threshold");

    // Pause service. The hard window still includes versions hidden
    // by subsequent overwrites of the same logical megabyte.
    for (unsigned i = 0; i < 128; ++i)
    {
        fs.write(ino, 0, chunk);
    }
    const auto full = fs.stats();
    check(full.referenced_pages == 128_MiB / 4096, "reference window lost hidden writes");
    fails(errc::no_space, [&] { fs.append(ino, chunk); });
    check(fs.stats().visible == full.visible && fs.stats().free_pages == full.free_pages, "window refusal leaked");
    check(!fs.drain().pages && !fs.stats().referenced_pages, "hidden references survived drain");
}

void stream_start()
{
    images disk(false, 64_MiB, 16384, {raid_layout::raid10, 4}, 4096, 4096, 4, 0, false, 64_KiB);
    std::mutex mutex;
    session fs(disk.members(), "vol", disk.devices(), mode::writable);
    fs.enable_pipeline(mutex, io::backend::inline_only);
    std::unique_lock guard(mutex);
    const auto ino = fs.create("stream").ino;
    const byte_buffer chunk(1_MiB, 42);
    const auto before = fs.stats();
    fails(errc::no_space, [&] { fs.append(ino, chunk); });
    check(fs.stats().visible == before.visible && !fs.stats().dirty_bytes, "clean fold started an inline burst");
    check(fs.background_step(guard, fs.background_budget(), true).remap, "missing fold");
    for (unsigned i = 0; i < 160; ++i)
    {
        fs.append(ino, std::span(chunk).first(256_KiB));
    }
    check(fs.background_budget() > 128 && !fs.stats().dirty_bytes, "short reference ticket");
    fs.write(2, 0, std::span(chunk).first(4_KiB));
    const auto mixed = fs.stats();
    check(fs.background_budget() == mixed.visible - mixed.applied, "inline data cut the turn");
}

void stream_window()
{
    images disk(false, 16_MiB, 16384, {raid_layout::raid10, 4}, 4096, 4096, 4, 0, false, 64_KiB);
    const byte_buffer chunk(1_MiB, 76);
    {
        std::mutex mutex;
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        const auto ino = fs.create("stream").ino;
        for (unsigned i = 0; i < 64; ++i)
        {
            fs.write(2, i * 4_KiB, byte_buffer(4_KiB, 14));
        }
        for (unsigned i = 0; i < 128; ++i)
        {
            fs.append(ino, chunk);
        }
        fs.sync();
        fs.enable_pipeline(mutex, io::backend::inline_only);
        const std::scoped_lock guard(mutex);
        const auto before = fs.stats();
        check(fs.append(ino, chunk) == 128_MiB, "append waited for oldest reference");
        const auto after = fs.stats();
        check(
            after.applied == before.applied && after.referenced_pages == 128_MiB / 4096
                && after.dirty_bytes == before.dirty_bytes + chunk.size(),
            "reference window exceeded"
        );
        fs.close();
    }
    const images cold(disk, policy::drop_all);
    session replay(cold.members(), "vol", cold.devices(), mode::writable);
    check(replay.read(3, 128_MiB, chunk.size()) == chunk, "lost append beyond reference window");
    replay.drain();
    replay.check();
}

void soft_reserve()
{
    v9_rig rig({raid_layout::raid10, 4}, 22, 64_MiB, {4096, 32, 32, 2, 4});
    {
        auto array = rig.create(20, 64_KiB);
        array->create_volume("vol", 20);
        shora_fs fs(*array, "vol", shora_fs::mode::format, 512, 3);
        fs.create("stream");
        fs.sync();
    }
    rig.restart();
    const zoned_file_set members{rig.metadata.devices, rig.devices};
    const wl::devices logs{
        std::make_shared<memory_device>(std::make_shared<media_image>("log", 4_MiB), rig.metadata.scheduler)
    };
    fence::bind(members, "vol", logs, fence::mode::single);
    session fs(members, "vol", logs, mode::writable);
    const byte_buffer chunk(256_KiB, 61);
    const byte_buffer page(4_KiB, 81);
    check(fs.stats().free_pages == 18ULL * 64, "missing soft zone");
    for (unsigned i = 0; i < 17; ++i)
    {
        fs.append(2, chunk);
    }
    fs.write(2, 0, page);
    fails(errc::no_space, [&] { fs.append(2, chunk); });
    fs.append(2, std::span(chunk).subspan(4096));
    const auto full = fs.stats();
    check(!full.free_pages && full.reserved_pages == 1, "lost promised pack");
    fails(errc::no_space, [&] { fs.write(2, 4_KiB, page); });
    fails(errc::no_space, [&] { fs.append(2, chunk); });
    check(full.visible == fs.stats().visible && full.referenced_pages == fs.stats().referenced_pages, "refusal leaked");
    fs.sync();
    fails(errc::resource, [&] { fs.collect(); });
    fs.drain();
    check(fs.read(2, 0, page.size()) == page && !fs.stats().reserved_pages, "unfunded last inline page");
    fs.unlink("stream");
    fs.drain();
    check(fs.collect() && fs.stats().free_pages, "cannot collect retired stream");
}

void mixed_run(images& disk, history& expected)
{
    auto m = expected.cuts.front();
    session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
    // Both edges are inline. Split the reference with another image.
    const byte_buffer data(80_KiB, 37);
    const byte_buffer page(4_KiB, 19);
    fs.write(2, 1, data);
    m.write(2, 1, data);
    expected.cuts.push_back(m);
    fs.write(2, 16_KiB, page);
    m.write(2, 16_KiB, page);
    expected.cuts.push_back(m);
    fs.sync();
    expected.ack = m.lsn;
    const auto step = fs.drain_step(64, true);
    check(step.pages == 3 && step.edits == 1 && step.appends == 1, "split mixed checkpoint");
}

void queued_run(images& disk, history& expected)
{
    auto m = expected.cuts.front();
    std::mutex mutex;
    session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
    fs.enable_pipeline(mutex, io::backend::inline_only);
    std::unique_lock guard(mutex);
    if (fs.remap_pending())
    {
        fs.background_step(guard, 64, true);
    }
    auto put = [&](std::size_t at, const byte_buffer& data)
    {
        fs.write(2, at, data);
        m.write(2, at, data);
    };
    put(0, byte_buffer(520_KiB, 32));
    put(0, byte_buffer(4_KiB, 71));
    expected.cuts.push_back(m);
    fs.sync();
    expected.ack = m.lsn;
    bool queued = false;
    fs.background_step(
        guard,
        64,
        true,
        [&]
        {
            const std::scoped_lock lock(mutex);
            if (!queued)
            {
                put(1, byte_buffer(72_KiB, 13));
                put(80_KiB, byte_buffer(96_KiB, 25));
                put(80_KiB, byte_buffer(96_KiB, 26));
                check(fs.stats().queued_pages == 65, "missing queued dependency");
                queued = true;
            }
        }
    );
    check(queued && fs.stats().committed == expected.ack, "pending group committed at release");
    expected.cuts.push_back(m);
    fs.sync();
    expected.ack = m.lsn;
}
} // namespace

void logged_mixed_tests()
{
    if (!per_request_durability)
    {
        mixed_slices();
        queued_stream();
        stream_heat();
        stream_start();
        stream_window();
        soft_reserve();
    }
}

void logged_mixed_cuts(bool mirror)
{
    if (!per_request_durability)
    {
        for (auto run : {mixed_run, queued_run})
        {
            const images base(mirror, 128_KiB, 128, {raid_layout::raid10, 4}, 4096, 128, 4, 0, false, 64_KiB);
            images control(base, policy::drop_all);
            history expected(base);
            run(control, expected);
            const auto sites = control.rig.metadata.scheduler->events;
            std::cout << sites << " mixed persistence sites\n";
            enumerate(base, history(base), sites, run, direct_recovery);
        }
    }
}

void logged_direct_tests()
{
    if (!per_request_durability)
    {
        buffered_overwrite();
        aliased_reference(false);
        aliased_reference(true);
        queued_pin();
        direct_counts();
        direct_close();
        direct_failure();
        direct_orphan();
        direct_overlap();
        const auto commands = direct_stream(0);
        for (const auto size : {1_MiB, 128_KiB, 64_KiB})
        {
            const auto calls = direct_stream(size);
            check(calls * 10 <= commands * 11 && calls * 10 >= commands * 9, "unexpected command count");
        }
        direct_full();
        for (const auto layout : direct_layouts)
        {
            for (const auto unit : {4_KiB, 64_KiB})
            {
                direct_mixed(layout, unit);
            }
        }
    }
}

void logged_direct_cuts(unsigned layout)
{
    if (!per_request_durability)
    {
        for (const auto unit : {4_KiB, 64_KiB})
        {
            const images base(true, 128_KiB, 16, {direct_layouts.at(layout), 4}, 4096, 128, 4, 0, false, unit);
            images control(base, policy::drop_all);
            history expected(base);
            direct_run(control, expected);
            const auto sites = control.rig.metadata.scheduler->events;
            std::cout << unit << " byte units, " << sites << " direct persistence sites\n";
            enumerate(base, history(base), sites, direct_run, direct_recovery);
        }
    }
}

void logged_step_tests()
{
    if (!per_request_durability)
    {
        stale_replica();
        large_root();
        physical_claims();
        sparse_namespace();
        directory_work();
        removal_work();
        sparse_allocation();
        step_namespace();
        namespace_backlog();
        ordinary_arena();
        shared_paths();
        serial_zones();
        foreign_zones(false);
        foreign_zones(true);
        available_space();
        retained_writes();
        random_batches();
        backlog_step();
        const auto full = step_measurement(0);
        check(step_measurement(12) < full, "narrow steps increased member writes");
        check(step_measurement(session::batch_pages) < full, "default steps increased member writes");
        partial_stripes();
        service_work();
        batch_triggers();
        step_age();
        widest_step();
        bad_copy();
        uncovered_source(false);
        uncovered_source(true);
        damaged_leg(0);
        damaged_leg(1);
        covered_page();
        random_steps(false);
        random_steps(true);
        pending_clip();
        clip_slices();
        random_overlap();
        for (bool fail : {false, true})
        {
            overlap_error(fail);
            group_commit(fail);
        }
    }
}

void logged_arena_tests()
{
    if (!per_request_durability)
    {
        for (const auto arena : {32U, 48U, 64U, 96U, 160U})
        {
            for (unsigned seed = 0; seed < 2; ++seed)
            {
                tight_arenas(arena, 53 + seed, 0);
            }
        }
        tight_arenas(256, 53, 24);
        tight_arenas(512, 54, 24);
    }
}

void logged_step_cuts(bool mirror)
{
    if (!per_request_durability)
    {
        zone_cuts(mirror);
        range_cuts(mirror);
        overlap_cuts(mirror);
        if (mirror)
        {
            buffered_cuts();
        }
        batch_cuts(mirror);
        step_cuts(mirror, false);
        step_cuts(mirror, true);
    }
}

void logged_drain_tests()
{
    if (per_request_durability)
    {
        return;
    }
    shifted_install();
    read_cost(128);
    read_cost(2048);
    delayed_damage();
    interrupted_verification();
    for (const std::size_t length : {1U, 4097U, 21504U})
    {
        silent_damage(length, {raid_layout::mirror, 2}, 512);
        silent_damage(length, {raid_layout::raid5, 3}, 4096);
        silent_damage(length, {raid_layout::raid6, 5}, 4096);
    }
    mixed_writes();
    for (bool mirror : {false, true})
    {
        reuse(mirror);
    }
    {
        const images disk(false, 512_KiB);
        model m(disk);
        wrap(disk, m, 17);
        check(m.lsn > 16384, "short lifetime regression");
        m.verify(session(disk.members(), "vol", disk.devices(), mode::writable));
        fence::detach(disk.members(), "vol", disk.devices());
        ordinary(disk, m);
    }
    dense_arena();
    for (auto layout : {raid_layout::raid5, raid_layout::raid6, raid_layout::raid10})
    {
        split_extents({layout, 4});
    }
    placements(false);
    placements(true);
    const images disk(true, 512_KiB);
    model m(disk);
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        fs.truncate(2, 4101);
        m.resize(2, 4101);
        fs.truncate(2, 10_KiB);
        m.resize(2, 10_KiB);
        const auto clipped = fs.drain();
        check(clipped.edits == 1 && !clipped.pages, "clean boundary copied");
        m.verify(fs);
        fs.write(2, 4107, byte_buffer(5, 44));
        m.write(2, 4107, byte_buffer(5, 44));
        fs.drain();
        fs.create("victim");
        m.add("victim", 1, false, {0, 0, 0600});
        fs.write(3, 0, byte_buffer(13, 90));
        m.write(3, 0, byte_buffer(13, 90));
        fs.drain();
        fs.rename("base", "victim");
        m.move(2, 1, "victim");
        fs.create("base");
        m.add("base", 1, false, {0, 0, 0600});
        fs.sync();
    }
    rejects([&] { fence::detach(disk.members(), "vol", disk.devices()); });
    {
        session fs(disk.members(), "vol", disk.devices(), mode::writable);
        m.verify(fs);
        check(!fs.drain().pages, "rename copied data");
    }
    fence::detach(disk.members(), "vol", disk.devices());
    ordinary(disk, m);
}

static bool publication(const std::string& event)
{
    return event == "log-0:fua:3072" || event == "log-0:fua:7168";
}

void logged_drain_cuts(bool mirror, bool detach)
{
    if (per_request_durability)
    {
        return;
    }
    if (!detach)
    {
        last_page_cuts(mirror);
    }
    // 512-byte stripes give a ticket eight pages. Cross the boundary
    // inside a log group, then clip a dirty page of the first batch.
    // One active stream also forces a retry on an advanced physical
    // pointer to remap the already populated band.
    images seeded(mirror, 256_KiB, 128, {raid_layout::mirror, 2}, 512, 32, 2);
    history expected(seeded);
    wrap(seeded, expected.cuts.front(), 3);
    exercise(seeded, expected);
    // The first batch ends exactly at this older, otherwise valid head.
    const images earlier(seeded, policy::drop_all);
    bool checked_required = false;
    auto m = expected.cuts.back();
    {
        session fs(seeded.members(), "vol", seeded.devices(), mode::writable, {}, [&] { return 101 + m.lsn; });
        fs.write(7, 8192, byte_buffer(16_KiB, 55));
        m.write(7, 8192, byte_buffer(16_KiB, 55));
        fs.truncate(5, 4097);
        m.resize(5, 4097);
        fs.truncate(5, 12_KiB);
        m.resize(5, 12_KiB);
        fs.sync();
    }
    auto pending = m;
    pending.write(7, pending.data.at(7).size(), byte_buffer(3, 91));
    if (detach)
    {
        install(seeded, pending);
    }
    const images base(seeded, policy::drop_all);
    auto run = [&](images& disk)
    {
        if (detach)
        {
            fence::detach(disk.members(), "vol", disk.devices());
        }
        else
        {
            install(disk, pending);
        }
    };
    images control(base, policy::drop_all);
    run(control);
    const auto events = control.rig.metadata.scheduler->events;
    check(events > 0, "no logged events");
    if (!detach)
    {
        // The first pair commits the pending user group. Interrupt the
        // first floor update around its first pair, then cut recovery
        // itself before proceeding with the next write and drain.
        const auto& trace = control.rig.metadata.scheduler->trace;
        const auto commit = std::ranges::find_if(trace, publication);
        check(commit != trace.end(), "missing initial sync");
        const auto floor = std::find_if(commit + 1, trace.end(), publication);
        check(floor != trace.end(), "missing floor phase");
        for (auto fault : {fault_kind::crash_before, fault_kind::crash_after})
        {
            images live(base, policy::drop_all);
            const auto site = static_cast<std::size_t>(floor - trace.begin());
            live.rig.metadata.scheduler->plan = fault_plan{site, fault};
            try
            {
                run(live);
                check(false, "missed floor cut");
            }
            catch (const power_cut_event&)
            {
                check(live.rig.metadata.scheduler->events == site + 1, "wrong floor cut");
            }
            const images interrupted(live, policy::drop_all);
            history committed(interrupted);
            committed.cuts = {pending};
            committed.ack = pending.lsn;
            auto resume = [](images& disk, history& want)
            {
                const session fs(disk.members(), "vol", disk.devices(), mode::writable);
                want.verify(fs);
                const auto head = wl::inspect(disk.binding, disk.devices());
                check(head.selected.floor.lsn == fs.stats().applied, "writable open left F behind");
            };
            images repaired(interrupted, policy::drop_all);
            resume(repaired, committed);
            const auto repairs = repaired.rig.metadata.scheduler->events;
            std::cout << repairs << " floor recovery sites, " << repairs * 16 << " images\n";
            enumerate(
                interrupted,
                committed,
                repairs,
                resume,
                [](images& disk, const history& want) { finish(disk, want.cuts.front(), want.cuts.front(), false); }
            );
        }
    }
    std::cout << events << " sites, " << events * 16 << " images\n";
    for (std::size_t site = 0; site < events; ++site)
    {
        for (auto fault : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
        {
            images live(base, policy::drop_all);
            auto& scheduler = *live.rig.metadata.scheduler;
            constexpr std::array<std::size_t, 6> tears{7, 128, 511, 1024, 4095, 8180};
            scheduler.plan = fault_plan{site, fault, tears[site % tears.size()]};
            try
            {
                run(live);
                check(false, "missed drain cut");
            }
            catch (const power_cut_event&)
            {
                check(scheduler.events == site + 1, "wrong drain cut");
            }
            for (auto how : {policy::drop_all, policy::persist_all, policy::prefix, policy::random_subset})
            {
                images cold(live, how, site * 59 + 13);
                if (!detach && !checked_required)
                {
                    const session fs(cold.members(), "vol", cold.devices(), mode::read_only);
                    if (fs.stats().applied == expected.ack)
                    {
                        // H alone would accept this rollback. R must reject it.
                        fails(
                            errc::corrupt,
                            [&] { session(cold.members(), "vol", earlier.devices(), mode::read_only); }
                        );
                        checked_required = true;
                    }
                }
                finish(cold, m, pending, detach);
            }
        }
    }
    check(detach || checked_required, "no intermediate HDD root observed");
}

void logged_session_cuts(bool mirror)
{
    if (per_request_durability)
    {
        return;
    }
    const images base(mirror);
    history complete(base);
    wrap(base, complete.cuts.front(), 3);
    complete.ack = complete.cuts.front().lsn;
    const auto wrapped = complete;
    images control(base, policy::drop_all);
    exercise(control, complete);
    const auto& trace = control.rig.metadata.scheduler->trace;
    const auto first = std::ranges::find_if(trace, publication);
    check(first != trace.end(), "missing log commit");
    const auto head = std::find_if(first + 1, trace.end(), publication);
    check(head != trace.end(), "missing second commit");
    const auto events = trace.size();
    auto start = wrapped;
    images split(base, policy::drop_all);
    const auto site = static_cast<std::size_t>(head - trace.begin());
    recover(control, complete);
    // Only the first record of the new pair survives.
    split.rig.metadata.scheduler->plan = fault_plan{site, fault_kind::torn, wl::sector_bytes};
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
    enumerate(base, wrapped, events, exercise);
    enumerate(split, start, repair_events, reopen);
}

void logged_session_tests()
{
    if (per_request_durability)
    {
        return;
    }
    sparse_steps();
    suffix_holes();
    exchange_cycles();
    mounted_operations();
    image_refill();
    cold_split();
    refusals();
    degraded_copy();
    data_credits();
    dirty_shrink();
    untouched_links();
    group_limit();
    damaged_body();
    last_copy();
    exhaustion(false);
    exhaustion(true);
}
} // namespace tau::shora::test
