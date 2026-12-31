// Reproduce the writable mount's guard and read path. Count submissions
// before completions, separately from synchronous index reads.
#include <tau/shora/device/timed_device.hpp>
#include <tau/shora/fs/shora_fs.hpp>
#include <tau/shora/io/engine.hpp>
#include "../support/cases.hpp"
#include "../support/read_timing.hpp"
#include "../support/v9.hpp"

#include <bit>
#include <condition_variable>
#include <deque>
#include <future>
#include <iostream>
#include <latch>
#include <numeric>
#include <set>

namespace tau::shora::test
{
namespace
{
constexpr auto unit = 64_KiB, page = 4_KiB, length = 64_MiB;
constexpr unsigned clients = 32;

void label(byte_buffer& bytes, std::size_t offset, std::size_t stride = page)
{
    for (std::size_t i = 0; i < bytes.size(); i += stride)
    {
        bytes[i] = static_cast<std::uint8_t>((offset + i) / page);
        bytes[i + 1] = static_cast<std::uint8_t>((offset + i) / 1_MiB);
        bytes[i + 2] = static_cast<std::uint8_t>((offset + i) / 256_MiB);
    }
}

v9_rig seed(
    unsigned version,
    std::size_t size = length,
    physical_geometry geometry = hc620_geometry,
    std::size_t prefix = 0
)
{
    v9_rig rig({raid_layout::raid10, 4}, 12, 32_MiB, geometry);
    auto array = rig.create(8, unit);
    array->create_volume("files", 8);
    shora_fs fs(*array, "files", shora_fs::mode::format, 512, version);
    if (prefix)
    {
        fs.enable_append_batching(true, 8_MiB, true, true);
        fs.write(fs.create("prefix").ino, 0, byte_buffer(prefix, 1));
    }
    const auto ino = fs.create("large").ino;
    byte_buffer data(1_MiB);
    for (std::size_t pos = 0; pos < size; pos += data.size())
    {
        label(data, pos, size > length ? unit : page);
        fs.write(ino, pos, data);
    }
    fs.sync();
    array->close();
    return rig;
}

struct lane
{
    std::shared_ptr<native_io_counts> counts = std::make_shared<native_io_counts>();
    std::map<std::size_t, unsigned> sizes;
    std::map<std::uint64_t, std::deque<std::size_t>> lengths;
    unsigned depth = 0, peak = 0;
};

void count_members(v9_rig& rig, std::array<lane, 4>& lanes)
{
    for (unsigned m = 0; m < 4; ++m)
    {
        rig.devices[m] = std::make_shared<counted_zoned_device>(rig.devices[m], lanes[m].counts);
    }
}

auto scratch(const char* id)
{
    return std::make_shared<v9_device>(std::make_shared<v9_media>(id, 1_MiB), std::make_shared<simulation_scheduler>());
}

// A single job keeps sixteen 1 MiB requests outstanding. Choose among
// the four oldest (a worker per callback), or shuffle the whole queue
// for a more severe permutation. Assign offsets in guard order.
constexpr unsigned requests = 256;
constexpr auto shifted = 3 * unit + page;

void queued_scan(const v9_rig& image, unsigned disorder, std::size_t window, std::size_t prefix = 0)
{
    v9_rig rig(image);
    std::array<lane, 4> lanes;
    count_members(rig, lanes);
    array_options options;
    options.retain_single_shards = true;
    options.readahead_window = window;
    options.io = std::make_shared<io::engine>(io::backend::simulated, 620);
    options.stripe_stage = scratch("stripe");
    auto array = rig.open(true, options);
    shora_fs fs(*array, "files", shora_fs::mode::mount);
    cache_rig tier(64);
    fs.configure_cache(16_MiB, true, tier.cache);
    fs.configure_split_cache(64_MiB);
    fs.enable_staging(scratch("file"));
    const auto file = fs.lookup("large").value();
    const auto count = file.size / 1_MiB;
    const auto first = options.io->trace().size();
    const auto before = array->read_stats();
    const auto prior = fs.tree_stats();
    const auto events = rig.metadata.scheduler->events;
    for (unsigned m = 0; m < 4; ++m)
    {
        auto& l = lanes[m];
        l.counts->read = l.counts->reads = 0;
        l.counts->trace_read = [&](auto at, auto n)
        {
            l.lengths[at].push_back(n);
            ++l.sizes[n];
        };
        rig.metadata.simulated[m]->reads = 0;
    }

    std::mt19937 rng(620); // NOLINT(bugprone-random-generator-seed) Repeat the same arrivals.
    if (prefix == shifted && disorder == 4)
    {
        // Replay the 2 GiB crossing of the long probe at 256 MiB.
        // Two late requests in the old zone interrupt the new scan.
        rng.discard(2048 - 256);
    }
    std::mutex guard;
    std::vector<unsigned> queue(16);
    std::iota(queue.begin(), queue.end(), 0U);
    unsigned next = 16;
    std::array<std::future<void>, 4> workers;
    for (auto& worker : workers)
    {
        worker = std::async(
            std::launch::async,
            [&]
            {
                byte_buffer expected(1_MiB);
                for (unsigned i = 0; i < count / workers.size(); ++i)
                {
                    const std::scoped_lock lock(guard);
                    const auto it =
                        queue.begin()
                        + static_cast<std::ptrdiff_t>(rng() % std::min<std::size_t>(disorder, queue.size()));
                    const auto at = *it * 1_MiB;
                    queue.erase(it);
                    label(expected, at, unit);
                    check(fs.read(file.ino, at, expected.size()) == expected, "reordered scan data");
                    fs.touch_access(file.ino);
                    if (next < count)
                    {
                        queue.push_back(next++);
                    }
                }
            }
        );
    }
    for (auto& worker : workers)
    {
        worker.get();
    }

    // The simulator executes a batch in random order. Replay submissions
    // in issue order, matching their lengths by member and byte address.
    timing_model model(4, scan_disk());
    const auto trace = options.io->trace();
    unsigned active = 0;
    unsigned peak = 0;
    unsigned batches = 0;
    std::array<unsigned, 5> width{};
    std::array<std::set<std::uint64_t>, 2> fetched;
    unsigned mask = 0;
    for (const auto& e : std::span(trace).subspan(first))
    {
        check(e.op == io::opcode::read, "mutation in scan");
        for (unsigned m = 0; m < 4; ++m)
        {
            if (e.device != rig.devices[m].get())
            {
                continue;
            }
            auto& l = lanes[m];
            if (!e.completion)
            {
                l.peak = std::max(l.peak, ++l.depth);
                peak = std::max(peak, ++active);
                mask |= 1U << m;
                auto& lengths = l.lengths.at(e.offset);
                check(!lengths.empty(), "missing read length");
                for (std::size_t i = 0; i < lengths.front(); i += unit)
                {
                    check(fetched[m % 2].insert(e.offset + i).second, "scan reread a shard from either copy");
                }
                model.issue(m, timing_model::command::read, timing_model::region::data, e.offset, lengths.front());
                lengths.pop_front();
            }
            else
            {
                check(l.depth > 0, "unmatched completion");
                --l.depth;
                if (!--active)
                {
                    ++width[std::popcount(mask)];
                    mask = 0;
                    ++batches;
                    model.sync();
                }
            }
        }
    }
    const auto totals = model.totals();
    const auto stats = array->read_stats();
    const auto disks = model.counters();
    std::cout << "  scan prefix " << prefix / 1_KiB << " KiB reorder " << disorder << " window " << window / 1_MiB
              << " MiB, batches " << batches << " on two/four " << width[2] << '/' << width[4] << " peak " << peak
              << " reads " << totals.reads << " KiB " << totals.read_bytes / 1_KiB << " seeks " << totals.other_seeks
              << " model ns " << model.now() << " checked KiB "
              << (fs.tree_stats().payload_read - prior.payload_read) / 1_KiB << '\n';
    for (unsigned m = 0; m < 4; ++m)
    {
        const auto& l = lanes[m];
        const auto& d = disks[m];
        std::cout << "    " << m << " reads " << d.reads << " KiB " << d.read_bytes / 1_KiB << " peak " << l.peak
                  << " seeks " << d.other_seeks << " idle ns " << model.now() - d.busy_ns << " index "
                  << rig.metadata.simulated[m]->reads << " sizes (KiB)";
        for (auto [n, count] : l.sizes)
        {
            std::cout << ' ' << count << 'x' << n / 1_KiB;
            // Demands take half a request from each mirror. Refills stay
            // on whole half windows while arrivals are nearly in order.
            check(prefix || disorder > 4 || n == 512_KiB || n == 2_MiB, "split a mirror refill");
        }
        std::cout << '\n';
        check(d.reads == l.counts->reads && d.read_bytes == l.counts->read, "unmatched model command");
    }
    check(!active && totals.reads == stats.member_reads - before.member_reads, "unaccounted reads");
    check(stats.cached_bytes <= options.stripe_cache_bytes, "scan exceeded cache budget");
    check(events == rig.metadata.scheduler->events, "scan issued persistent I/O");
    // Skip whole shards before the file. The unsealed suffix comes from RAM.
    const auto skipped = prefix % (2 * unit) >= unit ? unit : 0;
    check(totals.read_bytes == file.size - skipped, "wrong scan bytes");
    check(
        width[4] >= 12 && totals.reads < count && totals.other_seeks < 160 * count / requests,
        "lost the paired mirror refills"
    );
    for (const auto& disk : disks)
    {
        check(
            disk.read_bytes >= 40_MiB * count / requests && disk.busy_ns * (disorder > 4 ? 3 : 2) >= model.now(),
            "idle mirror in reordered scan"
        );
    }
}

void forward_skips()
{
    constexpr auto disk = scan_disk(200_MiB);
    timing_model model(1, disk);
    const auto read = [&](std::uint64_t at)
    {
        const auto before = model.now();
        model.issue(0, timing_model::command::read, timing_model::region::data, at, 1_MiB);
        return model.sync() - before - disk.command_ns - 5'000'000;
    };
    check(read(0) == disk.seek_ns && !read(1_MiB), "first positioning and contiguous transfer");
    check(read(3_MiB) == 5'000'000 && model.totals().other_seeks == 1, "stream across a short gap");
    check(
        read(6_MiB) == disk.forward_read_ns && read(12ULL * 1024 * 1_GiB) == disk.forward_read_ns,
        "forward seek includes settling and half a turn"
    );
    check(read(0) == disk.seek_ns && model.totals().other_seeks == 4, "full seek on reversal");
}

// A 1 MiB filesystem read holds the owner guard. Stop the first command
// on each participating queue until both demand disks (then all four
// refill disks) have entered. The timeout only lets a broken test unwind.
void mirror_scans(const v9_rig& image, unsigned streams, std::size_t cache, std::size_t window)
{
    v9_rig rig(image);
    std::array<lane, 4> lanes;
    count_members(rig, lanes);
    array_options options;
    options.stripe_cache_bytes = cache;
    options.readahead_window = window;
    options.retain_single_shards = true;
    options.read_inflight_bytes = streams > 1 ? 8_MiB : 64_MiB;
    options.io = std::make_shared<io::engine>(io::backend::threads);
    auto array = rig.open(true, options);
    shora_fs fs(*array, "files", shora_fs::mode::mount);
    const auto ino = fs.lookup("large").value().ino;
    const auto events = rig.metadata.scheduler->events;
    std::mutex owner;
    std::mutex devices;
    std::condition_variable ready;
    unsigned mask = 0;
    int target = 0;
    bool stalled = false;

    struct run
    {
        std::uint64_t end = 0, length = 0, longest = 0;
    };

    std::vector<std::array<run, 4>> runs(streams);
    unsigned reader = 0;
    const auto size = 512_MiB / streams;
    for (unsigned m = 0; m < 4; ++m)
    {
        auto& c = *lanes[m].counts;
        c.read = 0;
        c.trace_read = [&, m](auto at, auto n)
        {
            auto& r = runs[reader][m];
            r.length = (r.end == at ? r.length : 0) + n;
            r.end = at + n;
            std::unique_lock lock(devices);
            mask |= 1U << m;
            ready.notify_all();
            const auto entered = [&] { return std::popcount(mask) >= target || stalled; };
            if (!ready.wait_for(lock, std::chrono::seconds(5), entered))
            {
                stalled = true;
                ready.notify_all();
            }
        };
    }
    byte_buffer expected(1_MiB);
    for (std::size_t pos = 0; pos < size; pos += expected.size())
    {
        for (reader = 0; reader < streams; ++reader)
        {
            const std::scoped_lock guard(owner);
            mask = 0;
            target = pos == 0 ? 2 : pos == 3_MiB ? 4 : 0;
            const auto at = reader * size + pos;
            label(expected, at, unit);
            const auto before = array->read_stats();
            check(fs.read(ino, at, expected.size()) == expected, "guarded mirror scan data");
            check(!stalled && std::popcount(mask) >= target, "member I/O serialized under owner guard");
            const auto now = array->read_stats();
            if (mask == 15)
            {
                for (auto& r : runs[reader])
                {
                    r.longest = std::max(r.longest, r.length);
                }
            }
            check(now.cached_bytes <= cache && !now.prefetch_dropped, "mirror cache or inflight pressure");
            check(
                (now.prefetched - before.prefetched) * unit <= std::min(2 * window, options.read_inflight_bytes),
                "refill exceeded read budgets"
            );
            if (pos == 3_MiB)
            {
                check((now.prefetched - before.prefetched) * unit <= 8_MiB, "short scan filled a long run");
            }
            if (pos >= 4_MiB)
            {
                check(now.cache_hits - before.cache_hits == 1_MiB / unit, "refill missed demand");
                check(!mask || mask == 15 || pos + expected.size() + window >= size, "idle copy on steady refill");
            }
        }
    }
    for (const auto& stream : runs)
    {
        for (const auto& r : stream)
        {
            check(r.longest == cache / 4 / streams, "unequal or short physical mirror runs");
        }
    }
    std::size_t total = 0;
    for (const auto& l : lanes)
    {
        check(l.counts->read >= 120_MiB && l.counts->read <= 136_MiB, "uneven member traffic");
        total += l.counts->read;
    }
    check(total == 512_MiB, "overlapping mirror streams reread data");
    check(events == rig.metadata.scheduler->events, "scan issued persistent I/O");
}

// Stop two successive transfers on every drive. Neither demand that
// queued them needs their bytes yet. A synchronous refill times out.
void outstanding_scans(bool reset)
{
    using namespace std::chrono_literals;
    v9_rig rig({raid_layout::raid10, 4}, 12, 32_MiB);
    byte_buffer expected(1_MiB);
    {
        auto array = rig.create(8, unit);
        for (auto at = 0_MiB; at < length; at += expected.size())
        {
            label(expected, at);
            array->append(0, expected);
        }
        array->close();
    }
    rig.restart();
    std::array<lane, 4> lanes;
    count_members(rig, lanes);
    for (auto& l : lanes)
    {
        l.counts->subrange_reads = true;
    }
    std::mutex mutex;
    std::condition_variable changed;
    std::array<unsigned, 4> entered{};
    bool released = false;
    bool stalled = false;
    array_options options;
    options.read_inflight_bytes = 16_MiB;
    options.io = std::make_shared<io::engine>(io::backend::threads);
    auto array = rig.open(true, options);
    const auto band = array->zone_bands()[0];
    const auto demand = [&](std::uint64_t at)
    {
        label(expected, at);
        check(array->read(at / page, expected.size() / page) == expected, "wrong queued scan data");
    };
    for (auto at = 0_MiB; at < 7_MiB; at += expected.size())
    {
        demand(at);
    }
    for (unsigned m = 0; m < lanes.size(); ++m)
    {
        auto& counts = *lanes[m].counts;
        counts.corrupt_subrange_bytes = !reset && m == 1 ? 2_MiB : 0;
        counts.trace_read = [&, m](auto, auto n)
        {
            std::unique_lock lock(mutex);
            if (released)
            {
                return;
            }
            ++entered[m];
            changed.notify_all();
            if (!changed.wait_for(lock, 10s, [&] { return released; }))
            {
                stalled = released = true;
                changed.notify_all();
            }
            if (!reset && m == 0 && n == 2_MiB)
            {
                throw error(errc::io, "failed speculative command");
            }
        };
    }
    demand(7_MiB);
    demand(8_MiB);
    {
        std::unique_lock lock(mutex);
        check(
            changed.wait_for(lock, 5s, [&] { return stalled || std::ranges::min(entered) >= 2; }) && !stalled
                && std::ranges::max(entered) == 2,
            "two refills must reach every member before demand waits"
        );
    }
    if (reset)
    {
        array->manage(0, zone_op::reset);
        check(rig.devices.front()->report_zone(band).wp != 0, "reset reused a pinned scan band");
        check(array->read(12_MiB / page, unit / page) == byte_buffer(unit), "stale refill after reset");
    }
    auto waiter = std::async(
        std::launch::async,
        [&]
        {
            if (reset)
            {
                array->close();
            }
            else
            {
                demand(12_MiB);
            }
        }
    );
    check(waiter.wait_for(20ms) == std::future_status::timeout, "close or overlapping demand escaped the refill");
    {
        const std::scoped_lock lock(mutex);
        released = true;
        changed.notify_all();
    }
    waiter.get();
    if (reset)
    {
        check(!array->read_stats().cached_bytes, "late completion repopulated a reset band");
    }
    else
    {
        for (auto at = 13_MiB; at < 28_MiB; at += expected.size())
        {
            demand(at);
        }
        array->close();
        const auto stats = array->read_stats();
        check(!stats.repair_depth && !stats.degraded, "speculative damage escaped to demand");
    }
}

// A second program can read the same file some way behind the first.
void trailing_scan(const v9_rig& image, std::size_t lag, bool concurrent)
{
    v9_rig rig(image);
    array_options options;
    std::array<lane, 4> lanes;
    if (concurrent)
    {
        count_members(rig, lanes);
        for (auto& l : lanes)
        {
            l.counts->subrange_reads = true;
        }
        options.io = std::make_shared<io::engine>(io::backend::threads);
    }
    options.stripe_cache_bytes = 64_MiB;
    options.readahead_window = 8_MiB;
    options.retain_single_shards = true;
    auto array = rig.open(true, options);
    shora_fs fs(*array, "files", shora_fs::mode::mount);
    const auto ino = fs.lookup("large").value().ino;
    std::array<std::uint64_t, 2> commands{};
    byte_buffer expected(1_MiB);
    for (std::size_t pos = 0; pos < requests * 1_MiB; pos += expected.size())
    {
        for (unsigned reader = 0; reader < 2; ++reader)
        {
            if (reader && pos < lag)
            {
                continue;
            }
            const auto at = pos - reader * lag;
            label(expected, at, unit);
            const auto before = array->read_stats().member_reads;
            check(fs.read(ino, at, expected.size()) == expected, "trailing scan data");
            commands[reader] += array->read_stats().member_reads - before;
        }
    }
    if (concurrent)
    {
        // An asynchronous submission can be counted during either read.
        const auto stats = array->read_stats();
        check(stats.member_reads < 2ULL * requests - lag / 1_MiB, "lost paired runs with a trailing reader");
        check(stats.cached_bytes <= options.stripe_cache_bytes, "trailing scan exceeded cache");
        return;
    }
    std::cout << "  trailing scan by " << lag / 1_MiB << " MiB, commands " << commands[0] << '/' << commands[1] << '\n';
    check(commands[0] < requests && commands[1] < requests - lag / 1_MiB, "a trailing reader lost its refills");
}

enum class probe : std::uint8_t
{
    reverse,
    shuffled,
    stride2, // Half of the recent window, yet no two requests adjoin.
    stride3,
    hops33, // Forward steps just beyond the 32 tracked requests.
};

void unrelated_reads(const v9_rig& image, probe kind)
{
    v9_rig rig(image);
    auto array = rig.open(true);
    shora_fs fs(*array, "files", shora_fs::mode::mount);
    const auto ino = fs.lookup("large").value().ino;
    std::array<unsigned, requests> order{};
    std::iota(order.begin(), order.end(), 0U);
    if (kind == probe::reverse)
    {
        std::ranges::reverse(order);
    }
    else if (kind != probe::shuffled)
    {
        const unsigned step = kind == probe::stride2 ? 2 : kind == probe::stride3 ? 3 : 33;
        unsigned at = 0;
        unsigned lap = 0;
        for (auto& i : order)
        {
            i = at;
            at += step;
            if (at >= requests)
            {
                // Hops that resume next to the last lap would be eight
                // interleaved sequential readers. Leave a gap.
                at = ++lap * (step == 33 ? 2 : 1) % step;
            }
        }
    }
    else
    {
        // Sparse hits at old cursors in the read-sequence probe.
        std::mt19937 rng(47018); // NOLINT(bugprone-random-generator-seed) Fixed permutation.
        std::shuffle(order.begin(), order.end(), rng);
    }
    const auto before = array->read_stats();
    byte_buffer expected(1_MiB);
    for (const auto i : order)
    {
        const auto at = i * 1_MiB;
        label(expected, at, unit);
        check(fs.read(ino, at, expected.size()) == expected, "unrelated scan data");
    }
    check(array->read_stats().prefetched == before.prefetched, "unrelated reads trained a mirror window");
}

// Hold the first wave inside the counted adapters. On concurrent
// members require all 32 calls, eight per disk, before releasing any.
void point_pass(const v9_rig& image, bool staged, bool hints, unsigned workers, bool adjacent)
{
    v9_rig rig(image);
    std::array<lane, 4> lanes;
    count_members(rig, lanes);
    for (auto& l : lanes)
    {
        l.counts->subrange_reads = workers == clients;
    }
    array_options options;
    options.retain_single_shards = true;
    options.io = std::make_shared<io::engine>(io::backend::threads);
    if (staged)
    {
        options.stripe_stage = scratch("stripe");
    }
    auto array = rig.open(true, options);
    shora_fs fs(*array, "files", shora_fs::mode::mount);
    cache_rig tier(64);
    if (staged)
    {
        fs.configure_cache(16_MiB, true, tier.cache);
        fs.configure_split_cache(64_MiB);
        fs.enable_staging(scratch("file"));
    }
    const auto ino = fs.lookup("large").value().ino;
    const auto before = array->read_stats();
    const auto events = rig.metadata.scheduler->events;
    std::mutex devices;
    std::mutex owner;
    std::condition_variable ready;
    const unsigned target = hints ? workers : 1;
    unsigned arrived = 0;
    bool stalled = false;
    std::size_t next = 0;
    for (auto& l : lanes)
    {
        l.counts->read = l.counts->reads = 0;
        l.counts->before_read = [&]
        {
            std::unique_lock lock(devices);
            if (arrived < target)
            {
                ++l.peak;
                ++arrived;
                ready.notify_all();
                if (!ready.wait_for(lock, std::chrono::seconds(10), [&] { return arrived == target || stalled; }))
                {
                    stalled = true;
                    ready.notify_all();
                }
            }
        };
    }

    auto worker = [&]
    {
        byte_buffer expected(page);
        for (;;)
        {
            std::unique_lock lock(owner);
            if (next == clients)
            {
                return;
            }
            const auto i = next++;
            // A permutation of the 1024 proof intervals. Low two bits
            // exercise both copies of each mirror on the first turn.
            const auto at = (adjacent ? i / 2 : i) * 61 % (length / unit) * unit + i % 16 * page;
            if (hints)
            {
                if (auto hint = fs.prepare_read_hint(ino, at, page))
                {
                    lock.unlock();
                    if (workers == clients)
                    {
                        // Make the preceding load visible for mirror choice.
                        // All earlier requests remain blocked in the device.
                        std::unique_lock order(devices);
                        ready.wait_for(order, std::chrono::seconds(10), [&] { return arrived >= i || stalled; });
                    }
                    hint();
                    lock.lock();
                }
            }
            label(expected, at);
            check(fs.read(ino, at, page) == expected, "point read mismatch");
            fs.touch_access(ino);
        }
    };
    std::vector<std::future<void>> tasks(workers);
    for (auto& task : tasks)
    {
        task = std::async(std::launch::async, worker);
    }
    for (auto& done : tasks)
    {
        done.get();
    }
    const auto calls = array->read_stats().member_reads - before.member_reads;
    std::size_t bytes = 0;
    for (const auto& l : lanes)
    {
        bytes += l.counts->read;
        if (target == clients)
        {
            check(l.peak == clients / lanes.size(), "uneven member queue");
        }
    }
    std::cout << "  point format " << fs.format_version() << " depth " << (workers > 1 ? clients : 1) << " workers "
              << workers << " hints " << hints << " pairs " << adjacent << " commands " << calls << " KiB "
              << bytes / 1_KiB << " simultaneous " << arrived << '\n';
    check(calls == (adjacent ? clients / 2 : clients) && bytes == calls * unit, "point read amplification");
    check(!stalled && arrived == target, "point reads did not overlap");
    check(events == rig.metadata.scheduler->events, "point read issued persistent I/O");
}

enum class workload
{
    scan,
    random,
    adjacent,
    small_index
};

void read_pass(const v9_rig& image, bool staged, std::size_t size, workload kind, bool retain = true)
{
    const bool random = kind != workload::scan;
    const bool pairs = kind == workload::adjacent;
    v9_rig rig(image);
    std::array<lane, 4> lanes;
    count_members(rig, lanes);
    array_options options;
    options.retain_single_shards = retain;
    if (kind == workload::small_index)
    {
        options.index_cache_id = "fs/files";
        options.index_cache_pages = 4;
    }
    options.io = std::make_shared<io::engine>(io::backend::simulated, 620);
    if (staged)
    {
        options.stripe_stage = scratch("stripe");
    }
    auto array = rig.open(true, options);
    shora_fs fs(*array, "files", shora_fs::mode::mount);
    if (staged)
    {
        fs.enable_staging(scratch("file"));
    }
    const auto ino = fs.lookup("large").value().ino;
    const auto first = options.io->trace().size();
    const auto before = array->read_stats();
    const auto prior = fs.tree_stats();
    const auto events = rig.metadata.scheduler->events;
    for (unsigned m = 0; m < 4; ++m)
    {
        auto& c = *lanes[m].counts;
        c.read = c.reads = 0;
        c.trace_read = [&, m](auto, std::size_t n) { ++lanes[m].sizes[n]; };
        auto& meta = *rig.metadata.simulated[m];
        meta.reads = meta.read_bytes = 0;
    }

    byte_buffer expected(size);
    std::size_t useful = 0;
    auto read = [&](std::size_t at)
    {
        label(expected, at);
        check(fs.read(ino, at, size) == expected, "incorrect read");
        fs.touch_access(ino);
        useful += size;
    };
    if (random)
    {
        std::array<std::size_t, length / unit> order{};
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::mt19937 rng(620); // NOLINT(bugprone-random-generator-seed) Fixed addresses.
        std::shuffle(order.begin(), order.end(), rng);
        // Clients wait on the same guard as the default callbacks. Assign
        // positions in acquisition order so scheduling cannot change the trace.
        std::mutex owner;
        unsigned next = 0;
        std::latch ready(clients);
        std::array<std::future<void>, clients> pending;
        std::unique_lock guard(owner);
        for (auto& request : pending)
        {
            request = std::async(
                std::launch::async,
                [&]
                {
                    ready.count_down();
                    const std::scoped_lock lock(owner);
                    const auto i = next++;
                    read(order[pairs ? i / 2 : i] * unit + i % 16 * page);
                }
            );
        }
        ready.wait();
        guard.unlock();
        for (auto& request : pending)
        {
            request.get();
        }
    }
    else
    {
        for (std::size_t pos = 0; pos < length; pos += size)
        {
            read(pos);
        }
    }

    const auto trace = options.io->trace();
    unsigned active = 0;
    unsigned peak = 0;
    for (const auto& e : std::span(trace).subspan(first))
    {
        check(e.op == io::opcode::read, "unexpected read path mutation");
        for (unsigned m = 0; m < 4; ++m)
        {
            if (e.device == rig.devices[m].get())
            {
                auto& l = lanes[m];
                if (e.completion)
                {
                    check(l.depth > 0, "completion before submission");
                    --l.depth;
                    --active;
                }
                else
                {
                    l.peak = std::max(l.peak, ++l.depth);
                    peak = std::max(peak, ++active);
                }
            }
        }
    }
    check(events == rig.metadata.scheduler->events, "read issued persistent I/O");
    std::cout << "  format " << fs.format_version() << " index pages " << options.index_cache_pages << " retain "
              << retain
              << (pairs    ? " pairs "
                  : random ? " random "
                           : " sequential ")
              << size / 1_KiB << " KiB, useful " << useful / 1_KiB << " KiB, checked "
              << (fs.tree_stats().payload_read - prior.payload_read) / 1_KiB << " KiB, peak " << peak << '\n';
    std::size_t calls = 0;
    std::size_t bytes = 0;
    std::size_t metadata = 0;
    for (unsigned i = 0; i < 4; ++i)
    {
        const auto& l = lanes[i];
        const auto& meta = *rig.metadata.simulated[i];
        metadata += meta.reads;
        calls += l.counts->reads;
        bytes += l.counts->read;
        std::cout << "    " << i << " peak " << l.peak << " metadata calls/bytes " << meta.reads << '/'
                  << meta.read_bytes << " data calls/bytes " << l.counts->reads << '/' << l.counts->read
                  << " sizes (KiB)";
        for (auto [n, count] : l.sizes)
        {
            std::cout << ' ' << count << 'x' << n / 1_KiB;
        }
        std::cout << '\n';
    }
    check(!active && array->read_stats().member_reads - before.member_reads == calls, "unaccounted reads");
    check((metadata != 0) == (kind == workload::small_index), "unexpected index I/O");
    check(array->read_stats().cached_bytes <= options.stripe_cache_bytes, "exceeded native cache budget");
    if (random)
    {
        check(peak == 1 && useful == clients * page && bytes == calls * unit, "unexpected point reads");
        check(calls == (pairs && retain ? clients / 2 : clients), "wrong number of point reads");
    }
    else
    {
        check(bytes == useful, "sequential scan reread a shard");
        check(peak >= 4 && calls < 100, "mirror stream lost the large refills");
        for (const auto& l : lanes)
        {
            check(l.counts->read >= length / 8, "idle mirror");
        }
    }
}

} // namespace

void shorafs_stage_reads()
{
    forward_skips();
    if constexpr (!per_request_durability)
    {
        outstanding_scans(false);
        outstanding_scans(true);
        {
            const auto image = seed(3, 512_MiB);
            mirror_scans(image, 1, 64_MiB, 8_MiB);
            mirror_scans(image, 1, 128_MiB, 64_MiB);
            mirror_scans(image, 1, 256_MiB, 64_MiB);
            mirror_scans(image, 4, 64_MiB, 32_MiB);
        }
        mirror_scans(seed(3, 512_MiB, {4096, 16384, 16384, 0, 0}), 4, 64_MiB, 32_MiB);
        {
            const auto image = seed(3, requests * 1_MiB);
            for (auto lag : {48_MiB, 100_MiB})
            {
                trailing_scan(image, lag, false);
                trailing_scan(image, lag, true);
            }
        }
        for (auto prefix : {page, unit, shifted})
        {
            // Cross a zone and keep reading until the cache has evicted
            // old checksum intervals. Arrivals can straddle either edge.
            const auto geometry = prefix == shifted ? physical_geometry{4096, 32768, 32768, 0, 0} : hc620_geometry;
            const auto image = seed(3, 512_MiB, geometry, prefix);
            for (auto disorder : {1U, 4U, 16U})
            {
                queued_scan(image, disorder, 8_MiB, prefix);
            }
        }
        {
            const auto image = seed(3, requests * 1_MiB);
            for (auto disorder : {1U, 4U, 16U})
            {
                queued_scan(image, disorder, 8_MiB);
            }
            queued_scan(image, 4, 16_MiB);
            for (auto kind : {probe::reverse, probe::shuffled, probe::stride2, probe::stride3, probe::hops33})
            {
                unrelated_reads(image, kind);
            }
        }
        for (unsigned version : {3U, 4U})
        {
            const auto image = seed(version);
            for (bool hints : {false, true})
            {
                point_pass(image, version == 3, hints, 4, false);
                point_pass(image, version == 3, hints, 1, false);
                point_pass(image, version == 3, hints, 1, true);
            }
            point_pass(image, version == 3, true, clients, false);
            for (auto size : {1_MiB, 128_KiB, page})
            {
                read_pass(image, version == 3, size, workload::scan);
            }
            read_pass(image, version == 3, page, workload::random);
            read_pass(image, version == 3, page, workload::adjacent, false);
            read_pass(image, version == 3, page, workload::adjacent);
            read_pass(image, version == 3, page, workload::small_index);
        }
    }
}
} // namespace tau::shora::test
