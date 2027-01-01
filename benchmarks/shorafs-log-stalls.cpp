// Drive the mount's actual sequencer, worker and shutdown on sparse media.
#include "../apps/shorafs/logged_mount.hpp"
#include "../tests/support/v9.hpp"
#include "log-timing.hpp"

#include <future>
#include <latch>
#include <set>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using timer = std::chrono::steady_clock;
constexpr auto page = 4_KiB;
constexpr auto size = 32_GiB;
constexpr unsigned depth = 32;

double elapsed(timer::time_point start)
{
    return std::chrono::duration<double, std::milli>(timer::now() - start).count();
}

v9_rig dense_file(std::uint64_t& arena, bool trace)
{
    v9_rig rig({raid_layout::raid10, 4});
    const byte_buffer chunk(1_MiB);
    {
        auto array = rig.create();
        array->create_volume("files", 130);
        arena = array->metadata_bytes();
        // At 512-byte alignment a 4 GiB log can reserve 25 slots for
        // each of 927,690 scattered overwrites before any installation.
        shora_fs fs(*array, "files", shora_fs::mode::format, trace ? 393216 : 1048576, 3);
        fs.create("random");
        for (std::uint64_t at = 0; at < size; at += chunk.size())
        {
            fs.write(2, at, chunk);
        }
        fs.sync();
        array->checkpoint();
    }
    return rig;
}

// Decode one copy of the actual CoW output. A leaf can contain several
// kinds of slot. Attribute it once, to the first changed kind in the
// order inode, extent, proof. Save the logical page numbers to measure
// sharing across adjacent commits, independently of physical allocation.
struct turn_trace
{
    using path = std::pair<unsigned, std::uint64_t>;

    struct window
    {
        unsigned target;
        std::uint64_t pages = 0, count = 0, total = 0, distinct = 0;
        std::set<path> seen{};

        void add(std::uint64_t n, std::span<const path> changed)
        {
            if (pages && pages + n / 2 > target)
            {
                ++count;
                total += pages;
                distinct += seen.size();
                pages = 0;
                seen.clear();
            }
            pages += n;
            seen.insert(changed.begin(), changed.end());
        }
    };

    std::array<window, 5> groups{{{1024}, {2560}, {8192}, {32768}, {65536}}};
    std::map<std::uint64_t, byte_buffer> leaves;
    std::vector<path> paths;
    std::vector<std::uint64_t> writes;
    std::array<unsigned, 5> file{};
    std::uint64_t data = 0, meta = 0, compare = 0, certify = 0, verify = 0;
    const std::uint64_t arena;

    void decode(std::span<const std::uint8_t> bytes)
    {
        auto body = unframe(bytes);
        decoder d{body};
        check(d.string() == "tauSHORA-index-page" && d.u32() == 2, "unexpected file index");
        (void)d.string();
        (void)d.string();
        (void)d.u32();
        (void)d.u64();
        const auto level = d.u8();
        const auto prefix = d.u64();
        paths.emplace_back(level, prefix);
        if (level)
        {
            ++file[3];
            return;
        }
        (void)d.u64();
        auto& prior = leaves[prefix];
        const auto values = std::span(body).subspan(d.pos);
        unsigned kind = 4;
        for (std::size_t i = 0; i < values.size(); i += 64)
        {
            if (values[i]
                && (prior.empty() || !std::ranges::equal(values.subspan(i, 64), std::span(prior).subspan(i, 64))))
            {
                kind = std::min(kind, values[i] == 6 ? 2U : values[i] == 5 ? 1U : 0U);
            }
        }
        ++file[kind];
        prior.assign(values.begin(), values.end());
    }

    turn_trace(v9_rig& rig, timing_model& clock, std::uint64_t start)
        : arena(start)
    {
        for (const auto& [slot, bytes] : rig.metadata.media.front()->pages)
        {
            if (slot * page >= arena)
            {
                decode(*bytes);
            }
        }
        auto& member = *rig.metadata.simulated.front();
        member.observe_write = [&](auto at, auto bytes)
        {
            if (at < checkpoint_store::media_size && compare)
            {
                if (!certify)
                {
                    certify = clock.horizon();
                }
            }
            else if (!meta)
            {
                meta = clock.horizon();
            }
            for (std::size_t i = 0; i < bytes; i += page)
            {
                writes.push_back(at + i);
            }
        };
        member.observe_read = [&](auto, auto)
        {
            if (meta && !compare)
            {
                compare = clock.horizon();
            }
        };
        rig.simulated.front()->data.before_write = [&]
        {
            if (!data)
            {
                data = clock.horizon();
            }
        };
        // A fragmented checkpoint can evict the pack from the timing
        // model's 64-write history before verification. Check the
        // actual reads on all members against the publication order.
        for (auto& disk : rig.simulated)
        {
            disk->data.before_read = [&](auto, auto)
            {
                check(certify, "data read before pack verification");
                if (!verify)
                {
                    verify = clock.horizon();
                }
            };
        }
        std::cout
            << "turn,through,records,pages,refusals,refused_keys,keys,inode,extent,proof,inner,moved,sum,map,tail,root,"
               "meta_bytes,data_bytes,reads,read_bytes,lookup_ns,append_ns,write_ns,compare_ns,certify_ns,"
               "verify_ns,model_ns,leaves,host_ms\n";
    }

    void report(v9_rig& rig, const member_io_counters& io, std::uint64_t start, std::uint64_t end)
    {
        unsigned sums = 0;
        unsigned maps = 0;
        unsigned tails = 0;
        unsigned roots = 0;
        // Two records per tail, one stripe plus the header page.
        constexpr auto tail_bytes = 2048ULL * (128_KiB + page);
        const auto map = arena - stripe_array::map_region_size(hc620_physical);
        for (const auto at : writes)
        {
            if (at >= arena)
            {
                // The simulator copies shared pages on the next write.
                // Share identical durable bytes only after the production
                // path has flushed and verified every independent replica.
                const auto& first = rig.metadata.media.front()->pages.at(at / page);
                decode(*first);
                for (std::size_t i = 1; i < rig.metadata.media.size(); ++i)
                {
                    auto& copy = rig.metadata.media[i]->pages.at(at / page);
                    check(*copy == *first, "divergent installed leaf");
                    copy = first;
                }
            }
            else if (at >= map)
            {
                ++maps;
            }
            else if (at >= checkpoint_store::media_size + tail_bytes)
            {
                ++sums;
            }
            else if (at >= checkpoint_store::media_size)
            {
                ++tails;
            }
            else
            {
                ++roots;
            }
        }
        check(writes.size() * page == io.metadata_write_bytes, "unclassified metadata");
        for (auto count : file)
        {
            std::cout << ',' << count;
        }
        std::cout << ',' << sums << ',' << maps << ',' << tails << ',' << roots << ',' << io.metadata_write_bytes << ','
                  << io.data_write_bytes << ',' << io.reads << ',' << io.read_bytes;
        auto previous = start;
        for (auto t : {data ? data : meta, meta, compare, certify, verify ? verify : end, end})
        {
            check(previous <= t && t <= end, "unexpected installation order");
            std::cout << ',' << t - previous;
            previous = t;
        }
        std::cout << ',' << end - start << ',' << leaves.size();
    }

    void reset()
    {
        paths.clear();
        writes.clear();
        file = {};
        data = meta = compare = certify = verify = 0;
    }
};

// Repeat exactly the same prefix at each budget. Charge all member I/O
// from the first placement through retirement, excluding the initial fold.
void model_turns(const v9_rig& image, unsigned budget, unsigned pages, std::uint64_t arena)
{
    check(budget && budget <= 16384 && pages && pages <= (arena ? 1500000U : 500000U), "bad model size");
    v9_rig rig(image);
    zoned_file_set members{rig.metadata.devices, rig.devices};
    const auto leg = std::make_shared<v9_device>(std::make_shared<v9_media>("log", 4_GiB), rig.metadata.scheduler);
    const write_log::devices logs{leg};
    write_log_fence::bind(members, "files", logs, write_log_fence::mode::single);
    const auto clock = std::make_shared<timing_model>(4, log_member(false));
    for (unsigned i = 0; i < 4; ++i)
    {
        const auto disk = make_timed_member(clock, i, members.metadata[i], members.data[i]);
        members.metadata[i] = disk.metadata;
        members.data[i] = disk.data;
    }
    std::mutex mutex;
    logged_session fs(members, "files", logs, logged_session::mode::writable);
    fs.enable_pipeline(mutex, io::backend::inline_only);
    std::unique_lock guard(mutex);
    while (fs.remap_pending())
    {
        fs.background_step(guard, budget, true);
    }
    std::mt19937 rng(12345); // NOLINT(bugprone-random-generator-seed) Match the full log.
    std::vector<bool> used(size / page);
    const byte_buffer block(page, arena ? 0 : 17);
    auto refill = [&]
    {
        const auto target = std::min<std::uint64_t>(pages, fs.stats().applied + (arena ? 32768 : pages));
        while (fs.stats().visible < target)
        {
            const auto slot = rng() % used.size();
            if (!used[slot])
            {
                used[slot] = true;
                fs.write(2, slot * page, block);
            }
        }
        fs.sync();
    };
    refill();
    std::optional<turn_trace> trace;
    if (arena)
    {
        check(fs.stats().log_block == 512, "unexpected log alignment");
        trace.emplace(rig, *clock, arena);
    }
    const auto before = clock->totals();
    const auto scans = fs.stats().selection_scans;
    const auto start = clock->sync();
    std::uint64_t turns = 0;
    std::uint64_t placed = 0;
    std::uint64_t longest = 0;
    std::uint64_t peak = 0;
    while (placed < pages)
    {
        if (trace)
        {
            refill();
            rig.metadata.scheduler->trace.clear();
            trace->reset();
        }
        peak = std::max(peak, fs.stats().occupied_bytes);
        const auto prior = clock->counters().front();
        const auto old = fs.stats().applied;
        const auto at = clock->sync();
        const auto host = timer::now();
        const auto step = fs.background_step(guard, std::min<std::size_t>(budget, fs.background_budget()), true);
        const auto ms = elapsed(host);
        check(step.edits && !step.carried, "stalled random placement");
        turns += step.edits;
        placed += step.pages;
        const auto end = clock->sync();
        longest = std::max(longest, end - at);
        if (trace)
        {
            std::cout << turns << ',' << placed << ',' << fs.stats().applied - old << ',' << step.pages << ','
                      << step.refusals << ',' << step.refused_keys << ',' << step.keys;
            trace->report(rig, clock->counters().front() - prior, at, end);
            std::cout << ',' << ms << '\n' << std::flush;
            if (old >= pages / 2)
            {
                for (auto& group : trace->groups)
                {
                    group.add(step.pages, trace->paths);
                }
            }
        }
    }
    if (trace)
    {
        for (const auto& group : trace->groups)
        {
            std::cerr << "target=" << group.target << " commits=" << group.count << " pages=" << group.total
                      << " file_pages=" << group.distinct << '\n';
        }
    }
    const auto ns = clock->sync() - start;
    const auto io = clock->totals() - before;
    check(placed == pages && (trace || !io.data_reads), "wrong random placement");
    (trace ? std::cerr : std::cout) << "model budget=" << budget << " pages=" << placed << " turns=" << turns
                                    << " peak_log_bytes=" << peak
                                    << " selections=" << fs.stats().selection_scans - scans
                                    << " model_ms=" << ns / 1000000 << " max_ms=" << longest / 1000000
                                    << " pages_per_second="
                                    << static_cast<double>(placed) * 1e9 / static_cast<double>(ns)
                                    << " member_meta_MiB=" << static_cast<double>(io.metadata_write_bytes) / (4 * 1_MiB)
                                    << " member_read_MiB=" << static_cast<double>(io.read_bytes) / (4 * 1_MiB)
                                    << " seeks=" << io.other_seeks + io.readback_seeks << " flush=" << io.flushes
                                    << '\n'
                                    << std::flush;
}

void run(
    const v9_rig& image,
    std::uint64_t arena,
    std::string_view mode,
    unsigned capacity,
    unsigned requests,
    unsigned seed_value
)
{
    if (mode == "model" || mode == "trace")
    {
        model_turns(image, capacity, requests, mode == "trace" ? arena : 0);
        return;
    }
    const bool grouped = mode == "group-stop";
    const bool first = mode == "first" || mode == "stop" || grouped;
    const bool full = mode == "full" || mode == "full-mixed";
    const bool mixed = mode == "mixed" || mode == "full-mixed";
    check(first || full || mixed || mode == "random", "unknown workload");
    std::cout << mode << " log_mib=" << capacity << " requests=" << requests << '\n' << std::flush;
    v9_rig rig(image);
    const byte_buffer chunk(1_MiB);
    zoned_file_set members{rig.metadata.devices, rig.devices};
    const auto backing = std::make_shared<v9_media>("log", capacity * 1_MiB);
    const auto leg = std::make_shared<v9_device>(backing, rig.metadata.scheduler);
    write_log::devices logs{leg};
    write_log_fence::bind(members, "files", logs, write_log_fence::mode::single);
    const byte_buffer block(page, 17);
    if (first || full)
    {
        logged_session seed(members, "files", logs, logged_session::mode::writable);
        std::mt19937 rng(seed_value);
        std::vector<bool> used(size / page);
        // Each new overwrite needs 25 file slots. At 512-byte log
        // alignment these can run out before the ring. Leave two
        // frames and four slots for the two short-name creates.
        const auto fill = [&]
        {
            const auto s = seed.stats();
            return full ? s.free_frames > 2 && s.free_slots >= 25 + 4 : s.dirty_bytes < 1331_MiB;
        };
        while (fill())
        {
            auto slot = rng() % used.size();
            if (!used[slot])
            {
                used[slot] = true;
                seed.write(2, slot * page, block);
            }
        }
        seed.close();
        std::cout << "seed_dirty=" << seed.stats().dirty_bytes << " seed_occupied=" << seed.stats().occupied_bytes
                  << " free_frames=" << seed.stats().free_frames << " free_slots=" << seed.stats().free_slots << '\n'
                  << std::flush;
    }
    const auto disks = std::make_shared<timing_model>(4, log_member(true));
    for (unsigned i = 0; i < 4; ++i)
    {
        const auto disk = make_timed_member(disks, i, members.metadata[i], members.data[i]);
        members.metadata[i] = disk.metadata;
        members.data[i] = disk.data;
    }
    const auto flash = std::make_shared<timing_model>(1, log_leg);
    auto dummy =
        std::make_shared<v9_zoned>(std::make_shared<v9_media>("unused", hc620_geometry, 1), rig.metadata.scheduler);
    logs[0] = make_timed_member(flash, 0, leg, dummy).metadata;
    auto start = timer::now();
    member_io_counters last{};
    member_io_counters prior{};
    auto report = [&](const char* phase)
    {
        const auto a = disks->totals();
        const auto b = flash->totals();
        const auto d = a - last;
        const auto l = b - prior;
        std::cout << phase << " ms=" << elapsed(start) << " commands=" << d.commands << " reads=" << d.reads
                  << " read_bytes=" << d.read_bytes << " seeks=" << d.other_seeks + d.readback_seeks
                  << " data_reads=" << d.data_reads << " data_read_seeks=" << d.data_read_seeks
                  << " data_read_ms=" << d.data_read_ns / 1000000 << " busy_ms=" << d.busy_ns / 1000000
                  << " data_writes=" << d.data_writes << " metadata_writes=" << d.metadata_writes
                  << " fua=" << d.fua_writes << " flush=" << d.flushes << " log_reads=" << l.reads
                  << " log_read_bytes=" << l.read_bytes << " log_writes=" << l.metadata_writes
                  << " log_flush=" << l.flushes << '\n'
                  << std::flush;
        last = a;
        prior = b;
        start = timer::now();
    };
    cli::logged_mount fs(members, "files", logs, true, 16_MiB, true);
    fs.allow_fast_close();
    report("mount");
    const auto stream = fs.create("stream", 1, {}).ino;
    const auto buffered = fs.create("buffered", 1, {}).ino;
    // The file index follows the native map and is the final arena.
    // Count a single replica of each 4 KiB tree page.
    std::promise<void> cold;
    std::atomic<bool> started = false;
    std::atomic<std::uint64_t> written = 0;
    std::uint64_t tree_pages = 0;
    rig.metadata.simulated.front()->observe_write = [&](auto at, auto bytes)
    {
        if (at >= arena)
        {
            tree_pages += bytes / page;
            if (grouped && written > 16_MiB && !started.exchange(true))
            {
                cold.set_value();
            }
        }
    };
    if (grouped)
    {
        // Stop at the CoW writes of the first large installation,
        // after the short startup turn. Count data on one member.
        rig.simulated.front()->data.observe_write = [&](auto, auto n) { written += n; };
    }
    else if (first)
    {
        for (auto& disk : rig.simulated)
        {
            disk->data.observe_read = [&](auto, auto)
            {
                if (!started.exchange(true))
                {
                    cold.set_value();
                }
            };
        }
    }
    const auto mounted = disks->totals();
    const auto begin_work = timer::now();
    auto worker = std::make_unique<cli::log_maintenance>(fs);
    auto write = [&](auto ino, auto at, const auto& data, bool cache = false)
    {
        const auto begin = timer::now();
        auto lock = worker->acquire(false, true);
        const auto wait = elapsed(begin);
        const auto retries = fs.log_stats().retries;
        worker->request(lock, [&] { fs.write(ino, at, data, cache); });
        const auto duration = elapsed(begin);
        if (duration >= 900)
        {
            std::cout << "slow_ms=" << duration << " acquire_ms=" << wait
                      << " concurrent_retries=" << fs.log_stats().retries - retries << " ino=" << ino << '\n';
        }
        return duration;
    };
    double maximum = 0;
    if (first)
    {
        check(cold.get_future().wait_for(std::chrono::seconds(20)) == std::future_status::ready, "no pack I/O");
        if (mode == "first")
        {
            auto one = std::async(std::launch::async, [&] { return write(stream, 0, chunk); });
            const auto begin = timer::now();
            for (unsigned i = 0; i < 4; ++i)
            {
                write(buffered, i * chunk.size(), chunk, true);
            }
            const auto before = timer::now();
            {
                auto lock = worker->acquire(true);
                fs.sync();
            }
            const auto sync = elapsed(before);
            const auto total = elapsed(begin);
            const auto direct = one.get();
            maximum = std::max(total, direct);
            std::cout << "direct_ms=" << direct << " buffered_sync_ms=" << total << " sync_ms=" << sync << '\n'
                      << std::flush;
        }
    }
    else
    {
        std::latch ready(depth + 1);
        std::atomic<unsigned> next = 0;
        std::vector<std::future<double>> clients;
        clients.reserve(depth);
        for (unsigned i = 0; i < depth; ++i)
        {
            clients.push_back(
                std::async(
                    std::launch::async,
                    [&, i]
                    {
                        std::mt19937 rng(seed_value + i);
                        double longest = 0;
                        ready.arrive_and_wait();
                        while (next++ < requests)
                        {
                            longest = std::max(longest, write(2, rng() % (size / page) * page, block));
                        }
                        return longest;
                    }
                )
            );
        }
        ready.arrive_and_wait();
        unsigned emitted = 0;
        double slow = 0;
        while (mixed && next < requests && emitted < 2048)
        {
            slow = std::max(slow, write(stream, emitted++ * chunk.size(), chunk));
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        double longest = 0;
        for (auto& client : clients)
        {
            longest = std::max(longest, client.get());
        }
        maximum = std::max(longest, slow);
        std::cout << "requests=" << requests << " random_max_ms=" << longest << " stream_mib=" << emitted
                  << " stream_max_ms=" << slow << '\n'
                  << std::flush;
    }
    const auto work = elapsed(begin_work);
    report("work");
    const auto shutdown = timer::now();
    worker.reset();
    const auto joined = elapsed(shutdown);
    const auto install = elapsed(begin_work);
    report("join");
    // Exclude writing the join counters to stdout from shutdown time.
    const auto close = timer::now();
    fs.finish(false);
    const auto unmount = joined + elapsed(close);
    report("close");
    const auto s = fs.log_stats();
    std::cout << "dirty=" << s.dirty << " occupied=" << s.occupied << " capacity=" << s.capacity
              << " batches=" << s.batches << " pages=" << s.pages << " retries=" << s.retries << '\n'
              << std::flush;
    const auto totals = disks->totals() - mounted;
    std::cout << "unmount_ms=" << unmount << " iops=" << requests * 1000.0 / work
              << " pages_per_second=" << static_cast<double>(s.pages) * 1000 / install << " tree_pages=" << tree_pages
              << " metadata_bytes=" << totals.metadata_write_bytes << " data_reads=" << totals.data_reads
              << " data_read_seeks=" << totals.data_read_seeks << " data_read_ms=" << totals.data_read_ns / 1000000
              << " busy_ms=" << totals.busy_ns / 1000000 << " flush=" << totals.flushes << " fua=" << totals.fua_writes
              << '\n';
    check(!totals.data_reads, "installation read old data");
    if (grouped)
    {
        // Lose volatile media and time a new reader through replay of
        // the acknowledged suffix. Include the log scan and cold open.
        auto cold_rig = rig.fork(power_cut_policy::drop_all, seed_value);
        const auto medium = std::make_shared<v9_media>(*backing);
        leg->cut_into(*medium, power_cut_policy::drop_all, seed_value);
        const write_log::devices survivors{std::make_shared<v9_device>(medium, cold_rig.metadata.scheduler)};
        const zoned_file_set cold_members{cold_rig.metadata.devices, cold_rig.devices};
        const auto reopen = timer::now();
        const logged_session replay(cold_members, "files", survivors, logged_session::mode::read_only);
        std::cout << "reopen_ms=" << elapsed(reopen) << " dirty_bytes=" << replay.stats().dirty_bytes << '\n';
        const auto stats = replay.stats();
        // Certification can win the race. Every image must then be
        // accounted for by the new base or by the surviving suffix.
        check(stats.applied * page + stats.dirty_bytes == 1331_MiB, "lost dirty group");
        std::mt19937 rng(seed_value);
        for (unsigned i = 0; i < 32768; ++i)
        {
            const auto offset = rng() % (size / page) * page;
            if (!(i % 256))
            {
                check(replay.read(2, offset, page) == block, "wrong grouped bytes after shutdown");
            }
        }
    }
    check(unmount < 1000, "slow unmount");
    check(maximum < (first ? 200 : 1000), "request stalled");
    if (first)
    {
        check(s.batches == 1 && s.pages <= 1024 && s.dirty >= 1327_MiB, "drained past one turn");
    }
    if (capacity == 32 && requests == 4800)
    {
        check(s.batches, "log rollover stalled");
    }
}
} // namespace

int main(int argc, char** argv)
try
{
    check(argc >= 4 && argc % 3 == 1, "usage: shora_fs_log_stalls MODE LOG_MIB REQUESTS [...]");
    std::uint64_t arena = 0;
    bool trace = false;
    for (int i = 1; i < argc; i += 3)
    {
        trace |= std::string_view(argv[i]) == "trace";
    }
    const auto image = dense_file(arena, trace);
    bool passed = true;
    for (int i = 1; i < argc; i += 3)
    {
        try
        {
            run(image, arena, argv[i], std::stoul(argv[i + 1]), std::stoul(argv[i + 2]), 12345);
        }
        catch (const std::exception& e)
        {
            std::cerr << argv[i] << ' ' << e.what() << '\n';
            passed = false;
        }
    }
    return passed ? 0 : 1;
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
