#include <tau/shora/fs/logged_session.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <condition_variable>
#include <future>
#include <iostream>
#include <numeric>
#include <random>

namespace tau::shora::test
{
namespace
{
using namespace std::chrono_literals;
using session = logged_session;
constexpr auto page = 4_KiB, unit = 64_KiB;

byte_buffer payload(std::size_t at, std::size_t size)
{
    byte_buffer data(size);
    for (std::size_t i = 0; i < size; i += page)
    {
        data[i] = static_cast<std::uint8_t>((at + i) / page);
        data[i + 1] = static_cast<std::uint8_t>((at + i) / 1_MiB);
    }
    return data;
}

struct fixture
{
    v9_rig rig;
    write_log::devices logs{};
    std::array<std::shared_ptr<v9_media>, 2> media{};
    std::array<std::shared_ptr<native_io_counts>, 4> lanes{};
    std::uint64_t ino;

    explicit fixture(std::size_t size, physical_geometry geometry = hc620_geometry)
        : rig({raid_layout::raid10, 4}, 12, 32_MiB, geometry)
    {
        {
            auto array = rig.create(8, unit);
            array->create_volume("files", 8);
            shora_fs fs(*array, "files", shora_fs::mode::format, 512, 3);
            ino = fs.create("large").ino;
            for (std::size_t at = 0; at < size; at += 1_MiB)
            {
                fs.write(ino, at, payload(at, std::min(size - at, 1_MiB)));
            }
            fs.sync();
            array->close();
        }
        rig.restart();
        for (unsigned i = 0; i < logs.size(); ++i)
        {
            media[i] = std::make_shared<v9_media>("log-" + std::to_string(i), 4_MiB);
            logs[i] = std::make_shared<v9_device>(media[i], rig.metadata.scheduler);
        }
        write_log_fence::bind(members(), "files", logs, write_log_fence::mode::mirror);
        for (unsigned i = 0; i < lanes.size(); ++i)
        {
            lanes[i] = std::make_shared<native_io_counts>();
            rig.devices[i] = std::make_shared<counted_zoned_device>(rig.devices[i], lanes[i]);
        }
    }

    zoned_file_set members() const
    {
        return {rig.metadata.devices, rig.devices};
    }

    // A crash discards every volatile write, including pending log bodies.
    void recover(const byte_buffer& expected, std::uint64_t size) const
    {
        auto cold = rig.fork(power_cut_policy::drop_all);
        write_log::devices copies{};
        for (unsigned i = 0; i < copies.size(); ++i)
        {
            copies[i] = std::make_shared<v9_device>(std::make_shared<v9_media>(*media[i]), cold.metadata.scheduler);
        }
        const zoned_file_set group{cold.metadata.devices, cold.devices};
        for (auto mode : {session::mode::read_only, session::mode::writable})
        {
            session replay(group, "files", copies, mode);
            check(replay.read(ino, 0, page) == expected && replay.read(ino, size, page).empty(), "bad replay");
            check(!replay.prepare_read_hint(ino, size, page), "replay ignored EOF");
        }
    }

    session open()
    {
        for (auto& lane : lanes)
        {
            *lane = {};
        }
        return {members(), "files", logs, session::mode::writable};
    }
};

// Replay the same sixteen outstanding requests as the ordinary guard.
// Choose among the oldest four each time the guard becomes available.
void scan(fixture& disk)
{
    auto fs = disk.open();
    std::mt19937 rng(620); // NOLINT(bugprone-random-generator-seed) Fixed arrival order.
    std::vector<unsigned> queue(16);
    std::iota(queue.begin(), queue.end(), 0U);
    unsigned next = 16;
    while (!queue.empty())
    {
        const auto it = queue.begin() + static_cast<std::ptrdiff_t>(rng() % std::min<std::size_t>(4, queue.size()));
        const auto at = *it * 1_MiB;
        queue.erase(it);
        check(fs.read(disk.ino, at, 1_MiB) == payload(at, 1_MiB), "logged scan mismatch");
        if (next < 256)
        {
            queue.push_back(next++);
        }
    }
    std::size_t calls = 0;
    std::size_t bytes = 0;
    for (const auto& lane : disk.lanes)
    {
        std::cout << "  mirror member commands " << lane->reads << " bytes " << lane->read << '\n';
        calls += lane->reads;
        bytes += lane->read;
        check(lane->read >= 40_MiB, "idle mirror in logged scan");
    }
    check(calls < 256 && bytes == 256_MiB, "lost queued scan refills");
}

void points(fixture& disk, bool parallel, bool pairs)
{
    auto fs = disk.open();
    std::mutex guard;
    std::mutex mutex;
    std::condition_variable ready;
    const unsigned target = parallel ? 4 : 1;
    unsigned arrived = 0;
    unsigned next = 0;
    bool stalled = false;
    for (auto& lane : disk.lanes)
    {
        lane->before_read = [&]
        {
            std::unique_lock lock(mutex);
            if (arrived < target)
            {
                ++arrived;
                ready.notify_all();
                if (!ready.wait_for(lock, 10s, [&] { return arrived == target || stalled; }))
                {
                    stalled = true;
                    ready.notify_all();
                }
            }
        };
    }
    const auto worker = [&]
    {
        for (;;)
        {
            std::unique_lock lock(guard);
            if (next == 32)
            {
                return;
            }
            const auto i = next++;
            const auto at = ((pairs ? i / 2 : i) * 61 % 1024) * unit + i % 16 * page;
            if (parallel)
            {
                if (auto hint = fs.prepare_read_hint(disk.ino, at, page))
                {
                    lock.unlock();
                    hint();
                    lock.lock();
                }
            }
            check(fs.read(disk.ino, at, page) == payload(at, page), "logged point mismatch");
        }
    };
    std::array<std::future<void>, 4> tasks;
    for (auto& task : tasks)
    {
        task = std::async(std::launch::async, worker);
    }
    for (auto& task : tasks)
    {
        task.get();
    }
    std::size_t calls = 0;
    std::size_t bytes = 0;
    for (const auto& lane : disk.lanes)
    {
        calls += lane->reads;
        bytes += lane->read;
    }
    std::cout << "  depth 32 parallel " << parallel << " pairs " << pairs << " commands " << calls << " bytes " << bytes
              << " simultaneous " << arrived << '\n';
    check(!stalled && arrived == target, "serialized logged hints");
    check(calls == (pairs ? 16U : 32U) && bytes == calls * unit, "logged point amplification");
}

void sync_counts(fixture& disk, session& fs)
{
    const auto& trace = disk.rig.metadata.scheduler->trace;
    const auto start = trace.size();
    for (const auto& metadata : disk.rig.metadata.simulated)
    {
        metadata->reads = 0;
    }
    std::size_t calls = 0;
    std::size_t bytes = 0;
    for (auto& leg : disk.logs)
    {
        std::static_pointer_cast<v9_device>(leg)->observe_write = [&](auto, auto n)
        {
            ++calls;
            bytes += n;
        };
    }
    for (unsigned i = 0; i < 32; ++i)
    {
        fs.write(disk.ino, i * unit, byte_buffer(page, 77));
        fs.sync();
    }
    unsigned flushes = 0;
    unsigned fua = 0;
    for (const auto& op : std::span(trace).subspan(start))
    {
        check(op.starts_with("log-"), "foreground write touched HDD");
        flushes += op.ends_with(":flush");
        fua += op.find(":fua:") != std::string::npos;
    }
    std::cout << "  32 synced overwrites, log writes " << calls << " bytes " << bytes << " flushes " << flushes
              << " FUA " << fua << '\n';
    check(calls == 194 && bytes == 1056768 && flushes == 64 && fua == 128, "foreground log I/O changed");
    for (const auto& metadata : disk.rig.metadata.simulated)
    {
        check(!metadata->reads, "foreground metadata read");
    }
    for (const auto& lane : disk.lanes)
    {
        check(!lane->reads, "foreground data read");
    }
    for (auto& leg : disk.logs)
    {
        std::static_pointer_cast<v9_device>(leg)->observe_write = {};
    }
}

// Stop the first member command before the simulator lock. Other
// operations (including verification of the same member) can proceed.
void during_fill(fixture& disk, std::function<void()> hint, const std::function<void()>& race)
{
    check(static_cast<bool>(hint), "expected a cold logged hint");
    std::promise<void> entered;
    std::promise<void> release;
    auto resume = release.get_future();
    std::atomic<bool> first = true;
    bool stalled = false;
    for (auto& lane : disk.lanes)
    {
        lane->before_read = [&]
        {
            if (first.exchange(false))
            {
                entered.set_value();
                stalled = resume.wait_for(10s) != std::future_status::ready;
            }
        };
    }
    auto pending = std::async(std::launch::async, std::move(hint));
    check(entered.get_future().wait_for(10s) == std::future_status::ready, "no member read");
    race();
    release.set_value();
    pending.get();
    for (auto& lane : disk.lanes)
    {
        lane->before_read = {};
    }
    check(!stalled, "request waited for a member read");
}

void intervals()
{
    fixture disk(1_MiB);
    auto fs = disk.open();
    const auto ino = disk.ino;
    const auto warm = [&](auto id, auto at)
    {
        auto hint = fs.prepare_read_hint(id, at, page);
        check(static_cast<bool>(hint), "expected a cold proof");
        hint();
    };
    // Even after consecutive misses, the guarded proof check must
    // not train a speculative window or issue another member read.
    for (auto at = 0_KiB; at < 6 * unit; at += unit)
    {
        warm(ino, at);
        const auto calls = fs.read_stats().member_reads;
        check(fs.read(ino, at, page) == payload(at, page), "wrong adjacent page");
        check(fs.read_stats().member_reads == calls, "guarded read-ahead");
    }
    for (const auto& lane : disk.lanes)
    {
        lane->bad_shard = true;
    }
    const auto before = fs.read_stats();
    warm(ino, 8 * unit);
    check(fs.read_stats().prefetched == before.prefetched, "cached corrupt hint");
    for (const auto& lane : disk.lanes)
    {
        lane->bad_shard = false;
    }
    check(fs.read(ino, 8 * unit, page) == payload(8 * unit, page), "bad hint defeated retry");

    const auto filled = fs.read_stats().prefetched;
    for (auto at = 10 * unit; at < 14 * unit; at += unit)
    {
        check(fs.read(ino, at, unit) == payload(at, unit), "short scan mismatch");
    }
    check(fs.read_stats().prefetched > filled, "point fills disabled short sequential scans");

    // Place a run one page into a stripe. A long run cuts its proofs at
    // the shards. A short one has a single proof, and both shards have
    // to be filled before re-entering the guard.
    const auto place = [&](const char* name, std::uint64_t size)
    {
        fs.write(ino, 1_MiB, byte_buffer(page, 7));
        const auto file = fs.create(name).ino;
        for (auto at = 0_KiB; at < size; at += page)
        {
            fs.write(file, at, payload(at, page));
        }
        fs.drain();
        return file;
    };
    const auto shifted = place("shifted", 2 * unit - page);
    const auto first = fs.read_stats().member_reads;
    warm(shifted, 0);
    check(fs.read_stats().member_reads == first + 1, "long run filled a neighbouring shard");
    check(!fs.prepare_read_hint(shifted, 14 * page, page), "missed the end of a shifted shard");
    warm(shifted, 15 * page);
    check(fs.read(shifted, 0, page) == payload(0, page), "wrong shifted proof");
    check(fs.read(shifted, unit - page, page) == payload(unit - page, page), "wrong second proof");
    check(fs.read_stats().member_reads == first + 2, "missed a shifted shard");
    const auto next = place("crossing", unit);
    place("filler", unit); // Seal the stripe.
    const auto start = fs.read_stats().member_reads;
    warm(next, 0);
    check(fs.read_stats().member_reads == start + 2, "missed a crossing shard");
    check(fs.read(next, 0, page) == payload(0, page), "wrong crossing proof");
    check(fs.read_stats().member_reads == start + 2, "guarded crossing read");
}

void overlays()
{
    fixture disk(1_MiB);
    auto fs = disk.open();
    const auto ino = disk.ino;
    auto hint = [&](auto at) { return fs.prepare_read_hint(ino, at, page); };
    check(!hint(1) && !hint(1_MiB) && !fs.prepare_read_hint(ino, 0, page * 2), "invalid hint");
    const byte_buffer newer(page, 45);
    during_fill(
        disk,
        hint(0),
        [&]
        {
            fs.write(ino, 0, newer);
            check(!hint(0) && fs.read(ino, 0, page) == newer, "pending overwrite missed");
            fs.sync();
            check(!hint(0) && fs.stats().committed == fs.stats().visible, "lost synced overlay");
        }
    );
    check(fs.read(ino, 0, page) == newer, "stale overwrite");
    during_fill(disk, hint(unit), [&] { fs.punch_hole(ino, unit, page); });
    check(!hint(unit) && fs.read(ino, unit, page) == byte_buffer(page), "stale punched page");
    during_fill(disk, hint(4 * unit), [&] { fs.truncate(ino, 4 * unit); });
    check(!hint(4 * unit) && fs.read(ino, 4 * unit, page).empty(), "stale EOF");
    fs.truncate(ino, 1_MiB);
    check(!hint(5 * unit) && fs.read(ino, 4 * unit, page) == byte_buffer(page), "stale regrowth");
    during_fill(
        disk,
        hint(2 * unit),
        [&]
        {
            fs.unlink("large");
            const auto other = fs.create("large").ino;
            fs.write(other, 2 * unit, newer);
            check(fs.read(other, 2 * unit, page) == newer, "recreated inode");
        }
    );
    rejects([&] { fs.read(ino, 2 * unit, page); });
}

void checkpoint()
{
    fixture disk(1_MiB);
    auto fs = disk.open();
    const auto ino = disk.ino;
    const byte_buffer installed(page, 71);
    const byte_buffer racing(page, 72);
    std::mutex mutex;
    std::unique_lock guard(mutex);
    fs.write(ino, 0, installed);
    std::function<void()> late;
    // Prepare another cold read using the temporary tree during
    // checkpoint I/O. Delay submission past retirement of that tree.
    disk.rig.metadata.simulated[0]->before_write = [&]
    {
        if (late)
        {
            return;
        }
        const std::scoped_lock lock(mutex);
        check(!fs.prepare_read_hint(ino, 0, page) && fs.read(ino, 0, page) == installed, "install cut hidden");
        late = fs.prepare_read_hint(ino, 5 * unit, page);
        check(static_cast<bool>(late), "no hint during installation");
        fs.write(ino, 0, racing);
        fs.sync();
    };
    during_fill(
        disk,
        fs.prepare_read_hint(ino, 3 * unit, page),
        [&]
        {
            check(fs.background_step(guard, 1, true).pages == 1 && late, "missing checkpoint");
            disk.rig.metadata.simulated[0]->before_write = {};
            check(fs.read(ino, 0, page) == racing, "rebase retired a newer image");
            check(fs.background_step(guard, 1, true).pages == 1, "second installation");
            fs.truncate(ino, 5 * unit);
            fs.sync();
            fs.write(ino, 0, installed); // uncommitted at the cut
            disk.recover(racing, 5 * unit);
        }
    );
    const auto calls = fs.read_stats().member_reads;
    check(fs.read(ino, 3 * unit, page) == payload(3 * unit, page), "wrong bytes across checkpoint");
    check(fs.read_stats().member_reads == calls, "lost fill across reader switch");
    guard.unlock();
    late();
    guard.lock();
    check(fs.read(ino, 5 * unit, page).empty(), "retired reader defeated truncate");
}

void remap()
{
    fixture disk(1_MiB);
    // A torn append left one member ahead of the sealed prefix.
    const auto& dev = disk.rig.devices.front();
    const auto wp = dev->report_zone(0).wp;
    dev->write(wp, byte_buffer(unit, 33));
    dev->flush();
    auto fs = disk.open();
    const auto ino = disk.ino;
    const byte_buffer newer(page, 39);
    fs.write(ino, 0, newer);
    fs.sync();
    std::mutex mutex;
    std::unique_lock guard(mutex);
    during_fill(
        disk,
        fs.prepare_read_hint(ino, 2 * unit, page),
        [&]
        {
            check(fs.background_step(guard, 1, true).remap, "missing recovery remap");
            auto step = fs.background_step(guard, 1, true);
            for (unsigned i = 0; i < 8 && step.remap; ++i)
            {
                step = fs.background_step(guard, 1, true);
            }
            check(step.pages == 1, "stalled after remap");
            check(dev->report_zone(0).wp == wp + unit, "reclaimed pinned remap source");
            disk.recover(newer, 1_MiB);
        }
    );
    const auto calls = fs.read_stats().member_reads;
    check(fs.read(ino, 2 * unit, page) == payload(2 * unit, page), "bad remapped data");
    check(fs.read_stats().member_reads > calls, "hit old remap source");
}

void relocation(bool direct)
{
    // One full logical zone. Move its last quarter and release it
    // while a reader still holds the old physical band.
    fixture disk(direct ? 0 : 2_MiB, {4096, 256, 256, 0, 0});
    auto fs = disk.open();
    const auto ino = disk.ino;
    constexpr auto start = 1536_KiB;
    if (direct)
    {
        fs.write(ino, 0, payload(0, 1_MiB));
        fs.write(ino, 1_MiB, payload(1_MiB, 1_MiB));
    }
    fs.punch_hole(ino, 0, start);
    if (direct)
    {
        fs.sync();
    }
    else
    {
        fs.drain();
    }
    during_fill(
        disk,
        fs.prepare_read_hint(ino, start, page),
        [&]
        {
            if (direct)
            {
                // This fill obtained its band pin via the reference,
                // before the mapping became part of the base tree.
                rejects([&] { fs.collect(); });
                fs.drain();
            }
            check(fs.collect(), "no logged GC victim");
            const auto stats = fs.usage();
            check(stats.resets == 1 && stats.relocated == 512_KiB, "expected relocation and reset");
            check(disk.rig.devices.front()->report_zone(0).wp != 0, "reset a pinned band");
        }
    );
    const auto before = fs.read_stats().member_reads;
    check(fs.read(ino, start, page) == payload(start, page), "bad relocated data");
    check(fs.read_stats().member_reads > before, "hit retired band");
    bool reset = false;
    disk.lanes.front()->before_manage = [&](auto zone, auto op) { reset |= zone == 0 && op == zone_op::reset; };
    fs.zero_range(ino, 0, 2_MiB, true);
    fs.write(ino, 0, byte_buffer(page, 31));
    fs.drain();
    disk.lanes.front()->before_manage = {};
    check(reset, "no physical reset after pin release");
    check(fs.read(ino, 0, page) == byte_buffer(page, 31), "wrong bytes after reuse");
}
} // namespace

void logged_read_tests()
{
    if (!per_request_durability)
    {
        intervals();
        overlays();
        checkpoint();
        remap();
        relocation(false);
        relocation(true);
        fixture disk(256_MiB);
        scan(disk);
        points(disk, false, false);
        points(disk, false, true);
        points(disk, true, false);
        auto fs = disk.open();
        during_fill(disk, fs.prepare_read_hint(disk.ino, 0, page), [&] { sync_counts(disk, fs); });
        check(fs.read(disk.ino, 0, page) == byte_buffer(page, 77), "synced overwrite lost");
    }
}
} // namespace tau::shora::test
