#include <tau/shora/fs/logged_session.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <iostream>
#include <numeric>
#include <random>
#include <set>
#include <thread>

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

    explicit fixture(std::size_t size, physical_geometry geometry = hc620_geometry, bool grouped = false)
        : rig({raid_layout::raid10, 4}, 12, grouped ? 512_MiB : 32_MiB, geometry)
    {
        {
            auto array = rig.create(8, unit);
            array->create_volume("files", 8);
            shora_fs fs(*array, "files", shora_fs::mode::format, grouped ? 49152 : 512, 3);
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
            media[i] = std::make_shared<v9_media>("log-" + std::to_string(i), grouped ? 4_GiB : 4_MiB);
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

    session open(logged_index_cache cache = {})
    {
        for (auto& lane : lanes)
        {
            *lane = {};
        }
        return {members(), "files", logs, session::mode::writable, {}, shora_fs::unix_ns, 0, cache};
    }
};

// The sparse device serializes its media and pending writes. Opt into
// concurrent reads for these logs only. Inject damage after the read so
// the installer and subsequent integrity checks still see honest media.
struct test_leg final : storage_device
{
    std::shared_ptr<storage_device> device;
    bool fail = false, corrupt = false;
    std::function<void()> fetched{};

    explicit test_leg(std::shared_ptr<storage_device> source)
        : device(std::move(source))
    {
    }

    const std::string& identity() const override
    {
        return device->identity();
    }

    std::uint64_t size() const override
    {
        return device->size();
    }

    std::uint32_t physical_block_size() const override
    {
        return device->physical_block_size();
    }

    bool concurrent_reads() const override
    {
        return true;
    }

    void write(std::uint64_t at, std::span<const std::uint8_t> bytes) override
    {
        device->write(at, bytes);
    }

    void write_fua(std::uint64_t at, std::span<const std::uint8_t> bytes) override
    {
        device->write_fua(at, bytes);
    }

    void flush() override
    {
        device->flush();
    }

    byte_buffer read(std::uint64_t at, std::size_t size) const override
    {
        require(!fail, errc::io, "failed test leg");
        auto bytes = device->read(at, size);
        if (corrupt)
        {
            bytes.at(page / 2) ^= 1;
        }
        if (fetched)
        {
            fetched();
        }
        return bytes;
    }
};

struct ring_fixture : fixture
{
    std::shared_ptr<test_leg> first = std::make_shared<test_leg>(logs[0]);
    std::shared_ptr<test_leg> second = std::make_shared<test_leg>(logs[1]);

    ring_fixture()
        : fixture(1_MiB)
    {
        logs = {first, second};
    }

    void install(session& fs) const
    {
        while (fs.stats().visible != fs.stats().applied)
        {
            const auto step = fs.drain_step(64, true);
            check(step.edits || step.remap || step.fold, "stalled image installation");
        }
    }

    void seed(session& fs) const
    {
        fs.cache_installed(page);
        for (unsigned i = 0; i < 64; ++i)
        {
            fs.write(ino, i * page, byte_buffer(page, i + 1));
        }
        install(fs);
    }
};

void installed_log_reads()
{
    ring_fixture disk;
    auto fs = disk.open();
    const auto ino = disk.ino;
    disk.seed(fs);
    const auto read = [&](unsigned i, bool ram, bool success)
    {
        auto image = fs.prepare_image(ino, i * page);
        check(image && image->resident() == ram, "wrong installed source");
        image->fetch();
        const auto got = image->finish();
        check(success ? got && *got == byte_buffer(page, i + 1) : !got, "bad installed image");
    };
    disk.first->fail = true;
    read(1, false, true);
    disk.second->fail = true;
    read(1, true, true);
    read(2, false, false);
    disk.first->fail = disk.second->fail = false;
    disk.first->corrupt = true;
    read(3, false, true);
    disk.second->corrupt = true;
    read(4, false, false);
    disk.first->corrupt = disk.second->corrupt = false;
    const auto stats = fs.stats();
    check(
        stats.installed_log_hits == 2 && stats.installed_hits == 1 && stats.installed_rejected == 2,
        "bad installed counters"
    );
    check(fs.read(ino, 4 * page, page) == byte_buffer(page, 5), "lost authoritative fallback");
    const auto invalidate = [&](unsigned i, auto edit)
    {
        auto held = fs.prepare_image(ino, i * page);
        check(held && !held->resident(), "missing cold installed page");
        held->fetch();
        edit();
        check(!held->finish(), "accepted stale installed ticket");
    };
    invalidate(5, [&] { fs.write(ino, 5 * page, byte_buffer(page, 90)); });
    invalidate(6, [&] { fs.write(ino, 6 * page + 7, byte_buffer{71}); });
    invalidate(7, [&] { fs.punch_hole(ino, 7 * page, page); });
    check(!fs.prepare_image(ino, 7 * page) && fs.read(ino, 7 * page, page) == byte_buffer(page), "installed hole");
    invalidate(19, [&] { fs.write(ino, 16 * page, byte_buffer(128_KiB, 99)); });
    check(
        !fs.prepare_image(ino, 19 * page) && fs.read(ino, 19 * page, page) == byte_buffer(page, 99),
        "direct replacement"
    );
    invalidate(
        60,
        [&]
        {
            fs.truncate(ino, 59 * page + 23);
            fs.truncate(ino, 64 * page);
        }
    );
    check(!fs.prepare_image(ino, 60 * page) && fs.read(ino, 60 * page, page) == byte_buffer(page), "truncate regrowth");
    invalidate(8, [&] { fs.drain(); });
    check(!fs.prepare_image(ino, 8 * page), "index survived reset");
    disk.seed(fs);
    invalidate(9, [&] { fs.drop_installed(ino); });
    check(!fs.prepare_image(ino, 9 * page), "index survived drop");
    disk.seed(fs);
    invalidate(10, [&] { fs.unlink("large", shora_fs::root, true); });
    check(!fs.prepare_image(ino, 10 * page) && fs.read(ino, 10 * page, page) == byte_buffer(page, 11), "open orphan");
}

// A 4 MiB log has four 255-page segments. Each holds a header,
// 225 single-page frames and a short PAD. Keep page zero installed
// and untouched while appending through the last frame of segment 3.
void installed_lap()
{
    ring_fixture disk;
    std::mutex mutex;
    auto fs = disk.open();
    fs.enable_pipeline(mutex);
    std::unique_lock guard(mutex);
    disk.seed(fs);
    const auto ino = disk.ino;
    const auto append = [&] { fs.write(ino, 128 * page, byte_buffer(page, 29)); };
    for (unsigned i = 64; i < 900; ++i)
    {
        append();
        if (i % 64 == 63)
        {
            disk.install(fs);
        }
    }
    disk.install(fs);
    check(fs.stats().visible == 900 && fs.stats().ring_bytes == 1020 * page, "wrong lap geometry");
    auto old = fs.prepare_image(ino, 0);
    check(old && !old->resident(), "missing last legal read");
    std::promise<void> arrived;
    std::promise<void> resume;
    auto proceed = resume.get_future();
    disk.first->fetched = [&]
    {
        arrived.set_value();
        proceed.wait_for(10s);
    };
    guard.unlock();
    auto fetch = std::async(std::launch::async, [&] { old->fetch(); });
    check(arrived.get_future().wait_for(10s) == std::future_status::ready, "no log read");
    guard.lock();
    // Only reserved. The CRC and even the old bytes on both legs
    // are still correct. Committed end alone would accept this read.
    append();
    resume.set_value();
    fetch.get();
    disk.first->fetched = {};
    check(fs.stats().committed == 900 && !old->finish() && !fs.prepare_image(ino, 0), "read survived reserved lap");
    check(fs.stats().installed_rejected == 2 && fs.read(ino, 0, page) == byte_buffer(page, 1), "lap fallback");

    // The adjacent page is still usable. Hold the first leg of the
    // next group while a new append behind it reserves that page.
    auto adjacent = fs.prepare_image(ino, page);
    check(adjacent && !adjacent->resident(), "expired adjacent image early");
    adjacent->fetch();
    std::promise<void> barrier;
    std::promise<void> release;
    auto ready = release.get_future();
    std::atomic<bool> once{true};
    auto& leg = static_cast<v9_device&>(*disk.first->device);
    leg.before_barrier = [&]
    {
        if (once.exchange(false))
        {
            barrier.set_value();
            ready.wait_for(10s);
        }
    };
    guard.unlock();
    auto commit = std::async(
        std::launch::async,
        [&]
        {
            const std::scoped_lock hold(mutex);
            fs.sync(true);
        }
    );
    check(barrier.get_future().wait_for(10s) == std::future_status::ready, "no in-flight group");
    {
        const std::scoped_lock hold(mutex);
        append();
        check(!adjacent->finish() && !fs.prepare_image(ino, page), "missed append behind publication");
    }
    release.set_value();
    commit.get();
    guard.lock();
    leg.before_barrier = {};
    fs.sync();
    check(fs.read(ino, page, page) == byte_buffer(page, 2), "wrong bytes after lap");
}

// The index has 1024 slots for this ring. Let it reuse live slots for
// almost three rounds, with rewrites of the previous turn in between.
// Every page still in the ring must stay linked.
void installed_reuse()
{
    ring_fixture disk;
    auto fs = disk.open();
    fs.cache_installed(page);
    const auto ino = disk.ino;
    std::vector<unsigned> latest;
    unsigned writes = 0;
    const auto content = [](unsigned i) { return byte_buffer(page, 1 + i % 251); };
    const auto write = [&](unsigned i)
    {
        fs.write(ino, i * page, content(i));
        latest.resize(std::max<std::size_t>(latest.size(), i + 1));
        latest[i] = ++writes;
    };
    for (unsigned turn = 1; turn <= 48; ++turn)
    {
        const auto first = static_cast<unsigned>(latest.size());
        for (unsigned i = 0; i < 48; ++i)
        {
            write(first + i);
            if (first && i % 3 == 0)
            {
                write(first - 48 + i);
            }
        }
        disk.install(fs);
        if (turn % 8)
        {
            continue;
        }
        unsigned found = 0;
        for (unsigned i = 0; i < latest.size(); ++i)
        {
            auto image = fs.prepare_image(ino, i * page);
            if (image)
            {
                image->fetch();
                const auto bytes = image->finish();
                check(bytes && *bytes == content(i), "wrong page from a reused slot");
                ++found;
            }
            check(image || writes - latest[i] >= 800, "lost a recent page in the index");
        }
        check(found <= 1024, "more images than slots");
    }
}

void installed_model()
{
    ring_fixture disk;
    auto fs = disk.open();
    fs.cache_installed(8 * page);
    std::mt19937 rng(517); // NOLINT(bugprone-random-generator-seed) Reproducible page trace.
    const auto ino = disk.ino;
    auto model = payload(0, 1_MiB);
    const auto compare = [&](std::size_t at)
    {
        auto ticket = fs.prepare_image(ino, at);
        std::shared_ptr<const byte_buffer> data;
        if (ticket)
        {
            ticket->fetch();
            data = ticket->finish();
        }
        const auto expected = std::span(model).subspan(at, page);
        check(
            data ? std::ranges::equal(*data, expected) : std::ranges::equal(fs.read(ino, at, page), expected),
            "installed image disagrees with model"
        );
    };
    for (unsigned turn = 0; turn < 48; ++turn)
    {
        for (unsigned i = 0; i < 64; ++i)
        {
            const auto at = (rng() % 256) * page;
            const byte_buffer bytes(page, 1 + rng() % 255);
            fs.write(ino, at, bytes);
            std::ranges::copy(bytes, model.begin() + static_cast<std::ptrdiff_t>(at));
            compare(rng() % 256 * page);
        }
        if (turn % 4 == 2)
        {
            const auto end = rng() % model.size();
            fs.truncate(ino, end);
            fs.truncate(ino, model.size());
            std::ranges::fill(std::span(model).subspan(end), 0);
        }
        disk.install(fs);
        for (unsigned i = 0; i < 96; ++i)
        {
            compare(rng() % 256 * page);
        }
    }
    check(
        fs.stats().installed_log_hits > 1000 && fs.stats().installed_hits && fs.stats().installed_misses,
        "model did not exercise installed hits and misses"
    );
    check(fs.read(ino, 0, model.size()) == model, "installed scan disagrees with model");
}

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

// Readers choose a mirror from a live load sample and can collide on a
// busy host. Report an uneven run instead of failing on the first one.
bool points(fixture& disk, bool parallel, bool pairs)
{
    auto fs = disk.open();
    std::mutex guard;
    std::mutex mutex;
    std::condition_variable ready;
    // Eight readers per member. Leave room for concurrent mirror
    // choices to observe the same load, but require all four queues.
    const unsigned target = parallel ? 28 : 1;
    unsigned arrived = 0;
    unsigned next = 0;
    bool stalled = false;
    for (auto& lane : disk.lanes)
    {
        lane->subrange_reads = parallel;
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
    std::array<std::future<void>, 32> tasks;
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
    bool balanced = !stalled && arrived == target;
    for (const auto& lane : disk.lanes)
    {
        balanced &= !parallel || lane->reads >= 4;
        calls += lane->reads;
        bytes += lane->read;
    }
    std::cout << "  depth 32 parallel " << parallel << " pairs " << pairs << " commands " << calls << " bytes " << bytes
              << " simultaneous " << arrived << '\n';
    check(calls == (pairs ? 16U : 32U) && bytes == calls * unit, "logged point amplification");
    return balanced;
}

// Prime one common radix path, then hold all 32 different leaves before
// the simulator lock. Neither the guard nor an index lock may span I/O.
void lost_residency(fixture& disk)
{
    std::mutex guard;
    auto fs = disk.open({16});
    fs.enable_pipeline(guard);
    const auto ino = disk.ino;
    constexpr auto step = 8_MiB;
    for (auto i = 32U; i < 52; ++i)
    {
        fs.read(ino, i * step, page);
    }
    // Two preparations before submission share one cold page, even if
    // the second callback executes first.
    std::atomic<unsigned> calls{};
    for (const auto& member : disk.rig.metadata.simulated)
    {
        member->before_read = [&](auto, auto) { ++calls; };
    }
    {
        std::unique_lock lock(guard);
        auto first = fs.prepare_read_hint(ino, 52 * step, page);
        auto second = fs.prepare_read_hint(ino, 52 * step + unit, page);
        check(first && second && !calls, "metadata I/O during preparation");
        lock.unlock();
        second();
        first();
        check(calls == 1, "failed to share a cold leaf");
    }

    // A bad replica must not supply a page to the cache.
    {
        std::unique_lock lock(guard);
        const auto at = 53 * step;
        auto hint = fs.prepare_read_hint(ino, at, page);
        lock.unlock();
        const auto& member = disk.rig.metadata.simulated[1];
        member->fail_reads = true;
        hint();
        member->fail_reads = false;
        lock.lock();
        check(calls == 3 && fs.read(ino, at, page) == payload(at, page) && calls == 3, "bad checksum replica");
    }

    std::mutex mutex;
    std::condition_variable ready;
    std::array<unsigned, 4> held{};
    unsigned arrived = 0;
    bool release = false;
    bool stalled = false;
    for (unsigned m = 0; m < held.size(); ++m)
    {
        disk.rig.metadata.simulated[m]->before_read = [&, m](auto, auto)
        {
            std::unique_lock lock(mutex);
            if (arrived < 32)
            {
                ++held[m];
                ++arrived;
                ready.notify_all();
                if (!ready.wait_for(lock, 15s, [&] { return release; }))
                {
                    stalled = true;
                }
            }
        };
    }
    std::array<std::future<byte_buffer>, 32> tasks;
    for (unsigned i = 0; i < tasks.size(); ++i)
    {
        tasks[i] = std::async(
            std::launch::async,
            [&, at = i * step + 2 * page]
            {
                std::unique_lock lock(guard);
                auto fill = fs.prepare_read_hint(ino, at, page);
                lock.unlock();
                fill();
                lock.lock();
                return fs.read(ino, at, page);
            }
        );
    }
    {
        std::unique_lock lock(mutex);
        if (!ready.wait_for(lock, 10s, [&] { return arrived == 32; }))
        {
            release = true;
            ready.notify_all();
            std::cout << "  held only " << arrived << " checksum reads\n";
            check(false, "serialized metadata reads");
        }
    }
    std::cout << "  held checksum pages";
    for (auto count : held)
    {
        std::cout << ' ' << count;
        check(count == 8, "unbalanced checksum reads");
    }
    std::cout << '\n';
    const byte_buffer newer(page, 37);
    {
        std::unique_lock lock(guard);
        const auto other = 55 * step + page;
        check(fs.read(ino, other, page) == payload(other, page), "independent read failed");
        fs.write(ino, other, newer);
        fs.sync();
        check(fs.read(ino, other, page) == newer, "unrelated sync lost");
        fs.write(ino, 2 * page, newer);
        fs.sync();
        check(fs.background_step(lock, 2, true).pages == 2, "install waited for checksum pages");
        fs.truncate(ino, 31 * step);
        fs.sync();
        const std::scoped_lock gate(mutex);
        release = true;
        ready.notify_all();
        check(!stalled, "foreground operation waited for metadata");
    }
    for (unsigned i = 0; i < tasks.size(); ++i)
    {
        auto bytes = tasks[i].get();
        check(
            bytes
                == (!i        ? newer
                    : i == 31 ? byte_buffer{}
                              : payload(i * step + 2 * page, page)),
            "stale read after installation or truncate"
        );
    }
    for (const auto& member : disk.rig.metadata.simulated)
    {
        member->before_read = {};
    }
    fs.drain();
}

// Stop one metadata request before the simulator lock. A checkpoint
// can retire the old reader and recycle the slot before the read starts.
void during_metadata(
    fixture& disk,
    session& fs,
    std::mutex& guard,
    std::uint64_t at,
    const std::function<void(std::unique_lock<std::mutex>&, std::uint64_t)>& race,
    const byte_buffer& expected
)
{
    std::promise<std::uint64_t> entered;
    std::promise<void> release;
    auto resume = release.get_future();
    std::atomic<bool> first = true;
    bool stalled = false;
    for (const auto& member : disk.rig.metadata.simulated)
    {
        member->before_read = [&](auto offset, auto)
        {
            if (first.exchange(false))
            {
                entered.set_value(offset);
                stalled = resume.wait_for(15s) != std::future_status::ready;
            }
        };
    }
    auto pending = std::async(
        std::launch::async,
        [&]
        {
            std::unique_lock lock(guard);
            auto hint = fs.prepare_read_hint(disk.ino, at, page);
            lock.unlock();
            hint();
            lock.lock();
            return fs.read(disk.ino, at, page);
        }
    );
    auto address = entered.get_future();
    check(address.wait_for(10s) == std::future_status::ready, "no metadata miss");
    {
        std::unique_lock lock(guard, std::try_to_lock);
        check(lock.owns_lock(), "metadata read held the guard");
        race(lock, address.get());
    }
    release.set_value();
    check(pending.get() == expected && !stalled, "stale metadata completion");
    for (const auto& member : disk.rig.metadata.simulated)
    {
        member->before_read = {};
    }
}

void metadata_gc()
{
    fixture disk(2_MiB, {4096, 256, 256, 0, 0});
    std::mutex guard;
    auto fs = disk.open({1});
    fs.enable_pipeline(guard);
    constexpr auto start = 1536_KiB;
    fs.punch_hole(disk.ino, 0, start);
    fs.drain();
    during_metadata(
        disk,
        fs,
        guard,
        start,
        [&](auto&, auto) { check(fs.collect() && fs.usage().relocated == 512_KiB, "no GC during metadata read"); },
        payload(start, page)
    );
}

void cold_file_tree(fixture& disk)
{
    std::mutex guard;
    auto fs = disk.open({8192, 1});
    fs.enable_pipeline(guard);
    // Put the allocator into a steady cycle on the far end of the file.
    // A one-page LRU evicts the radix root on the unrelated read.
    const byte_buffer installed(page, 53);
    for (unsigned i = 0; i < 6; ++i)
    {
        fs.write(disk.ino, 600_MiB, byte_buffer(page, 49));
        fs.drain();
    }
    fs.read(disk.ino, 400_MiB, page);
    during_metadata(
        disk,
        fs,
        guard,
        page,
        [&](auto& lock, auto offset)
        {
            const auto& media = disk.rig.metadata.media[0];
            const auto original = media->read(offset, page);
            for (unsigned i = 1; i <= 16; ++i)
            {
                fs.write(disk.ino, 600_MiB, installed);
                fs.sync();
                check(fs.background_step(lock, 1, true).pages == 1, "no installation during file index read");
                if (media->read(offset, page) != original)
                {
                    fs.write(disk.ino, page, installed);
                    fs.drain();
                    check(media->read(offset, page) != original, "held slot unchanged");
                    std::cout << "  file index slot reused after " << i << " installs\n";
                    return;
                }
            }
            check(false, "did not reuse held file index slot");
        },
        installed
    );
}

// The first direct extent of the next zone starts part way through
// a file request. Subsequent 8 MiB extents keep that phase.
void shifted_scan(std::size_t prefix)
{
    fixture disk(0, {4096, 8192, 8192, 0, 0});
    constexpr auto size = 112_MiB;
    std::uint64_t ino = 0;
    {
        auto fs = disk.open();
        fs.write(disk.ino, 0, byte_buffer(prefix, 31));
        fs.drain();
        ino = fs.create("scan").ino;
        for (auto at = 0_MiB; at < size; at += 1_MiB)
        {
            fs.write(ino, at, payload(at, 1_MiB));
        }
        fs.drain();
        fs.close();
    }
    for (bool queued : {false, true})
    {
        auto fs = disk.open();
        for (auto& lane : disk.lanes)
        {
            lane->subrange_reads = queued;
        }
        for (auto at = 0_MiB; at < size; at += 1_MiB)
        {
            check(fs.read(ino, at, 1_MiB) == payload(at, 1_MiB), "wrong shifted direct data");
        }
        const auto stats = fs.read_stats();
        std::cout << "  prefix " << prefix / 1_KiB << " KiB queued " << queued << " reads " << stats.member_reads
                  << " KiB " << stats.member_read_bytes / 1_KiB << '\n';
        // Skip complete shards before the file and serve the unsealed tail from RAM.
        const auto skipped = prefix % (2 * unit) >= unit ? unit : 0;
        check(stats.member_read_bytes == size - skipped, "repeated shifted scan shard");
        // Four 2 MiB commands per extent, with one more on average
        // for startup and clipping. A strip-aligned start can lose
        // the paired refills without fetching any shard twice.
        check(stats.member_reads <= 5 * (size / 8_MiB) && (!queued || stats.scan_refills), "lost shifted scan refills");
    }
}

// A checksum leaf covers 8 MiB. Install more than the old 64-page
// assembly cache could hold. Keep the simulator sparse between probes.
void installed()
{
    fixture disk(0);
    const auto ino = disk.ino;
    constexpr auto size = 640_MiB;
    {
        auto fs = disk.open();
        byte_buffer data(1_MiB);
        for (auto at = 0_MiB; at < size; at += 1_MiB)
        {
            if (at % 8_MiB == 0)
            {
                std::ranges::copy(payload(at, 3 * page), data.begin());
            }
            fs.write(ino, at, data);
            std::fill_n(data.begin(), 3 * page, 0);
            if ((at + 1_MiB) % 16_MiB == 0)
            {
                fs.drain();
            }
        }
        fs.close();
    }
    {
        std::mutex guard;
        auto fs = disk.open();
        fs.enable_pipeline(guard);
        // The default index budget should leave only data I/O on remount.
        std::promise<bool> first;
        std::promise<void> release;
        auto resume = release.get_future();
        std::atomic<bool> held = false;
        const auto stop = [&](bool data)
        {
            if (!held.exchange(true))
            {
                first.set_value(data);
                resume.wait_for(10s);
            }
        };
        for (const auto& member : disk.rig.metadata.simulated)
        {
            member->reads = 0;
            member->observe_read = [&](auto, auto) { stop(false); };
        }
        for (auto& lane : disk.lanes)
        {
            lane->before_read = [&] { stop(true); };
        }
        const auto point = [&](auto at)
        {
            std::unique_lock lock(guard);
            if (auto hint = fs.prepare_read_hint(ino, at, page))
            {
                lock.unlock();
                hint();
                lock.lock();
            }
            return fs.read(ino, at, page);
        };
        auto pending = std::async(std::launch::async, point, page);
        auto entered = first.get_future();
        check(entered.wait_for(10s) == std::future_status::ready, "no cold command");
        std::unique_lock probe(guard, std::try_to_lock);
        release.set_value();
        const bool data = entered.get();
        std::cout << "  first command " << (data ? "data" : "metadata") << " guard free " << probe.owns_lock() << '\n';
        check(data, "expected data first");
        check(probe.owns_lock(), "first member command held the guard");
        probe.unlock();
        check(pending.get() == payload(page, page), "bad first installed read");
        for (auto at = 0_MiB; at < size; at += 8_MiB)
        {
            check(point(at + page) == payload(at + page, page), "wrong installed page");
            check(point(at + 2 * page) == payload(at + 2 * page, page), "wrong warm neighbour");
        }
        for (const auto& member : disk.rig.metadata.simulated)
        {
            check(!member->reads, "cold or warm point fetched metadata");
        }
        check(fs.read_stats().member_reads == size / 8_MiB, "expected one read per cold shard");

        // Corrupt the last byte of the requested page on every attempt,
        // including the unlocked fill. The other copy must verify.
        disk.lanes[0]->bad_shard = true;
        const auto mirror = disk.lanes[2]->reads;
        constexpr auto damaged = 5 * unit - page;
        check(point(damaged) == byte_buffer(page) && disk.lanes[2]->reads > mirror, "bad mirror recovery");
        check(fs.read_repair_pending(), "lost logged repair");
        disk.lanes[2]->bad_shard = true;
        rejects([&] { point(9 * unit - page); });
        for (const auto& member : disk.rig.metadata.simulated)
        {
            member->observe_read = {};
        }
    }
    cold_file_tree(disk);
    lost_residency(disk);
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
    // Per leg, one segment header and 32 frames with one two-sector publication each.
    constexpr std::size_t sector = write_log::sector_bytes;
    // Only the first body spans two writes. The other 31 use range FUA.
    constexpr auto expected = 2 * (page + 32 * (page + 3 * sector));
    check(calls == 130 && bytes == expected && flushes == 2 && fua == 126, "foreground log I/O changed");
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

byte_buffer demand_read(
    session& fs,
    std::unique_lock<std::mutex>& guard,
    std::uint64_t ino,
    std::size_t at,
    std::size_t length
)
{
    session::demand work;
    for (;;)
    {
        try
        {
            return fs.read(ino, at, length, &work);
        }
        catch (const session::demand::miss&)
        {
            guard.unlock();
            work.fetch();
            guard.lock();
        }
    }
}

void demand_retries()
{
    fixture disk(2_MiB);
    std::mutex mutex;
    auto fs = disk.open();
    fs.enable_pipeline(mutex);
    const auto ino = disk.ino;
    during_fill(
        disk,
        [&]
        {
            std::unique_lock guard(mutex);
            check(demand_read(fs, guard, ino, 0, 1_MiB) == payload(0, 1_MiB), "lost open orphan");
        },
        [&]
        {
            const std::scoped_lock guard(mutex);
            fs.unlink("large", shora_fs::root, true);
        }
    );

    // Damage both copies only during unlocked I/O. The ordinary
    // path must eventually finish without admitting either bad shard.
    session::demand work;
    std::unique_lock guard(mutex);
    unsigned failures = 0;
    for (;;)
    {
        try
        {
            check(fs.read(ino, 1_MiB, page, &work) == payload(1_MiB, page), "unverified demand");
            break;
        }
        catch (const session::demand::miss&)
        {
            guard.unlock();
            const auto before = fs.read_stats().member_reads;
            for (auto& lane : disk.lanes)
            {
                lane->bad_shard = true;
            }
            work.fetch();
            for (auto& lane : disk.lanes)
            {
                lane->bad_shard = false;
            }
            failures += fs.read_stats().member_reads != before;
            check(failures <= 4, "unbounded demand retries");
            guard.lock();
        }
    }
    check(failures == 4 && !fs.read_stats().inflight_bytes, "premature guarded retry");
    check(fs.read_stats().guarded_reads == 1, "guarded demand not counted");
}

void demand_model()
{
    constexpr auto size = 8_MiB;
    fixture disk(size);
    std::mutex mutex;
    auto fs = disk.open({2, 4});
    fs.enable_pipeline(mutex);
    const auto ino = disk.ino;
    auto model = payload(0, size);
    const auto compare = [&](std::size_t at, std::size_t length)
    {
        std::unique_lock guard(mutex);
        const auto reply = demand_read(fs, guard, ino, at, length);
        // Compare at final admission, including the current EOF.
        const auto start = std::min(at, model.size());
        const auto expected = std::span(model).subspan(start, std::min(length, model.size() - start));
        check(std::ranges::equal(reply, expected), "stale logged demand");
    };
    const auto install = [&](std::unique_lock<std::mutex>& guard)
    {
        fs.sync();
        while (fs.stats().applied < fs.stats().committed)
        {
            fs.background_step(guard, session::batch_pages, true);
        }
    };
    during_fill(
        disk,
        [&] { compare(0, 1_MiB); },
        [&]
        {
            std::unique_lock guard(mutex);
            fs.punch_hole(ino, page, 2 * page);
            std::ranges::fill(std::span(model).subspan(page, 2 * page), 0);
            fs.rename("large", "new");
            fs.drop_installed(ino);
            install(guard);
        }
    );

    std::vector<std::future<void>> readers;
    readers.reserve(4);
    for (unsigned i = 0; i < 4; ++i)
    {
        readers.push_back(
            std::async(
                std::launch::async,
                [&, i]
                {
                    std::mt19937 rng(620 + i);
                    for (unsigned j = 0; j < 80; ++j)
                    {
                        compare(rng() % size, 128_KiB + rng() % (1_MiB - 128_KiB));
                    }
                }
            )
        );
    }
    std::mt19937 rng(720); // NOLINT(bugprone-random-generator-seed) Repeatable edits.
    for (unsigned i = 0; i < 16; ++i)
    {
        std::unique_lock guard(mutex);
        for (unsigned j = 0; j < 8; ++j)
        {
            const auto at = rng() % (size / page) * page;
            const byte_buffer data(page, 1 + rng() % 255);
            fs.write(ino, at, data);
            model.resize(std::max(model.size(), at + page));
            std::ranges::copy(data, model.data() + at);
        }
        const auto end = size / 2 + rng() % (size / 2);
        fs.truncate(ino, end);
        model.resize(end);
        install(guard);
    }
    for (auto& reader : readers)
    {
        reader.get();
    }
    // A queued refill keeps its charge until its own I/O ends.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (fs.read_stats().inflight_bytes && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(!fs.read_stats().inflight_bytes, "leaked read budget");
    fs.unlink("new", shora_fs::root, true);
    compare(0, 1_MiB);
    check(fs.read(ino, 0, size) == model, "installed read disagrees with model");
}

// Many sorted packs on a folded tree. A single window needs more
// than 1,024 cold pages even with only 32 turns.
void cold_fragmented_scan()
{
    constexpr auto size = 192_MiB;
    fixture disk(size, hc620_geometry, true);
    std::mutex mutex;
    auto expected = payload(0, size);
    {
        auto fs = disk.open();
        fs.enable_pipeline(mutex);
        std::unique_lock guard(mutex);
        std::mt19937 rng(620); // NOLINT(bugprone-random-generator-seed) Repeatable placement.
        for (unsigned turn = 1; turn <= 32; ++turn)
        {
            std::set<unsigned> offsets;
            while (offsets.size() < 1024)
            {
                offsets.insert(rng() % (size / page));
            }
            for (auto i : offsets)
            {
                expected[i * page + 2] = static_cast<std::uint8_t>(turn);
                fs.write(disk.ino, i * page, std::span(expected).subspan(i * page, page));
            }
            fs.sync();
            while (fs.remap_pending())
            {
                fs.background_step(guard, 1, true);
            }
            check(fs.background_step(guard, fs.background_budget(), true).pages == offsets.size(), "split cold turn");
        }
        fs.close();
    }
    {
        auto fs = disk.open({.suffix_pairs = 0});
        fs.enable_pipeline(mutex);
        std::unique_lock guard(mutex);
        while (fs.idle_fold_due() || fs.remap_pending())
        {
            fs.background_step(guard, 1);
        }
        fs.close();
    }
    const auto train = [&](session& fs)
    {
        for (unsigned i = 0; i < 3; ++i)
        {
            check(!fs.prepare_read_hint(disk.ino, i * 1_MiB, 1_MiB), "early cold scan");
        }
        auto hint = fs.prepare_read_hint(disk.ino, 3_MiB, 1_MiB);
        check(static_cast<bool>(hint), "missing cold scan");
        return hint;
    };
    {
        auto fs = disk.open({4, 16});
        fs.enable_pipeline(mutex);
        std::unique_lock guard(mutex);
        const auto hint = train(fs);
        for (const auto& dev : disk.rig.metadata.simulated)
        {
            dev->before_read = [](auto, auto) { throw error(errc::io, "no metadata replica"); };
        }
        guard.unlock();
        hint();
        guard.lock();
        for (const auto& dev : disk.rig.metadata.simulated)
        {
            dev->before_read = {};
        }
        const auto stats = fs.read_stats();
        check(stats.fragments.outcomes[fragment_stats::error] == 1 && !stats.member_reads, "ignored metadata failure");
    }
    // Damage every index page on one member. Each batch has to take
    // those pages from the other copies and still fill the window.
    auto& media = *disk.rig.metadata.media[1];
    const auto healthy = media.pages;
    unsigned damaged = 0;
    for (const auto& [slot, bytes] : healthy)
    {
        const std::string_view text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
        if (text.find("tauSHORA-index-page") != std::string_view::npos)
        {
            media.corrupt(slot * page + 176);
            ++damaged;
        }
    }
    check(damaged > 1024, "missing index pages");
    {
        auto fs = disk.open({4, 16});
        fs.enable_pipeline(mutex);
        std::unique_lock guard(mutex);
        const auto hint = train(fs);
        guard.unlock();
        hint();
        guard.lock();
        check(fs.read_stats().fragments.outcomes[fragment_stats::filled] == 1, "gave up on a damaged replica");
    }
    media.pages = healthy;
    // Together the shards behind these reads exceed the shared cache.
    // Each request has to keep its verified parts, or they evict each
    // other until all of them fall back to I/O under the guard.
    {
        auto fs = disk.open();
        fs.enable_pipeline(mutex);
        std::unique_lock guard(mutex);
        std::array<session::demand, 20> work;
        std::array<bool, work.size()> done{};
        while (!std::ranges::all_of(done, std::identity{}))
        {
            for (std::size_t i = 0; i < work.size(); ++i)
            {
                if (done[i])
                {
                    continue;
                }
                try
                {
                    const auto at = (9 * i % work.size() * 9 + 5) * 1_MiB;
                    const auto bytes = fs.read(disk.ino, at, 1_MiB, &work[i]);
                    check(std::ranges::equal(bytes, std::span(expected).subspan(at, 1_MiB)), "bad scattered demand");
                    done[i] = true;
                }
                catch (const session::demand::miss&)
                {
                    guard.unlock();
                    work[i].fetch();
                    guard.lock();
                }
            }
        }
        std::cout << "  scattered member MiB " << fs.read_stats().member_read_bytes / 1_MiB << " guarded "
                  << fs.read_stats().guarded_reads << '\n';
        check(!fs.read_stats().guarded_reads, "scattered demand held the guard");
    }
    auto fs = disk.open({4, 16});
    fs.configure_scans({.target = size});
    fs.enable_pipeline(mutex);
    std::unique_lock guard(mutex);
    const auto hint = train(fs);
    std::atomic<unsigned> merged{};
    for (const auto& dev : disk.rig.metadata.simulated)
    {
        dev->before_read = [&](auto, auto n)
        {
            if (n > page && !merged++)
            {
                throw error(errc::io, "failed metadata run");
            }
        };
    }
    guard.unlock();
    hint();
    guard.lock();
    for (const auto& dev : disk.rig.metadata.simulated)
    {
        dev->before_read = {};
    }
    const auto stats = fs.read_stats();
    check(
        stats.fragments.metadata_pages > 1024 && stats.fragments.metadata_splits && merged > 1,
        "cold index reads were not batched"
    );
    check(stats.fragments.outcomes[fragment_stats::filled] == 1, "gave up on metadata");
    for (auto at = 3_MiB; at < size; at += 1_MiB)
    {
        check(
            std::ranges::equal(fs.read(disk.ino, at, 1_MiB), std::span(expected).subspan(at, 1_MiB)),
            "bad cold scan data"
        );
    }
    check(fs.read_stats().member_reads == stats.member_reads, "incomplete cold scan");
}

void fragmented_scan()
{
    constexpr auto size = 128_MiB;
    fixture disk(size, hc620_geometry, true);
    const auto ino = disk.ino;
    std::mutex mutex;
    auto expected = payload(0, size);
    std::uint64_t other = 0;
    {
        auto fs = disk.open();
        other = fs.create("other").ino;
        fs.write(other, 0, byte_buffer(1_MiB));
        fs.drain();
        fs.enable_pipeline(mutex);
        std::unique_lock guard(mutex);
        while (fs.remap_pending())
        {
            fs.background_step(guard, 1, true);
        }
        // Interleave two owners and permute the offsets within each.
        constexpr auto count = size / (4 * page);
        for (std::size_t i = 0; i < count; ++i)
        {
            const auto at = (i * 7919 % count) * 4 * page;
            expected[at + 2] = 79;
            fs.write(ino, at, std::span(expected).subspan(at, page));
            if (i < 256)
            {
                fs.write(other, (255 - i) * page, byte_buffer(page, static_cast<std::uint8_t>(i)));
            }
        }
        fs.sync();
        const auto before = disk.rig.devices.front()->report_zones();
        const auto result = fs.background_step(guard, fs.background_budget(), true);
        check(result.pages == count + 256 && result.edits == 1, "expected one large group");
        const auto after = disk.rig.devices.front()->report_zones();
        std::size_t packed = 0;
        for (std::size_t band = 0; band < after.size(); ++band)
        {
            for (auto at = before[band].wp; at < after[band].wp; at += unit)
            {
                for (unsigned d = 0; d < 2; ++d)
                {
                    const auto bytes = disk.rig.devices[d]->read(band * 256_MiB + at, unit);
                    for (auto j = 0_KiB; j < unit; j += page, ++packed)
                    {
                        const auto part = std::span(bytes).subspan(j, page);
                        if (packed < count)
                        {
                            check(
                                std::ranges::equal(part, std::span(expected).subspan(packed * 4 * page, page)),
                                "pack out of file order"
                            );
                        }
                        else
                        {
                            check(part.front() == 255 - (packed - count), "pack out of inode order");
                        }
                    }
                }
            }
        }
        check(packed == result.pages, "missing pack");
        // Finish any relocation of the appended band. A remap would
        // supersede a repair of the old location below.
        while (fs.remap_pending())
        {
            fs.background_step(guard, 1, true);
        }
        fs.close();
    }
    const auto train = [&](session& fs)
    {
        for (unsigned i = 0; i < 3; ++i)
        {
            check(!fs.prepare_read_hint(ino, i * 1_MiB, 1_MiB), "premature scan");
        }
        return fs.prepare_read_hint(ino, 3_MiB, 1_MiB);
    };
    // Even the sample cannot fit. Report the terminal condition once.
    for (auto limits : {session::scan_limits{.addresses = 1}, session::scan_limits{.bytes = 64_MiB}})
    {
        auto fs = disk.open();
        fs.configure_scans(limits);
        fs.enable_pipeline(mutex);
        std::unique_lock guard(mutex);
        auto window = train(fs);
        guard.unlock();
        window();
        guard.lock();
        const auto reason = limits.addresses == 1 ? fragment_stats::addresses : fragment_stats::budget;
        const auto stats = fs.read_stats();
        check(
            stats.fragments.started == 1 && stats.fragments.outcomes[reason] == 1 && !stats.fragment_windows,
            "wrong scan refusal"
        );
    }
    // Force a planning overflow and a payload overflow separately.
    // The retained prefix must still serve demand and train its successor.
    for (const auto limits :
         {session::scan_limits{.target = size, .addresses = 2048},
          session::scan_limits{.target = size, .bytes = 128_MiB}})
    {
        auto fs = disk.open();
        fs.configure_scans(limits);
        fs.enable_pipeline(mutex);
        std::unique_lock guard(mutex);
        auto window = train(fs);
        check(static_cast<bool>(window), "missing limited scan");
        guard.unlock();
        window();
        guard.lock();
        const auto stats = fs.read_stats();
        const auto& f = stats.fragments;
        check(f.started == 1 && f.outcomes[fragment_stats::filled] == 1, "abandoned a smaller window");
        check(
            limits.bytes == 128_MiB ? f.budget_splits && !f.address_splits : f.address_splits && !f.budget_splits,
            "wrong scan limit"
        );
        check(
            stats.fragment_peak_bytes <= limits.bytes && stats.fragment_peak_bytes >= 8_MiB,
            "invalid limited window"
        );
        for (auto at = 3_MiB; at < size; at += 1_MiB)
        {
            if (auto next = fs.prepare_read_hint(ino, at, 1_MiB))
            {
                guard.unlock();
                next();
                guard.lock();
                break;
            }
            check(
                std::ranges::equal(fs.read(ino, at, 1_MiB), std::span(expected).subspan(at, 1_MiB)),
                "bad limited scan data"
            );
            check(fs.read_stats().member_reads == stats.member_reads, "gap between windows");
        }
        check(fs.read_stats().fragments.outcomes[fragment_stats::filled] == 2, "failed to resume a limited scan");
    }
    {
        // The window spans more than ten checksum leaves. Restarting
        // at the first address on every miss cannot fit in four pages.
        auto fs = disk.open({4});
        fs.enable_pipeline(mutex);
        std::unique_lock guard(mutex);
        for (unsigned i = 0; i < 64; ++i)
        {
            check(!fs.prepare_read_hint(ino, (i * 37 % 128) * 1_MiB, 1_MiB), "random scan");
        }
        auto first = train(fs);
        auto second = fs.prepare_read_hint(ino, 5_MiB, 1_MiB);
        check(first && second, "missing shared file window");
        std::atomic<unsigned> misses{};
        for (const auto& member : disk.rig.metadata.simulated)
        {
            member->before_read = [&](auto, auto) { ++misses; };
        }
        std::array<std::uint64_t, 4> ends{};
        std::array<bool, 4> order{true, true, true, true};
        for (unsigned m = 0; m < 4; ++m)
        {
            disk.lanes[m]->trace_read = [&, m](auto at, auto n)
            {
                order[m] = order[m] && at >= ends[m] && n <= member_transfer;
                ends[m] = at + n;
            };
        }
        guard.unlock();
        second();
        first();
        guard.lock();
        for (const auto& member : disk.rig.metadata.simulated)
        {
            member->before_read = {};
        }
        const auto stats = fs.read_stats();
        check(
            stats.fragments.metadata_pages > 4 && stats.fragments.metadata_pages < 32 && misses
                && misses <= stats.fragments.metadata_pages,
            "repeated a cold checksum walk"
        );
        check(std::ranges::all_of(order, std::identity{}), "unordered member scan");
        check(
            stats.fragment_windows == 1 && stats.member_reads < 64 && !stats.inflight_bytes,
            "duplicate or unmerged reads"
        );
        check(
            stats.fragment_peak_bytes >= 80_MiB && stats.cached_bytes <= 64_MiB + stats.fragment_peak_bytes,
            "wrong scan budget"
        );
        for (const auto& lane : disk.lanes)
        {
            lane->trace_read = {};
            check(lane->read >= 16_MiB, "unused mirror");
        }
        for (auto at = 3_MiB; at < 67_MiB; at += 1_MiB)
        {
            check(
                std::ranges::equal(fs.read(ino, at, 1_MiB), std::span(expected).subspan(at, 1_MiB)),
                "wrong scattered data"
            );
        }
        check(fs.read_stats().member_reads == stats.member_reads, "file order demand repeated a shard");
        fs.pause_scans(true);
        for (unsigned i = 0; i < 1000 && fs.read_stats().cached_bytes; ++i)
        {
            std::this_thread::sleep_for(1ms);
        }
        check(
            !fs.read_stats().cached_bytes && !fs.prepare_read_hint(ino, 67_MiB, 1_MiB),
            "log waiter retained a file window"
        );
    }
    {
        auto fs = disk.open();
        fs.enable_pipeline(mutex);
        std::unique_lock guard(mutex);
        auto hint = train(fs);
        for (auto& lane : disk.lanes)
        {
            lane->bad_shard = true;
        }
        guard.unlock();
        during_fill(
            disk,
            std::move(hint),
            [&]
            {
                const std::scoped_lock lock(mutex);
                fs.pause_scans(true);
            }
        );
        guard.lock();
        for (auto& lane : disk.lanes)
        {
            lane->bad_shard = false;
        }
        const auto stats = fs.read_stats();
        check(
            stats.member_reads == 4 && !stats.inflight_bytes
                && stats.fragments.outcomes[fragment_stats::cancelled] == 1,
            "scan ran on after a log refusal"
        );
        // The last shard of each transfer had a bad CRC.
        check((stats.prefetched + 4) * unit == stats.member_read_bytes, "corrupt scan admission");
        check(
            std::ranges::equal(fs.read(ino, 3_MiB, 8_MiB), std::span(expected).subspan(3_MiB, 8_MiB)),
            "bad demand after cancelled scan"
        );
    }
    {
        auto fs = disk.open();
        fs.enable_pipeline(mutex);
        std::unique_lock guard(mutex);
        const auto hot = [&]
        {
            const auto hits = fs.read_stats().cache_hits;
            for (unsigned i = 0; i < 256; ++i)
            {
                const auto pos = i * 113 % 256;
                check(fs.read(other, pos * page, page) == byte_buffer(page, 255 - pos), "bad hot page");
            }
            return fs.read_stats().cache_hits - hits;
        };
        hot();
        const auto warm = hot();
        check(warm >= 256, "hot file failed to warm");
        auto window = train(fs);
        guard.unlock();
        during_fill(
            disk,
            std::move(window),
            [&]
            {
                const std::scoped_lock lock(mutex);
                check(hot() == warm, "random misses during scan");
            }
        );
        guard.lock();
        // Load another window without touching the other inode. The
        // first and second fills together exceed a shared demand LRU.
        for (auto at = 4_MiB; at < 67_MiB; at += 1_MiB)
        {
            check(!fs.prepare_read_hint(ino, at, 1_MiB), "unexpected refill");
        }
        window = fs.prepare_read_hint(ino, 67_MiB, 1_MiB);
        check(static_cast<bool>(window), "missing second window");
        guard.unlock();
        window();
        guard.lock();
        const auto calls = fs.read_stats().member_reads;
        check(hot() == warm && fs.read_stats().member_reads == calls, "scan evicted random readers");
    }
    {
        auto fs = disk.open();
        fs.enable_pipeline(mutex);
        std::unique_lock guard(mutex);
        auto window = train(fs);
        // Interrupt the multi-shard command. Leave a bad sector on
        // that primary for demand and the subsequent repair scrub.
        const auto& primary = disk.lanes[0];
        std::uint64_t failed = UINT64_MAX;
        primary->trace_read = [&](auto at, auto)
        {
            if (at % 256_MiB == 3_MiB / 2)
            {
                failed = at;
                throw error(errc::io, "member read interrupted");
            }
        };
        guard.unlock();
        window();
        guard.lock();
        primary->trace_read = {};
        check(
            failed != UINT64_MAX && !fs.read_stats().repairs[0].findings && !fs.read_repair_pending(),
            "scan reported damage"
        );
        disk.rig.media[0]->corrupt(failed + page + 17);
        const auto mirror = disk.lanes[2]->reads;
        const auto at = 3_MiB + page;
        check(
            std::ranges::equal(demand_read(fs, guard, ino, at, page), std::span(expected).subspan(at, page)),
            "mirror recovery failed"
        );
        const auto stats = fs.read_stats();
        check(
            disk.lanes[2]->reads > mirror && stats.degraded == 1 && stats.repairs[0].findings == 1
                && stats.repairs[0].queued == 1 && stats.repair_depth == 1,
            "missing or duplicate demand repair"
        );
        for (unsigned i = 0; i < 8192 && fs.read_repair_pending(); ++i)
        {
            fs.background_step(guard);
            std::this_thread::sleep_for(10ms);
        }
        const auto result = fs.read_stats().repairs[0];
        check(!fs.read_repair_pending() && !result.dropped && !result.unrepairable, "lost repair");
        // Demand, the repair scrub and the verified copy each see
        // the same damaged sector. Only demand enqueues the band.
        check(result.repaired == 1 && result.queued == 1 && result.findings == 3, "wrong repair count");
    }
    {
        auto fs = disk.open();
        fs.enable_pipeline(mutex);
        std::unique_lock guard(mutex);
        auto hint = train(fs);
        guard.unlock();
        during_fill(
            disk,
            std::move(hint),
            [&]
            {
                const std::scoped_lock lock(mutex);
                rejects([&] { fs.close(); });
                fs.write(ino, 3_MiB, byte_buffer(page, 63));
                fs.punch_hole(ino, 4_MiB, page);
                fs.truncate(ino, 6_MiB);
                fs.sync();
            }
        );
        guard.lock();
        check(
            fs.read_stats().member_reads == 4 && fs.read_stats().fragments.outcomes[fragment_stats::changed] == 1,
            "kept scanning past truncate"
        );
        check(
            fs.read(ino, 3_MiB, page) == byte_buffer(page, 63) && fs.read(ino, 4_MiB, page) == byte_buffer(page)
                && fs.read(ino, 6_MiB, page).empty(),
            "stale file window"
        );
    }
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

    // Both long and short runs starting one page into a stripe
    // cut their proofs at shard boundaries.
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
    check(fs.read_stats().member_reads == start + 1, "short proof fetched a neighbouring shard");
    check(fs.read(next, 0, page) == payload(0, page), "wrong crossing proof");
    check(fs.read_stats().member_reads == start + 1, "guarded crossing read");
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

void scan_remap()
{
    fixture disk(32_MiB);
    const auto& dev = disk.rig.devices.front();
    const auto wp = dev->report_zone(0).wp;
    dev->write(wp, byte_buffer(unit, 33));
    dev->flush();
    std::promise<void> entered;
    std::promise<void> release;
    auto resume = release.get_future();
    std::atomic<bool> first = true;
    std::atomic<bool> stalled = false;
    std::mutex mutex;
    auto fs = disk.open();
    fs.enable_pipeline(mutex);
    std::unique_lock guard(mutex);
    for (auto& lane : disk.lanes)
    {
        lane->subrange_reads = true;
    }
    const auto demand = [&](std::size_t at)
    { check(fs.read(disk.ino, at, 1_MiB) == payload(at, 1_MiB), "bad logged scan across remap"); };
    for (auto at = 0_MiB; at < 7_MiB; at += 1_MiB)
    {
        demand(at);
    }
    for (auto& lane : disk.lanes)
    {
        lane->trace_read = [&](auto, auto n)
        {
            if (n == 2_MiB && first.exchange(false))
            {
                entered.set_value();
                stalled = resume.wait_for(300s) != std::future_status::ready;
            }
        };
    }
    demand(7_MiB);
    check(entered.get_future().wait_for(5s) == std::future_status::ready, "no logged refill");
    check(fs.remap_pending(), "missing recovery remap");
    for (unsigned i = 0; i < 64 && fs.remap_pending(); ++i)
    {
        check(fs.background_step(guard, 1, true).remap, "logged remap stalled");
    }
    check(!fs.remap_pending() && dev->report_zone(0).wp == wp + unit, "lost logged scan pin");
    const auto calls = fs.read_stats().member_reads;
    demand(12_MiB);
    release.set_value();
    check(!stalled, "held the refill for too long");
    check(fs.read_stats().member_reads > calls, "demand joined an obsolete refill");
}

void relocation(bool direct, bool demand)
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
    std::mutex mutex;
    std::function<void()> fill;
    if (demand)
    {
        fs.enable_pipeline(mutex);
        fill = [&]
        {
            std::unique_lock guard(mutex);
            check(demand_read(fs, guard, ino, start, 512_KiB) == payload(start, 512_KiB), "stale relocated range");
        };
    }
    else
    {
        fill = fs.prepare_read_hint(ino, start, page);
    }
    during_fill(
        disk,
        std::move(fill),
        [&]
        {
            const std::scoped_lock guard(mutex);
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
    check(demand || fs.read_stats().member_reads > before, "hit retired band");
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
        installed_log_reads();
        installed_lap();
        installed_reuse();
        installed_model();
        demand_retries();
        demand_model();
        fragmented_scan();
        cold_fragmented_scan();
        intervals();
        overlays();
        checkpoint();
        remap();
        scan_remap();
        for (bool demand : {false, true})
        {
            relocation(false, demand);
            relocation(true, demand);
        }
        metadata_gc();
        for (auto prefix : {4_KiB, 60_KiB, 64_KiB, 68_KiB, 340_KiB})
        {
            shifted_scan(prefix);
        }
        installed();
        fixture disk(256_MiB);
        scan(disk);
        check(points(disk, false, false), "serial point reads");
        check(points(disk, false, true), "serial paired reads");
        bool balanced = false;
        for (unsigned i = 0; i < 3 && !balanced; ++i)
        {
            balanced = points(disk, true, false);
        }
        check(balanced, "idle mirror or serialized logged hints");
        auto fs = disk.open();
        during_fill(disk, fs.prepare_read_hint(disk.ino, 0, page), [&] { sync_counts(disk, fs); });
        check(fs.read(disk.ino, 0, page) == byte_buffer(page, 77), "synced overwrite lost");
    }
}
} // namespace tau::shora::test
