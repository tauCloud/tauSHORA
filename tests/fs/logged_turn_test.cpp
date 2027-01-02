#include "../../apps/shorafs/logged_mount.hpp"
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <future>
#include <random>

namespace tau::shora::test
{
namespace
{
using mode = logged_session::mode;
using policy = power_cut_policy;
constexpr auto page = 4_KiB;
constexpr std::uint64_t old_file = 2, stream = 3, other = 4;
constexpr std::size_t backlog = 1536;

struct volume
{
    v9_rig rig;
    std::shared_ptr<v9_media> media;
    std::shared_ptr<v9_device> leg;

    explicit volume(std::uint64_t log_bytes = 1_GiB, bool groups = false)
        : rig({raid_layout::raid10, 4},
              7,
              groups ? 512_MiB : 128_MiB,
              {4096, groups ? 16384U : 8192U, groups ? 16384U : 8192U, 0, 0})
        , media(std::make_shared<v9_media>("leg", log_bytes))
    {
        {
            auto array = rig.create(5, 64_KiB);
            array->create_volume("vol", 5);
            shora_fs fs(*array, "vol", shora_fs::mode::format, groups ? 49152U : 12288U, 3);
            for (const auto* name : {"old", "stream", "other"})
            {
                fs.create(name);
            }
            const byte_buffer chunk(1_MiB, 200);
            for (unsigned i = 0; i < 2 * backlog * page / chunk.size(); ++i)
            {
                fs.write(old_file, i * chunk.size(), chunk);
                fs.write(other, i * chunk.size(), chunk);
            }
            fs.sync();
        }
        rig.restart();
        leg = std::make_shared<v9_device>(media, rig.metadata.scheduler);
        write_log_fence::arena_plan plan;
        write_log_fence::bind(members(), "vol", logs(), write_log_fence::mode::single, {}, &plan);
        logged_session fs(members(), "vol", logs(), mode::writable);
        check(
            plan.pages == (groups ? 49152U : 12288U) && plan.live_slots == plan.pages * 24 - fs.stats().free_slots,
            "wrong live slot allowance"
        );
        const auto frames = ((log_bytes - 8_KiB) / 8_MiB - 1) * 1819;
        check(
            plan.overwrites == frames && plan.recommended_pages == (plan.live_slots + 25 * frames + 23) / 24,
            "wrong overwrite arena allowance"
        );
        fs.drain();
        fs.close();
    }

    volume(const volume& live, policy how, std::size_t seed = 0)
        : rig(live.rig.fork(how, seed))
        , media(std::make_shared<v9_media>(*live.media))
    {
        live.leg->cut_into(*media, how, device_seed(seed, 2, 0));
        leg = std::make_shared<v9_device>(media, rig.metadata.scheduler);
    }

    zoned_file_set members() const
    {
        return {rig.metadata.devices, rig.devices};
    }

    write_log::devices logs() const
    {
        return {leg};
    }
};

void scheduling()
{
    for (const auto bytes : {16_GiB, 32_GiB, 64_GiB})
    {
        const volume disk(bytes);
        logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
        const auto space = fs.stats();
        check(space.free_frames == (bytes / 8_MiB - 2) * 1819, "truncated frame allowance");
        check(fs.write_room() == space.free_slots / 25, "missed the smaller file arena");
    }

    {
        const volume disk(32_MiB + 8_KiB);
        logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
        check(fs.stats().free_frames == 16384 && fs.write_room() == 3ULL * 1819, "counted a partial floor twice");
    }

    cli::drive_load load;
    load.sample(1, 0, 0, 0, 0);
    check(load.defer(2, 64, 64, 100000, 0), "eager short install");
    check(!load.defer(52, 64, 64, 100000, 0), "missed short idle gap");
    load.started();
    load.sample(60, 64_KiB, 1, 0, 0);
    check(load.defer(61, 20000, 20000, 100000, 0), "ignored a single seek");
    check(!load.defer(62, 20000, 20000, 1000, 0), "missed credit pressure");
    check(!load.defer(157, 20000, 20000, 100000, 0), "held drives after reads stopped");
    load.sample(160, 64_KiB, 1, 4_KiB, 0);
    check(load.defer(161, 20000, 20000, 100000, 0), "ignored outstanding read");
    load.sample(170, 64_KiB, 1, 0, 4_MiB);
    load.sample(210, 64_KiB, 1, 0, 8_MiB);
    check(load.defer(231, 20000, 20000, 100000, 0), "missed stream hysteresis");

    // Both directions of a 40 MiB/s stream leave the drives available
    // for an early group. Sample on either side of a command boundary.
    for (bool writing : {false, true})
    {
        cli::drive_load light;
        for (unsigned t = 25; t <= 1000; t += 8)
        {
            const auto count = t / 25;
            const auto bytes = count * 1_MiB;
            light.sample(t, writing ? 0 : bytes, writing ? 0 : 16 * count, 0, writing ? bytes : 0);
            check(light.defer(t, 20000, 20000, 900000, 100) == (t < 125), "light stream blocked write-back");
        }
    }

    cli::drive_load startup;
    startup.sample(1000, 0, 0, 0, 1_MiB);
    check(startup.defer(1000, 20000, 20000, 900000, 0), "missed initial direct sample");
    check(!startup.defer(1040, 20000, 20000, 900000, 0), "idle direct sample blocked placement");

    startup.sample(1200, 0, 0, 0, 2_MiB);
    check(startup.defer(1200, 21000, 20000, 900000, 0), "stacked placement behind a barrier");
    check(!startup.defer(1201, 21000, 20000, 500, 0), "resumed stream ignored pressure");

    cli::drive_load parallel;
    for (std::uint64_t t = 1; t < 100; ++t)
    {
        parallel.sample(8 * t, t * 256_KiB, 4 * t, 2_MiB, 0);
        check(parallel.defer(8 * t, 20000, 20000, 900000, 0), "mistook queued seeks for streaming");
    }

    cli::drive_load seeks;
    seeks.sample(1, 4_KiB, 1, 0, 0);
    check(seeks.defer(1, 20000, 20000, 100000, 100), "missed seek protection");
    seeks.sample(40, 8_KiB, 2, 0, 0);
    seeks.sample(180, 12_KiB, 3, 0, 0);
    check(seeks.defer(301, 50000, 50000, 50001, 100), "early seek drain");
    check(!seeks.defer(301, 50000, 50000, 50000, 100), "seeks consumed burst reserve");
    seeks.started();
    check(seeks.defer(302, 51000, 35000, 55000, 100), "no gap between groups");
    seeks.sample(310, 16_KiB, 4, 0, 0);
    check(seeks.defer(381, 60000, 44000, 40000, 100), "missing proportional gap");
    check(!seeks.defer(382, 60000, 44000, 40000, 100), "gap did not shorten under pressure");
    seeks.sample(450, 20_KiB, 5, 0, 0);
    seeks.sample(590, 24_KiB, 6, 0, 0);
    check(!seeks.defer(640, 61000, 30000, 55000, 100), "lost seek hysteresis");
    check(seeks.defer(641, 61000, 30000, 61000, 100), "failed to resume seek deferral");

    for (bool small : {false, true})
    {
        cli::drive_load recovered;
        for (std::uint64_t i = 1; i <= 51; ++i)
        {
            recovered.sample(8 * i, i * 4_MiB, i * (small ? 64 : 2), 4_MiB, 0);
            const auto due = i % 17 == 0;
            check(recovered.defer(8 * i, 50000, 35000, 90000, 128, true) != due, "read starved a half-full log");
            if (due)
            {
                recovered.started();
            }
        }
    }

    // Same space, different remaining times. No pacing once a
    // whole additional turn fits, even at high occupancy.
    std::mt19937 rng(4721); // NOLINT(bugprone-random-generator-seed) Reproducible turn lengths.
    for (unsigned i = 0; i < 2000; ++i)
    {
        cli::retirement_clock clock;
        const auto width = 512 + rng() % 15873;
        const auto cost = 30000 + rng() % 330000;
        const auto turn = width * cost;
        clock.begin(0, width);
        clock.finish(turn, width);
        clock.begin(turn, width);
        check(!clock.reserve(turn, 3 * width) && !clock.reserve(turn, 3 * width), "early write pacing");
        clock.reserve(turn, width);
        check(clock.reserve(turn, width) >= cost, "ignored measured retirement");
        check(!clock.reserve(2 * turn, width) && !clock.reserve(2 * turn, width), "ignored elapsed service");
    }
}

// A mounted log can need its recovery checkpoint first.
void start(logged_session& fs, std::mutex& mutex)
{
    fs.enable_pipeline(mutex, io::backend::inline_only);
    std::unique_lock guard(mutex);
    while (fs.remap_pending())
    {
        fs.background_step(guard, fs.background_budget(), true);
    }
}

// Losing the last inline image must not turn a long namespace prefix
// into an empty grouped trial. Keep the stream's idle deadline until
// pressure, then make progress even when the first edit is a deletion.
void namespace_stream()
{
    const volume disk(4_GiB);
    auto now = shora_fs::unix_ns();
    std::mutex mutex;
    logged_session fs(disk.members(), "vol", disk.logs(), mode::writable, {}, [&] { return now; });
    start(fs, mutex);
    std::unique_lock guard(mutex);
    fs.create("old-name");
    fs.drain();
    fs.unlink("old-name");
    for (unsigned i = 0; i < 2050; ++i)
    {
        const auto name = std::to_string(i);
        fs.create(name);
        fs.unlink(name);
    }
    check(fs.needs_service(), "idle names did not wake installer");
    fs.append(stream, byte_buffer(1_MiB, 17));
    check(fs.service_delay_ms() == 200, "namespace forced a barrier at stream start");
    now += 200000000;
    check(fs.needs_service() && fs.background_budget() > 4096, "missed namespace deadline");
    const auto before = fs.stats();
    const auto step = fs.background_step(guard, fs.background_budget());
    check(step.edits && fs.stats().applied > before.applied, "empty namespace turn");
    fs.drain();
    check(!fs.lookup("old-name") && fs.read(stream, 0, 1_MiB) == byte_buffer(1_MiB, 17), "wrong installed suffix");
}

// A group commit between two appends must not turn the second
// request into sixteen inline frames just because cold pages remain.
void mixed_stream()
{
    const volume disk(4_GiB);
    std::mutex mutex;
    logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
    start(fs, mutex);
    const std::unique_lock guard(mutex);
    const byte_buffer chunk(1_MiB, 41);
    fs.append(stream, chunk);
    for (unsigned i = 0; i < logged_session::batch_pages; ++i)
    {
        fs.write(other, i * page, byte_buffer(page, 17));
    }
    fs.sync();
    const auto before = fs.stats();
    fs.append(stream, chunk);
    const auto after = fs.stats();
    check(after.referenced_pages == 512 && before.dirty_bytes == after.dirty_bytes, "stream switched to inline");
    fs.drain();
    check(fs.read(stream, 1_MiB - page, 2 * page) == byte_buffer(2 * page, 41), "wrong stream boundary");
}

// Clipping the middle of a reference must retain both sides, including
// the original page CRC states. Exercise the FUSE prepared-page path.
void split_stream()
{
    const volume disk(4_GiB);
    byte_buffer expected(1_MiB, 29);
    const auto verify = [&](const logged_session& fs)
    {
        check(fs.read(stream, 0, 1_MiB) == expected, "lost reference fragment");
        check(fs.stat(stream)->allocated == 1_MiB - 2 * page, "wrong split allocation");
        using kind = shora_fs::seek_target;
        check(fs.seek(stream, page + 13, kind::hole) == 35 * page, "early hole inside reference");
        check(fs.seek(stream, 35 * page, kind::data) == 37 * page, "missing right fragment");
    };
    {
        std::mutex mutex;
        logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
        start(fs, mutex);
        std::unique_lock guard(mutex);
        fs.append(stream, expected);
        const write_log::prepared_page image(byte_buffer(page, 53), stream, 9 * page);
        fs.write(stream, image.offset, *image.bytes, false, &image);
        std::ranges::copy(*image.bytes, expected.begin() + 9 * page);
        fs.punch_hole(stream, 35 * page, 2 * page);
        std::fill_n(expected.begin() + 35 * page, 2 * page, 0);
        fs.truncate(stream, 1_MiB - 123);
        expected.resize(1_MiB - 123);
        fs.sync();
        verify(fs);
        fs.write(stream, 0, byte_buffer(1_MiB, 97));
    }
    const volume cut(disk, policy::drop_all);
    logged_session replay(cut.members(), "vol", cut.logs(), mode::writable);
    verify(replay);
    replay.drain();
    verify(replay);
    replay.audit();
}

// Early body transfer waits while the group holds a direct write that
// no member barrier covers yet. Without one it starts before the commit.
void early_body()
{
    for (const bool dirty : {false, true})
    {
        const volume disk(4_GiB);
        std::mutex mutex;
        logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
        start(fs, mutex);
        const std::unique_lock guard(mutex);
        fs.drain();
        if (dirty)
        {
            fs.append(stream, byte_buffer(1_MiB, 61));
        }
        std::atomic<std::size_t> bytes = 0;
        disk.leg->observe_write = [&](auto, std::size_t count) { bytes += count; };
        const byte_buffer data(page, 62);
        for (unsigned i = 0; i < 96; ++i)
        {
            const write_log::prepared_page image(data, other, i * page);
            fs.write(other, image.offset, *image.bytes, false, &image);
        }
        check(dirty ? !bytes : bytes >= 128_KiB, "wrong order of body and direct data");
        fs.sync();
        disk.leg->observe_write = {};
        check(bytes >= 96 * page && fs.read(other, 95 * page, page) == data, "incomplete body");
    }
}

std::uint64_t place(std::size_t i)
{
    return i * 7919 % backlog * 2 * page;
}

// Changing files widens the pessimistic bound of a turn at once. Only
// a trial with the exact paths can then take more than a few pages.
std::uint64_t target(std::size_t i)
{
    return i % 2 ? other : old_file;
}

byte_buffer image(std::size_t i)
{
    byte_buffer result(page, static_cast<std::uint8_t>(1 + i % 199));
    return result;
}

// References split a random backlog into three runs. The first comes
// before the backlog could divert it. Rewrite a few early pages, so
// that they are hot in the middle run.
void fill(logged_session& fs)
{
    const byte_buffer chunk(1_MiB, 77);
    for (std::size_t i = 0; i < backlog; ++i)
    {
        if (i == logged_session::batch_pages / 2 || i == backlog / 2)
        {
            fs.append(stream, chunk);
        }
        if (i == backlog / 4)
        {
            for (std::size_t hot = 0; hot < 8; ++hot)
            {
                fs.write(target(hot), place(hot), image(hot + 100));
            }
        }
        fs.write(target(i), place(i), image(i));
    }
}

void verify(const logged_session& fs)
{
    for (std::size_t i = 0; i < backlog; ++i)
    {
        check(fs.read(target(i), place(i), page) == image(i < 8 ? i + 100 : i), "lost page of a mixed turn");
        check(fs.read(target(i), place(i) + page, page) == byte_buffer(page, 200), "changed a neighbour");
    }
    for (std::uint64_t at = 0; at < 2_MiB; at += 1_MiB)
    {
        check(fs.read(stream, at, 1_MiB) == byte_buffer(1_MiB, 77), "lost reference of a mixed turn");
    }
}

// One turn takes the images, both references and the few hot pages.
// Cut the power at each native barrier of it, then after the turn.
void mixed_turn()
{
    volume disk;
    std::vector<volume> cuts;
    {
        std::mutex mutex;
        logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
        start(fs, mutex);
        std::unique_lock guard(mutex);
        fill(fs);
        fs.sync();
        const auto before = fs.stats();
        check(before.referenced_pages == 512, "references did not reach the log");
        auto& barrier = disk.rig.metadata.simulated.front()->before_barrier;
        barrier = [&]
        {
            cuts.emplace_back(disk, policy::drop_all);
            cuts.emplace_back(disk, policy::random_subset, cuts.size());
        };
        const auto now = []
        {
            using namespace std::chrono;
            return static_cast<std::uint64_t>(
                duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count()
            );
        };
        const auto begin = now();
        auto result = fs.background_step(guard, fs.background_budget(), false, {}, {}, begin);
        const auto end = now();
        result.timing.end(end);
        barrier = {};
        std::uint64_t sum = 0;
        for (const auto& stage : result.timing.stages)
        {
            sum += stage.ns;
        }
        check(
            sum >= (end - begin) * 98 / 100 && sum <= (end - begin) * 102 / 100,
            "turn time double counted or missing"
        );
        for (auto stage :
             {log_stage::select,
              log_stage::commit_before,
              log_stage::freeze,
              log_stage::replay,
              log_stage::pack,
              log_stage::tree,
              log_stage::seal,
              log_stage::append,
              log_stage::index_build,
              log_stage::index_write,
              log_stage::index_compare,
              log_stage::flush,
              log_stage::certificate,
              log_stage::paths,
              log_stage::pack_check,
              log_stage::retire,
              log_stage::floor})
        {
            const auto& sample = result.timing.stages[static_cast<std::size_t>(stage)];
            check(sample.count && sample.ns, "missed an installation phase");
        }
        const auto after = fs.stats();
        check(after.applied - before.applied >= 1000 && result.pages >= 990, "short mixed turn");
        check(after.referenced_pages < before.referenced_pages && !result.carried, "a hot page cut the turn");
        cuts.emplace_back(disk, policy::drop_all);
        verify(fs);
    }
    check(cuts.size() >= 5, "missing power cuts");
    for (const auto& cut : cuts)
    {
        logged_session fs(cut.members(), "vol", cut.logs(), mode::writable);
        verify(fs);
        fs.drain();
        verify(fs);
        fs.audit();
    }
}

// Many hot pages stay in the log, even if that means a shorter turn.
void hot_backlog()
{
    const volume disk;
    std::mutex mutex;
    logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
    start(fs, mutex);
    std::unique_lock guard(mutex);
    for (std::size_t i = 0; i < 1024; ++i)
    {
        fs.write(target(i), place(i), image(i));
        if (i % 3 == 2)
        {
            fs.write(target(i), place(i), image(i + 1));
        }
    }
    fs.sync();
    const auto before = fs.stats();
    check(before.retained_bytes == 341 * page, "pages are not hot");
    for (unsigned turn = 0; turn < 8; ++turn)
    {
        fs.background_step(guard, fs.background_budget());
    }
    check(fs.stats().retained_bytes == before.retained_bytes, "placed a large hot set");
}

// Exercise the worker deadlines, including replay of obsolete versions.
// The last rewrite is still recent at the first page's absolute limit.
void hot_expiry()
{
    const volume disk;
    std::mutex mutex;
    const auto epoch = shora_fs::unix_ns();
    auto stamp = epoch;
    logged_session fs(disk.members(), "vol", disk.logs(), mode::writable, {}, [&] { return stamp; });
    start(fs, mutex);
    std::unique_lock guard(mutex);
    for (unsigned pass = 0; pass < 200; ++pass)
    {
        for (unsigned i = 0; i < 128; ++i)
        {
            stamp = epoch + (pass * 9000LL + i) * 1000000;
            fs.write(old_file, i * page, image(pass));
        }
        if (pass == 0)
        {
            continue;
        }
        fs.sync();
        check(!fs.needs_service() && fs.stats().retained_bytes == 128 * page, "early hot placement");
    }
    stamp = epoch + 1800LL * 1000000000;
    check(fs.needs_service() && !fs.can_defer(), "load can defer the oldest hot page");
    for (unsigned turns = 0; fs.stats().dirty_bytes; ++turns)
    {
        check(turns < 32, "stalled hot cohort");
        const auto result = fs.background_step(guard, fs.background_budget());
        check(!result.pages || result.pages == 128, "split hot cohort");
    }
    check(fs.read(old_file, 127 * page, page) == image(199), "lost the last hot rewrite");
}

// A large stream behind a deep backlog may put one worker turn into
// the log. After that it waits for a place on the members.
void bounded_bypass()
{
    const volume disk;
    std::mutex mutex;
    logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
    start(fs, mutex);
    const std::scoped_lock guard(mutex);
    // The remaining backlog has to look deep even behind the burst.
    for (std::size_t i = 0; i < 2 * backlog; ++i)
    {
        fs.write(old_file, i * page, image(i));
    }
    for (std::size_t i = 0; i < 3 * backlog; ++i)
    {
        fs.write(other, 2 * i * page, image(i));
    }
    fs.sync();
    const auto before = fs.stats().dirty_bytes;
    const byte_buffer chunk(1_MiB, 91);
    for (unsigned i = 0; i < 40; ++i)
    {
        fs.append(stream, chunk);
        // A new group can hold more inline frames.
        fs.sync();
    }
    const auto s = fs.stats();
    check(s.dirty_bytes - before <= 16_MiB && s.referenced_pages >= 24_MiB / page, "stream stayed in the log");
}

// The first direct reference is still thousands of frames away. A
// single turn retiring only inline pages must let the first waiter in.
void rewrite_window()
{
    const volume disk(64_MiB);
    const byte_buffer chunk(1_MiB, 93);
    {
        std::mutex mutex;
        logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
        start(fs, mutex);
        std::unique_lock guard(mutex);
        for (std::size_t i = 0; i < 2 * backlog; ++i)
        {
            fs.write(other, i * page, image(i));
        }
        fs.sync();
        const auto reads = fs.stats().range_nodes;
        std::uint64_t accepted = 0;
        try
        {
            for (; accepted < 129; ++accepted)
            {
                fs.write(old_file, 0, chunk);
            }
        }
        catch (const logged_session::append_retry&)
        {
            // This refusal must use the ordered direct queue.
            check(fs.stats().visible == 2 * backlog + accepted, "refused rewrite changed the prefix");
        }
        const auto before = fs.stats();
        check(accepted >= 96 && accepted < 128, "no room left for a waiting rewrite");
        check(before.range_nodes == reads, "walked the dense tree on direct rewrite");
        // Later inline writes may pass the waiter, but cannot spend the
        // allowance returned by the original prefix.
        for (std::size_t i = 0; i < 1024; ++i)
        {
            fs.write(stream, i * page, image(i));
        }
        const auto result = fs.background_step(guard, 1024, true);
        check(result.pages == 1024 && fs.stats().referenced_pages == before.referenced_pages, "reached a reference");
        fs.write(old_file, 12_MiB - 512_KiB, chunk);
        fs.sync();
        check(fs.stat(old_file)->allocated == 12_MiB + 512_KiB, "charged the covered half twice");
        check(fs.stats().referenced_pages == (accepted + 1) * 256, "lost hidden reference charges");
    }
    const volume cut(disk, policy::drop_all);
    logged_session replay(cut.members(), "vol", cut.logs(), mode::writable);
    check(replay.read(old_file, 12_MiB - 512_KiB, chunk.size()) == chunk, "lost retried rewrite");
    check(replay.read(other, 1024 * page, page) == image(1024), "lost inline suffix");
    replay.drain();
    replay.audit();
}

// A reference-only sweep can otherwise expand a whole window in one
// turn. Even hidden versions have to be replayed and retired.
void rewrite_turn()
{
    const volume disk;
    std::mutex mutex;
    logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
    start(fs, mutex);
    std::unique_lock guard(mutex);
    const byte_buffer chunk(1_MiB, 94);
    for (unsigned i = 0; i < 144; ++i)
    {
        fs.write(old_file, 0, chunk);
    }
    fs.sync();
    const auto result = fs.background_step(guard, fs.background_budget(), true);
    check(result.edits == 1 && !result.pages, "expected a reference sweep");
    check(fs.stats().referenced_pages == 16_MiB / page, "unbounded direct rewrite turn");
    fs.drain();
    check(fs.read(old_file, 0, chunk.size()) == chunk, "lost last rewrite");
    fs.audit();
}

// Mix fresh pages with an interleaved duplicate lane. The survivors
// do not end on a stripe. A trial must not strand them behind copies.
void idle_groups()
{
    const volume disk(4_GiB, true);
    std::int64_t now = 0;
    std::mutex mutex;
    constexpr unsigned pages = 6001;
    {
        logged_session fs(disk.members(), "vol", disk.logs(), mode::writable, {}, [&] { return now; });
        start(fs, mutex);
        std::unique_lock guard(mutex);
        for (unsigned i = 0; i < pages; ++i)
        {
            const auto at = i / 2 * page;
            fs.write(target(i), at, image(i));
            if (i % 7 == 0)
            {
                fs.write(target(i), at, image(i + 1));
            }
        }
        fs.sync();
        const auto result = fs.background_step(guard, fs.background_budget());
        check(result.pages == pages && !result.carried, "a second touch split the group");
        check(fs.read(old_file, 0, page) == image(1), "wrong grouped replacement");

        // Only the latest image of an active hot set should leave.
        for (unsigned pass = 0; pass < 4; ++pass)
        {
            for (unsigned i = 0; i < pages; ++i)
            {
                fs.write(target(i), i / 2 * page, image(i + pass));
            }
            now += 1000000000;
        }
        fs.sync();
        check(!fs.needs_service(), "placed an active hot set");
        now += 60000000000;
        std::uint64_t largest = 0;
        while (fs.stats().visible != fs.stats().applied)
        {
            const auto step = fs.background_step(guard, fs.background_budget());
            check(step.edits || step.fold, "stalled expired group");
            largest = std::max(largest, step.pages);
        }
        check(largest > 4096, "expired rewrites trickled out");
    }
    const volume cold(disk, policy::drop_all);
    const logged_session replay(cold.members(), "vol", cold.logs(), mode::read_only);
    check(replay.read(old_file, 0, page) == image(3), "wrong expired replacement");
}

void active_blocker()
{
    const volume disk(4_GiB, true);
    std::int64_t now = 0;
    logged_session fs(disk.members(), "vol", disk.logs(), mode::writable, {}, [&] { return now; });
    std::mutex mutex;
    start(fs, mutex);
    std::unique_lock guard(mutex);
    for (unsigned i = 0; i < 6000; ++i)
    {
        fs.write(target(i), i / 2 * page, image(i));
        if (i == 100)
        {
            fs.write(target(i), i / 2 * page, image(20));
            fs.write(target(i), i / 2 * page, image(21));
        }
    }
    fs.sync();
    now = 8000000000;
    check(!fs.background_step(guard, fs.background_budget()).edits, "split a group at an active page");
    check(fs.service_delay_ms() == 2000, "missed blocker expiry");
    now += 2000000000;
    const auto step = fs.background_step(guard, fs.background_budget());
    check(step.pages == 6000 && !step.carried, "stalled behind an idle rewrite");
}

void overlapping_stream()
{
    const volume disk(4_GiB);
    std::int64_t now = 0;
    std::mutex mutex;
    {
        logged_session fs(disk.members(), "vol", disk.logs(), mode::writable, {}, [&] { return now; });
        start(fs, mutex);
        std::unique_lock guard(mutex);
        for (unsigned i = 0; i < 12 * 256; i += 4)
        {
            fs.write(old_file, i * page, image(i));
        }
        fs.sync();
        now = 29999000000;
        const byte_buffer chunk(1_MiB, 99);
        for (unsigned i : {0, 2, 1, 3})
        {
            fs.write(old_file, i * 1_MiB, chunk);
            now += 5000000;
            check(!fs.needs_service(), "placed the next range of a rewrite");
        }
        fs.sync();
        now += 200000000;
        check(fs.needs_service(), "missed an interrupted rewrite");
        fs.write(old_file, 4_MiB, chunk);
        fs.write(other, 0, image(91));
        check(fs.needs_service(), "deferred unrelated dirty data");
        fs.sync();
    }
    const volume cold(disk, policy::drop_all);
    logged_session replay(cold.members(), "vol", cold.logs(), mode::writable);
    check(replay.read(old_file, 0, 5_MiB) == byte_buffer(5_MiB, 99), "lost covering references");
    check(replay.read(old_file, 5_MiB, page) == image(5_MiB / page), "lost uncovered page");
    replay.drain();
    replay.audit();
}

// A direct suffix hides an entire inline prefix. Even one later
// inline write used to limit each retirement to 1,024 frames.
void superseded_group()
{
    const volume disk(4_GiB, true);
    std::mutex mutex;
    const byte_buffer chunk(1_MiB, 99);
    {
        logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
        start(fs, mutex);
        std::unique_lock guard(mutex);
        for (unsigned i = 0; i < 6144; ++i)
        {
            fs.write(old_file, i % 3072 * page, image(i));
        }
        const auto cut = fs.stats().visible;
        for (unsigned i = 0; i < 12; ++i)
        {
            fs.write(old_file, i * 1_MiB, chunk);
        }
        fs.write(other, 0, image(77));
        fs.sync();
        const auto step = fs.background_step(guard, fs.background_budget(), true);
        const auto space = fs.stats();
        check(step.edits && !step.carried && !step.pages && space.applied == cut, "short obsolete prefix");
        check(space.referenced_pages == 3072 && space.dirty_bytes == page, "released the live suffix");
    }
    const volume cold(disk, policy::drop_all);
    logged_session replay(cold.members(), "vol", cold.logs(), mode::writable);
    check(replay.read(old_file, 11_MiB, 1_MiB) == chunk, "lost suffix reference");
    check(replay.read(other, 0, page) == image(77), "lost suffix image");
    replay.drain();
    replay.audit();
}

void grouped_close()
{
    const volume disk(4_GiB, true);
    {
        cli::logged_mount fs(disk.members(), "vol", disk.logs(), true, 0, false);
        for (unsigned i = 0; i < 6000; ++i)
        {
            fs.write(target(i), i / 2 * page, image(i), false);
        }
        fs.finish(true);
        const auto s = fs.log_stats();
        check(!s.dirty && s.pages == 6000 && s.batches == 1 && !s.background, "short unmount packs");
        check(s.profile.turns.count && s.profile.turns.ns, "missing shutdown profile");
    }
    const volume cold(disk, policy::drop_all);
    const logged_session replay(cold.members(), "vol", cold.logs(), mode::read_only);
    const auto space = replay.stats();
    check(space.applied == space.visible && replay.read(other, 2999 * page, page) == image(5999), "short drain");
}

void wide_turn()
{
    using namespace std::chrono_literals;
    const volume disk;
    std::mutex mutex;
    logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
    start(fs, mutex);
    std::unique_lock guard(mutex);
    for (std::size_t i = 0; i < 4 * backlog; ++i)
    {
        fs.write(target(i), (i * 7919 % (4 * backlog)) / 2 * page, image(i));
    }
    fs.sync();
    // During replay the destination of a trial is still provisional.
    // The first waiter must get its place when the edit fits, before
    // verification finishes and the queue closes again.
    std::future<bool> client;
    std::promise<void> entered;
    const byte_buffer chunk(1_MiB, 92);
    disk.leg->observe_read = [&](auto, auto)
    {
        if (!client.valid())
        {
            client = std::async(
                std::launch::async,
                [&]
                {
                    const std::scoped_lock lock(mutex);
                    entered.set_value();
                    if (!fs.wait_for_flush())
                    {
                        return false;
                    }
                    fs.write(old_file, 0, chunk);
                    return fs.stats().queued_pages == chunk.size() / page;
                }
            );
            check(entered.get_future().wait_for(10s) == std::future_status::ready, "locked trial replay");
        }
    };
    auto& barrier = disk.rig.metadata.simulated.front()->before_barrier;
    barrier = [&]
    {
        if (client.valid())
        {
            client.wait_for(10s);
        }
    };
    unsigned slices = 0;
    const auto result = fs.background_step(guard, fs.background_budget(), true, [&] { ++slices; });
    barrier = {};
    disk.leg->observe_read = {};
    guard.unlock();
    check(client.valid() && client.get(), "missed the reserved queue");
    guard.lock();
    check(result.edits == 1 && result.pages >= 2048 && slices >= result.pages / 128, "short or unsliced shared turn");
    fs.drain();
    check(fs.read(old_file, 0, chunk.size()) == chunk, "lost queued rewrite");
    fs.audit();
}

// Leave a little reserved space behind a refused append. A later and
// smaller one would fit, but it must not overtake. Inline writes may.
void ordered_retry()
{
    using namespace std::chrono_literals;
    const volume disk;
    cli::logged_mount fs(disk.members(), "vol", disk.logs(), true, 1_MiB, false);
    std::promise<void> entered;
    std::promise<void> release;
    const auto resume = release.get_future().share();
    std::atomic<bool> first = false;
    std::atomic<bool> stalled = false;
    auto& barrier = disk.rig.metadata.simulated.front()->before_barrier;
    std::optional<cli::log_maintenance> worker;
    std::atomic<unsigned> sequence = 0;
    unsigned names = 0;
    const auto write = [&](std::uint64_t ino, std::uint64_t at, std::size_t bytes)
    {
        const byte_buffer data(bytes, static_cast<std::uint8_t>(ino));
        unsigned order = 0;
        auto lock = worker->acquire(false, true);
        worker->request(
            lock,
            [&]
            {
                order = ++sequence;
                fs.write(ino, at, data, false);
            }
        );
        return order;
    };
    const auto retries = [&]
    {
        const auto lock = worker->acquire(true);
        return fs.log_stats().retries;
    };
    barrier = [&]
    {
        if (first.exchange(false))
        {
            entered.set_value();
            // The assertion count belongs to the main thread.
            stalled = resume.wait_for(40s) != std::future_status::ready;
        }
    };
    // Enough namespace edits start a turn without any dirty image, so
    // that no append can divert to the log. The first turn may have to
    // finish recovery.
    const auto create = [&](unsigned count)
    {
        for (unsigned i = 0; i < count; ++i)
        {
            auto lock = worker->acquire();
            worker->request(lock, [&] { fs.create(std::to_string(names++), shora_fs::root, {}); });
        }
    };
    const auto turns = [&]
    {
        const auto lock = worker->acquire(true);
        return fs.log_stats().batches;
    };
    worker.emplace(fs);
    create(128);
    for (unsigned i = 0; i < 1500 && !turns(); ++i)
    {
        std::this_thread::sleep_for(10ms);
    }
    check(turns(), "no first turn");
    first = true;
    create(256);
    const bool held = entered.get_future().wait_for(15s) == std::future_status::ready;
    std::future<unsigned> large;
    std::future<unsigned> small;
    bool passed = false;
    unsigned inlined = 0;
    if (held)
    {
        for (unsigned i = 0; i < 15; ++i)
        {
            write(stream, i * 1_MiB, 1_MiB);
        }
        write(stream, 15_MiB, 512_KiB);
        const auto refused = [&](unsigned count, auto& client)
        {
            for (unsigned i = 0; i < 1500 && retries() < count; ++i)
            {
                if (client.wait_for(10ms) == std::future_status::ready)
                {
                    return false;
                }
            }
            return retries() >= count;
        };
        const auto before = static_cast<unsigned>(retries());
        large = std::async(std::launch::async, write, stream, 15_MiB + 512_KiB, 1_MiB);
        passed = !refused(before + 1, large);
        small = std::async(std::launch::async, write, other, 0, 256_KiB);
        passed |= !refused(before + 2, small);
        inlined = write(old_file, page, page);
    }
    release.set_value();
    check(held && !stalled, "no installation");
    const auto older = large.get();
    const auto later = small.get();
    check(!passed && older < later, "a later append overtook a refused one");
    check(inlined, "an inline write waited for the appends");
    {
        const auto lock = worker->acquire(true);
        fs.sync();
    }
    worker.reset();
    // The worker may still have been flushing until here.
    barrier = {};
    const auto stats = fs.log_stats();
    check(stats.profile.refused.count >= 2 && stats.profile.refused.ns, "missed credit waits");
    check(stats.profile.turns.count >= stats.background && stats.profile.cpu_ns, "missed worker time");
    fs.finish(true);
}
} // namespace

void logged_turn_tests()
{
    if (per_request_durability)
    {
        return;
    }
    scheduling();
    namespace_stream();
    mixed_stream();
    split_stream();
    early_body();
    mixed_turn();
    hot_backlog();
    hot_expiry();
    bounded_bypass();
    rewrite_window();
    rewrite_turn();
    idle_groups();
    active_blocker();
    overlapping_stream();
    superseded_group();
    grouped_close();
    wide_turn();
    ordered_retry();
}
} // namespace tau::shora::test
