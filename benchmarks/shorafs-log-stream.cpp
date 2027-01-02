// Model a full FIFO at the filesystem sequencer. Refill each of the 16
// client slots at completion. Charge worker turns to the same disks.
#include <tau/shora/fs/logged_session.hpp>
#include <tau/shora/io/path_timing.hpp>
#include "../apps/shorafs/logged_mount.hpp"
#include "../apps/shorafs/request_stats.hpp"
#include "log-timing.hpp"
#include "v9-scratch.hpp"

#include <cstdlib>
#include <future>
#include <latch>
#include <map>
#include <random>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;

constexpr unsigned depth = 16;
constexpr auto backlog_bytes = 1_GiB;

void report(std::string_view name, std::vector<std::uint64_t>& samples)
{
    if (!samples.empty())
    {
        std::ranges::sort(samples);
        std::cout << ' ' << name << "_ms";
        for (auto p : {50, 99, 100})
        {
            std::cout << ' ' << static_cast<double>(samples[(samples.size() * p - 1) / 100]) / 1e6;
        }
    }
}

struct result
{
    member_io_counters io;
    std::uint64_t ns = 0;
};

// Install the small files in batches. Leave the last 2,500 unlinks
// committed in the log when the stream starts.
void churn(logged_session& fs)
{
    const byte_buffer initial(4_KiB, 17);
    const byte_buffer changed(4_KiB, 23);
    for (unsigned i = 0; i < 5000; ++i)
    {
        const auto name = std::to_string(i);
        const auto ino = fs.create(name).ino;
        fs.write(ino, 0, initial);
        fs.write(ino, 0, changed);
        fs.rename(name, "new" + name);
        if ((i + 1) % 500 == 0)
        {
            fs.drain();
        }
    }
    for (unsigned i = 0; i < 5000; ++i)
    {
        fs.unlink("new" + std::to_string(i));
        if (i == 2499)
        {
            fs.drain();
        }
    }
    fs.sync();
}

void breakdown(const member_io_counters& io)
{
    std::cout << " drive_ms " << io.busy_ns / 4000000 << " seeks_total " << io.other_seeks + io.readback_seeks
              << " aux_write_KiB " << io.metadata_write_bytes / 1_KiB << " read_KiB " << io.read_bytes / 1_KiB
              << " data_KiB " << io.data_write_bytes / 1_KiB;
}

// Assign offsets before admission, just like independent pwrite callers.
// Keep all worker turns and the final sync in the wall clock interval.
result threaded(
    v9_rig& rig,
    timing_model& model,
    shora_fs* stage,
    const std::shared_ptr<v9_device>& leg,
    std::string_view mode,
    unsigned count,
    unsigned backlog
)
{
    std::unique_ptr<cli::logged_mount> fs;
    std::unique_ptr<cli::log_maintenance> worker;
    std::mutex mutex;
    const bool rewrite = mode == "rewrite";
    if (!stage)
    {
        const zoned_file_set members{rig.metadata.devices, rig.devices};
        write_log::devices logs{leg};
        auto dummy =
            std::make_shared<v9_zoned>(std::make_shared<v9_media>("unused", hc620_geometry, 1), rig.metadata.scheduler);
        logs[0] = make_timed_member(std::make_shared<timing_model>(1, log_leg), 0, leg, dummy).metadata;
        fs = std::make_unique<cli::logged_mount>(members, "vol", logs, true, 16_MiB, true);
        worker = std::make_unique<cli::log_maintenance>(*fs);
    }
    // Let the stream start behind small random writes which the worker
    // still has to place.
    if (fs && backlog && !rewrite)
    {
        const byte_buffer page(4_KiB, 42);
        std::mt19937_64 random(47011); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
        for (unsigned i = 0; i < backlog; ++i)
        {
            auto lock = worker->acquire(false, true);
            worker->request(lock, [&] { fs->write(4, random() % (backlog_bytes / 4_KiB) * 4_KiB, page, false); });
        }
        auto lock = worker->acquire(true);
        fs->sync();
    }
    const byte_buffer chunk(1_MiB);
    std::vector<std::uint64_t> writes(count);
    std::vector<std::uint64_t> waits(count);
    // Count later arrivals which completed before each request.
    std::vector<unsigned> overtakes(count);
    std::vector<unsigned> windows(count);
    std::vector<unsigned> attempts(count);
    std::vector<std::string> refusal(count);
    std::atomic<unsigned> completed = 0;

    struct stage_queue
    {
        std::mutex& guard;

        auto acquire() const
        {
            return std::unique_lock(guard);
        }
    } owner{mutex};

    cli::fair_requests gate;
    std::latch ready(depth + 1);
    std::atomic<unsigned> next = 0;
    std::array<io::path_timing, depth> paths{};
    std::vector<std::future<void>> clients;
    clients.reserve(depth);
    for (unsigned i = 0; i < depth; ++i)
    {
        clients.push_back(
            std::async(
                std::launch::async,
                [&, i]
                {
                    const io::path_timing::capture capture(paths[i]);
                    ready.arrive_and_wait();
                    for (auto index = next++; index < count; index = next++)
                    {
                        const auto arrival = cli::monotonic_ns();
                        const auto earlier = completed.load();
                        if (stage)
                        {
                            auto lock = gate.acquire(owner, [] { return false; });
                            waits[index] = cli::monotonic_ns() - arrival;
                            stage->write(2, index * 1_MiB, chunk);
                        }
                        else
                        {
                            auto lock = worker->acquire(false, true);
                            waits[index] = cli::monotonic_ns() - arrival;
                            worker->request(
                                lock,
                                [&]
                                {
                                    ++attempts[index];
                                    try
                                    {
                                        fs->write(2, index * 1_MiB, chunk, mode == "buffered");
                                    }
                                    catch (const logged_session::retry& e)
                                    {
                                        refusal[index] = e.what();
                                        windows[index] += refusal[index] == "waiting for direct reference credits";
                                        throw;
                                    }
                                }
                            );
                        }
                        writes[index] = cli::monotonic_ns() - arrival;
                        overtakes[index] = completed++ - earlier;
                    }
                }
            )
        );
    }
    const auto before = model.totals();
    const auto start = cli::monotonic_ns();
    ready.arrive_and_wait();
    for (auto& client : clients)
    {
        client.get();
    }
    const auto end = cli::monotonic_ns();
    if (stage)
    {
        stage->sync();
    }
    else
    {
        auto lock = worker->acquire(true);
        fs->sync();
    }
    const auto ns = cli::monotonic_ns() - start;
    const auto io = model.totals() - before;
    worker.reset();
    const auto stats = fs ? fs->log_stats() : fs_log_stats{};
    check((backlog || io.data_write_bytes >= count * 2_MiB) && io.data_writes, "missing threaded data");
    std::cout << "threaded " << mode << " MiB " << count << " MiB/s " << count * 1e9 / static_cast<double>(ns)
              << " commands " << io.commands << " data " << io.data_writes << " mean_KiB "
              << io.data_write_bytes / io.data_writes / 1024 << " seeks " << io.other_seeks << " flush " << io.flushes
              << " fua " << io.fua_writes << " installs " << stats.batches << " retries " << stats.retries << " packed "
              << stats.pages << " dirty_MiB " << stats.dirty / 1_MiB;
    const auto worst = std::ranges::max_element(writes) - writes.begin();
    std::cout << " worst_MiB " << worst << " attempts " << attempts[worst] << " window_refusals " << windows[worst]
              << " completed_during " << overtakes[worst];
    if (!refusal[worst].empty())
    {
        std::cout << " last_refusal \"" << refusal[worst] << '"';
    }
    breakdown(io);
    io::path_timing totals;
    for (const auto& path : paths)
    {
        totals.add(path);
    }
    for (unsigned i = 0; i < totals.ns.size(); ++i)
    {
        std::cout << ' ' << io::path_timing::names[i] << "_ms " << totals.ns[i] / 1000000;
    }
    const auto& profile = stats.profile;
    std::cout << " sync_ms " << (ns - (end - start)) / 1000000 << " pace_ms " << profile.pacing.ns / 1000000
              << " refused_ms " << profile.refused.ns / 1000000 << " worker_ms " << profile.turns.ns / 1000000
              << " cpu_ms " << profile.cpu_ns / 1000000 << " replay_ms "
              << profile.stages[static_cast<unsigned>(log_stage::replay)].ns / 1000000 << " retire_ms "
              << profile.stages[static_cast<unsigned>(log_stage::retire)].ns / 1000000;
    report("write", writes);
    report("acquire", waits);
    std::cout << " passed_max " << std::ranges::max(overtakes) << '\n' << std::flush;
    check(!rewrite || writes.back() <= 2'000'000'000, "rewrite stalled behind the backlog");
    return {io, ns};
}

// Install the surviving files, optionally leaving the last buffered
// writes committed in the log to distinguish backlog from placement.
void small_files(logged_session& fs, unsigned tail)
{
    const byte_buffer page(4_KiB, 43);
    const byte_buffer chunk(1_MiB, 42);
    const auto hot = fs.create("hot").ino;
    fs.write(hot, 0, chunk);
    fs.drain();
    for (unsigned i = 0; i < 256; ++i)
    {
        fs.write(hot, (i * 31 % 64) * 4_KiB, page);
        fs.sync();
        fs.append(3, std::span(page).first(512));
        fs.sync();
    }
    fs.drain();
    for (auto size : {4_KiB, 16_KiB, 64_KiB})
    {
        const byte_buffer data(size, 19);
        const auto dir = fs.mkdir("tmp").ino;
        for (unsigned i = 0; i < 1000; ++i)
        {
            fs.write(fs.create(std::to_string(i), dir).ino, 0, data);
            if (i % 128 == 127)
            {
                fs.drain();
            }
        }
        const auto files = fs.list(dir);
        check(files.size() == 1000, "short listing");
        for (const auto& f : files)
        {
            check(fs.read(f.ino, 0, size) == data, "wrong small file");
            fs.unlink(f.name, dir);
        }
        fs.rmdir("tmp");
        fs.drain();
    }
    for (unsigned i = 0; i < 16; ++i)
    {
        const auto dir = fs.mkdir("dir" + std::to_string(i)).ino;
        for (unsigned j = 0; j < 64; ++j)
        {
            fs.write(fs.create("src", dir).ino, 0, std::span(chunk).first(512 + (i + j) * 313));
            fs.rename("src", std::to_string(j) + ".cpp", dir, dir);
        }
    }
    fs.drain();
    for (unsigned i = 0; i < 32; ++i)
    {
        fs.write(hot, (i + 1) * 1_MiB, chunk);
        check(fs.read(hot, (i + 1) * 1_MiB, 1_MiB) == chunk, "mixed read mismatch");
    }
    fs.drain();
    if (tail)
    {
        // Keep the same native write pointer. Overwrite in inline
        // records so a large write cannot turn into a direct reference.
        for (auto at = 0_MiB; at < tail * 1_MiB; at += logged_session::inline_limit)
        {
            fs.write(hot, at, std::span(chunk).first(logged_session::inline_limit));
        }
        fs.sync();
    }
}

void scan(logged_session& log, timing_model& model, v9_rig& rig, unsigned count, std::uint64_t ino)
{
    const byte_buffer expected(1_MiB);
    std::array<std::map<std::size_t, unsigned>, 4> sizes;
    // Count a shard only once across the two copies. Bucket repeats
    // by request position within the 8 MiB direct append window.
    std::array<std::vector<bool>, 2> seen;
    for (auto& lane : seen)
    {
        lane.resize(rig.devices.front()->size() / 64_KiB);
    }
    std::array<unsigned, 8> repeated{};
    unsigned request = 0;
    for (unsigned m = 0; m < sizes.size(); ++m)
    {
        rig.simulated[m]->data.before_read = [&, m](auto at, auto n)
        {
            ++sizes[m][n / 1_KiB];
            auto& lane = seen[m % 2];
            for (auto pos = at; pos < at + n; pos += 64_KiB)
            {
                const auto shard = pos / 64_KiB;
                if (lane.at(shard) && ++repeated[request % 8] == 1)
                {
                    std::cout << "repeat request " << request << " member " << m << " shard " << shard << '\n';
                }
                lane[shard] = true;
            }
        };
    }
    const auto start = model.sync();
    const auto before = model.totals();
    std::array<std::uint64_t, depth> submitted{};
    submitted.fill(start);
    std::vector<std::uint64_t> reads;
    for (unsigned i = 0; i < count; ++i)
    {
        request = i;
        check(log.read(ino, i * 1_MiB, 1_MiB) == expected, "wrong stream read");
        const auto done = model.sync();
        reads.push_back(done - std::exchange(submitted[i % depth], done));
    }
    const auto io = model.totals() - before;
    std::cout << "scan MiB/s " << count * 1e9 / static_cast<double>(model.sync() - start) << " reads " << io.reads
              << " seeks " << io.other_seeks << " KiB " << io.read_bytes / 1_KiB;
    report("read", reads);
    std::cout << " repeated";
    for (auto n : repeated)
    {
        std::cout << ' ' << n;
    }
    for (unsigned m = 0; m < sizes.size(); ++m)
    {
        rig.simulated[m]->data.before_read = {};
        unsigned total = 0;
        std::cout << " m" << m;
        for (const auto& [kib, n] : sizes[m])
        {
            total += n;
            std::cout << ' ' << n << 'x' << kib;
        }
        std::cout << " total " << total;
    }
    std::cout << '\n' << std::flush;
}

// Account separately for work moved past sync and scan.
void drain(logged_session& log, std::unique_lock<std::mutex>& guard, timing_model& model)
{
    const auto begin = model.sync();
    std::uint64_t turns = 0;
    while (log.stats().applied != log.stats().visible)
    {
        const auto start = model.sync();
        const auto prior = log.stats().applied;
        const auto step = log.background_step(guard, log.background_budget(), true);
        if (std::getenv("SHORA_LOG_TRACE"))
        {
            std::cout << "reason=" << (step.fold ? "fold" : "drain") << " frames=" << log.stats().applied - prior
                      << " pages=" << step.pages << " ms=" << (model.sync() - start) / 1000000 << '\n';
        }
        check(step.edits || step.fold, "stalled after stream");
        ++turns;
    }
    std::cout << "drain_ms " << (model.sync() - begin) / 1000000 << " turns " << turns << '\n' << std::flush;
}

result measure(
    unsigned count,
    std::string_view mode,
    bool realtime,
    unsigned backlog = 0,
    unsigned prefix = 0,
    bool tight = false
)
{
    const bool workload = mode == "clean" || mode == "churn" || mode == "random";
    const bool probe = workload || mode == "offset" || mode == "prelude" || mode == "pending";
    // Two file generations, every outstanding inline charge and GC space.
    const auto zones = mode == "rewrite" && !tight ? 160U : 130U;
    v9_rig rig({raid_layout::raid10, 4}, zones + 4);
    {
        auto array = rig.create(zones);
        array->create_volume("vol", zones);
        const bool rewrite = mode == "rewrite";
        shora_fs fs(*array, "vol", shora_fs::mode::format, rewrite ? 1048576 : (backlog || probe) ? 65536 : 8192, 3);
        fs.create("stream");
        fs.create("sync");
        if (backlog)
        {
            const byte_buffer chunk(1_MiB, rewrite ? 0 : 17);
            const auto old = fs.create("old").ino;
            check(old == 4, "unexpected inode");
            for (std::uint64_t at = 0; at < (rewrite ? 32_GiB : backlog_bytes); at += chunk.size())
            {
                fs.write(rewrite ? 2 : old, at, chunk);
            }
        }
        fs.sync();
        array->checkpoint();
    }
    rig.restart();
    const auto leg = std::make_shared<v9_device>(std::make_shared<v9_media>("log", 4_GiB), rig.metadata.scheduler);
    if (mode != "stage")
    {
        // Keep the full binding audit outside the timing model.
        const zoned_file_set members{rig.metadata.devices, rig.devices};
        const write_log::devices logs{leg};
        write_log_fence::bind(members, "vol", logs, write_log_fence::mode::single);
        if (realtime && mode == "churn")
        {
            logged_session seed(members, "vol", logs, logged_session::mode::writable);
            churn(seed);
            seed.close();
        }
        if (mode == "rewrite")
        {
            // Seed and replay on the same clock. A real timestamp in
            // virtual time forces every turn through clock rollback.
            const auto now = [realtime] { return realtime ? shora_fs::unix_ns() : 0; };
            logged_session seed(members, "vol", logs, logged_session::mode::writable, {}, now);
            const byte_buffer page(4_KiB, 42);
            std::mt19937_64 random(47011); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
            for (unsigned i = 0; i < backlog; ++i)
            {
                seed.write(2, random() % (32_GiB / 4_KiB) * 4_KiB, page);
            }
            seed.close();
            std::cout << "seed pages " << backlog << " dirty_MiB " << seed.stats().dirty_bytes / 1_MiB << '\n'
                      << std::flush;
        }
    }
    const auto model = std::make_shared<timing_model>(4, log_member(realtime));
    for (unsigned i = 0; i < 4; ++i)
    {
        const auto member = make_timed_member(model, i, rig.metadata.devices[i], rig.devices[i]);
        rig.metadata.devices[i] = member.metadata;
        rig.devices[i] = member.data;
    }
    std::mutex mutex;
    std::unique_lock guard(mutex);
    std::unique_ptr<stripe_array> array;
    std::unique_ptr<shora_fs> stage;
    std::unique_ptr<logged_session> log;
    if (mode == "stage")
    {
        array_options options;
        if (realtime)
        {
            options.io = std::make_shared<io::engine>(io::backend::threads);
        }
        array = rig.open(true, options);
        stage = std::make_unique<shora_fs>(*array, "vol", shora_fs::mode::mount);
        stage->enable_staging(std::make_shared<v9_scratch>("scratch", 64_MiB));
        stage->enable_append_batching(true, 8_MiB, true);
    }
    if (realtime)
    {
        return threaded(rig, *model, stage.get(), leg, mode, count, backlog);
    }
    if (!stage)
    {
        const zoned_file_set members{rig.metadata.devices, rig.devices};
        const write_log::devices logs{leg};
        const auto clock = [model] { return static_cast<std::int64_t>(model->now()); };
        log =
            std::make_unique<logged_session>(members, "vol", logs, logged_session::mode::writable, std::nullopt, clock);
        log->enable_pipeline(mutex, io::backend::inline_only);
        // One 2 GiB/s leg, 50 us per flush or FUA. Its work is serial
        // with the member barriers that precede log body submission.
        auto transfer = [model](std::uint64_t bytes)
        { model->wait_until(model->sync() + log_leg.command_ns + bytes * 1'000'000'000 / 2_GiB); };
        leg->observe_read = [transfer](auto, auto bytes) { transfer(bytes.size()); };
        leg->observe_write = [transfer](auto, auto bytes) { transfer(bytes); };
        leg->before_barrier = [&] { model->wait_until(model->sync() + log_leg.rotation_ns + log_leg.command_ns); };
    }

    const byte_buffer chunk(1_MiB);
    const byte_buffer page(4_KiB, 42);
    std::vector<std::uint64_t> writes;
    std::vector<std::uint64_t> syncs;
    std::uint64_t ino = 2;
    if (probe)
    {
        if (log->remap_pending())
        {
            log->background_step(guard, log->background_budget(), true);
        }
        if (mode == "churn")
        {
            churn(*log);
        }
        if (mode == "prelude")
        {
            small_files(*log, prefix);
        }
        else if (prefix)
        {
            log->write(3, 0, byte_buffer(prefix * 1_KiB, 21));
            log->drain();
        }
        if (mode == "pending")
        {
            log->write(3, 0, page);
            log->sync();
            log->write(3, 0, page);
            log->sync();
        }
        if (!workload)
        {
            ino = log->create("new").ino;
        }
        std::cout << "written_KiB " << log->usage().written / 1_KiB << " dirty " << log->stats().dirty_bytes << '\n'
                  << std::flush;
    }
    // Count actual changes of view on one spindle, separately from
    // discontinuities inside the conventional area. Exclude the first
    // access, whose predecessor was outside the measured interval.
    std::optional<bool> data;
    std::uint64_t switches = 0;
    const auto track = [&](v9_device& disk, bool zoned)
    {
        const auto issue = [&, zoned](auto, auto)
        {
            switches += data && *data != zoned;
            data = zoned;
        };
        disk.before_read = issue;
        disk.observe_write = issue;
    };
    track(*rig.metadata.simulated.front(), false);
    track(rig.simulated.front()->data, true);
    const auto baseline = model->counters();
    std::uint64_t installs = 0;
    std::uint64_t install_ns = 0;
    std::uint64_t commit_ns = 0;
    const auto start = model->sync();
    const auto before = model->totals();
    std::array<std::uint64_t, depth> submitted{};
    submitted.fill(start);
    // A freshly bound array may still need its recovery checkpoint.
    // Charge it here as the mounted worker does on the first refusal.
    if (log && log->remap_pending())
    {
        check(log->background_step(guard, log->background_budget(), true).remap, "missing recovery checkpoint");
    }

    struct sample
    {
        std::uint64_t time = 0, commit = 0, install = 0;
        member_io_counters io;
    };

    std::array<sample, depth> last{};
    sample worst;
    unsigned index = 0;
    unsigned completed = 0;
    unsigned queued = 0;
    std::mt19937_64 random(47011); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
    std::uint64_t first_ns = 0;
    auto write = [&]
    {
        if (log)
        {
            log->write(ino, completed * 1_MiB, chunk, mode == "buffered");
        }
        else
        {
            stage->write(2, completed * 1_MiB, chunk);
        }
        if (mode == "random")
        {
            log->write(3, random() % (backlog_bytes / 4_KiB) * 4_KiB, page);
        }
        const auto done = model->sync();
        if (completed + 1 == std::min(1024U, count))
        {
            first_ns = done - start;
        }
        writes.push_back(done - std::exchange(submitted[completed % depth], done));
        if (probe)
        {
            auto& previous = last[completed % depth];
            const auto io = model->totals() - before;
            if (writes.back() > worst.time)
            {
                worst = {writes.back(), commit_ns - previous.commit, install_ns - previous.install, io - previous.io};
                index = completed;
            }
            previous = {done, commit_ns, install_ns, io};
        }
        ++completed;
    };
    std::map<std::string, unsigned> reasons;
    std::uint64_t packed = 0;
    unsigned collections = 0;
    unsigned refusals = 0;
    unsigned blocked = 0;
    unsigned longest = 0;
    cli::drive_load load;
    std::uint64_t previous_ms = 0;
    while (completed < count)
    {
        const char* refused = nullptr;
        try
        {
            write();
            blocked = 0;
        }
        catch (const logged_session::retry& e)
        {
            check(probe || mode == "rewrite", "unexpected FIFO refusal");
            const auto entry = reasons.try_emplace(e.what()).first;
            refused = entry->first.c_str();
            ++entry->second;
            refusals += std::string_view(e.what()) == "waiting for direct reference credits";
            longest = std::max(longest, ++blocked);
        }
        if (mode == "mixed" && completed % depth == 0)
        {
            // Another file, one synchronous write per 16 completions,
            // with the stream FIFO still full. It covers the same prefix.
            const auto begin = model->sync();
            log->write(3, 0, page);
            log->sync();
            syncs.push_back(model->sync() - begin);
        }
        if (log && (refused || log->needs_service()))
        {
            if ((workload || mode == "rewrite") && !refused)
            {
                const auto space = log->stats();
                const auto now = model->sync() / 1000000;
                load.sample(now, 0, 0, 0, space.referenced_pages * 4_KiB);
                if (log->can_defer()
                    && load.defer(
                        now,
                        space.visible,
                        (space.dirty_bytes - space.retained_bytes) / 4_KiB,
                        log->write_room(),
                        previous_ms
                    ))
                {
                    continue;
                }
            }
            if (refused && log->stats().applied == log->stats().visible)
            {
                const auto begin = model->sync();
                check(tight && log->collect(), "no space after retirement");
                if (std::getenv("SHORA_LOG_TRACE"))
                {
                    std::cout << "MiB=" << completed << " reason=collect wait=" << refused
                              << " ms=" << (model->sync() - begin) / 1000000 << '\n';
                }
                ++collections;
                continue;
            }
            load.started();
            const auto* reason = refused ? "retry" : log->turn_reason();
            // Isolate the initial sync of background_step from installation.
            const auto begin = model->sync();
            log->sync();
            auto committed = model->sync();
            commit_ns += committed - begin;
            bool ran = false;
            const auto overlap = [&]
            {
                // When the worker yields, admit a full queue behind
                // the frozen pack. Retry a zone boundary after release.
                if (refused || mode == "mixed" || std::exchange(ran, true))
                {
                    return;
                }
                const std::scoped_lock lock(mutex);
                // Include the part of the installation before this yield
                // in the latency of the requests queued here.
                if (probe)
                {
                    const auto now = model->sync();
                    install_ns += now - std::exchange(committed, now);
                }
                try
                {
                    for (unsigned i = 0; i < depth && completed < count; ++i)
                    {
                        write();
                        ++queued;
                    }
                }
                catch (const logged_session::retry&)
                {
                    // The refused request still heads the FIFO.
                    return;
                }
            };
            const auto step = log->background_step(guard, log->background_budget(), refused != nullptr, overlap);
            packed += step.pages;
            if (std::getenv("SHORA_LOG_TRACE"))
            {
                const auto space = log->stats();
                std::cout << "MiB=" << completed << " reason=" << (step.fold ? "fold" : reason)
                          << " wait=" << (refused ? refused : "none") << " pages=" << step.pages
                          << " dirty=" << space.dirty_bytes / 4_KiB << " append=" << space.free_pages
                          << " slots=" << space.free_slots << " frames=" << space.free_frames
                          << " ms=" << (model->sync() - begin) / 1000000 << '\n';
            }
            check(!refused || step.edits || step.fold, "no progress on retry");
            previous_ms = (model->sync() - begin) / 1000000;
            installs += step.edits;
            install_ns += model->sync() - committed;
        }
    }
    const auto before_sync = model->sync();
    if (log)
    {
        log->sync();
    }
    else
    {
        stage->sync();
    }
    result out{model->totals() - before, model->sync() - start};
    for (auto* disk : {rig.metadata.simulated.front().get(), &rig.simulated.front()->data})
    {
        disk->before_read = {};
        disk->observe_write = {};
    }
    const auto& io = out.io;
    check(io.data_write_bytes >= count * 2_MiB && io.data_writes, "missing mirrored data");
    if (log && (mode == "direct" || mode == "buffered"))
    {
        check(!installs && log->stats().referenced_pages == count * 256ULL, "early reference sweep");
    }
    const auto retries = log ? log->stats().direct_retries : 0;
    std::cout << mode << " MiB " << count << " MiB/s " << count * 1e9 / static_cast<double>(out.ns) << " commands "
              << io.commands << " data " << io.data_writes << " mean_KiB "
              << io.data_write_bytes / io.data_writes / 1024 << " zone " << io.zone_commands << " meta "
              << io.metadata_writes << " reads " << io.reads << " flush " << io.flushes << " fua " << io.fua_writes
              << " commands/MiB " << static_cast<double>(io.commands) / count << " flush/MiB "
              << static_cast<double>(io.flushes) / count << " installs " << installs << " queued " << queued
              << " retries " << retries << " commit_ms " << commit_ns / 1000000 << " install_ms "
              << install_ns / 1000000;
    breakdown(io);
    std::cout << " m0_switches " << switches << " pending_frames "
              << (log ? log->stats().visible - log->stats().applied : 0);
    std::cout << " first_ms " << first_ns / 1000000 << " sync_ms " << (model->sync() - before_sync) / 1000000;
    report("write", writes);
    if (mode == "rewrite")
    {
        const auto credits = log->credit_stats();
        std::cout << " collections " << collections << " packed " << packed << " min_append "
                  << credits.append_pages.minimum << " min_frames " << credits.frames.minimum << " min_slots "
                  << credits.slots.minimum;
        for (const auto& [reason, times] : reasons)
        {
            std::cout << " [" << reason << "] " << times;
        }
        std::cout << " window_refusals " << refusals << " consecutive_waits " << longest;
    }
    report("dsync", syncs);
    if (probe)
    {
        const auto disks = model->counters();
        for (unsigned m = 0; m < disks.size(); ++m)
        {
            const auto d = disks[m] - baseline[m];
            std::cout << " m" << m << ' ' << d.data_writes << 'x' << d.data_write_bytes / d.data_writes / 1_KiB;
        }
        const auto& w = worst.io;
        std::cout << " worst_MiB " << index << " commit_us " << worst.commit / 1000 << " install_us "
                  << worst.install / 1000 << " writes " << w.data_writes << " meta " << w.metadata_writes << " reads "
                  << w.reads << " zone " << w.zone_commands << " flush " << w.flushes << '\n'
                  << std::flush;
        if (mode == "clean" || mode == "churn")
        {
            check(!installs && !retries, "early placement on a funded stream");
            check(writes.back() <= 200'000'000, "long stream checkpoint");
        }
        if (mode == "random" && count == 32768)
        {
            check(installs && queued, "no overlap with installer");
        }
        scan(*log, *model, rig, count, ino);
        if (workload)
        {
            drain(*log, guard, *model);
        }
        return out;
    }
    if (log)
    {
        // No new reference between these barriers. Even on a second
        // file an inline-only group must leave all four disks idle.
        const auto prior = model->totals();
        log->write(3, 0, page);
        log->sync();
        check(model->totals().commands == prior.commands, "independent sync touched members");
        std::cout << " inline_us " << static_cast<double>(model->sync() - start - out.ns) / 1000;
    }
    std::cout << '\n' << std::flush;
    if (mode == "rewrite")
    {
        check(writes.back() <= 2'000'000'000, "rewrite stalled behind the backlog");
        if (!tight && count == 32768 && backlog >= 196608 && backlog <= 786432)
        {
            check(!packed && reasons.empty(), "placed or refused a funded overwrite");
            check(writes.back() < 200'000'000, "slow funded overwrite");
        }
        drain(*log, guard, *model);
        for (unsigned i = 0; i < count; ++i)
        {
            check(log->read(ino, i * 1_MiB, 1_MiB) == chunk, "wrong installed rewrite");
        }
    }
    return out;
}
} // namespace

int main(int argc, char** argv)
try
{
    if (argc == 4
        && (std::string_view(argv[2]) == "--offset" || std::string_view(argv[2]) == "--prelude"
            || std::string_view(argv[2]) == "--pending"))
    {
        const auto n = std::stoul(argv[1]);
        const auto mode = std::string_view(argv[2]).substr(2);
        const auto amount = std::stoul(argv[3]);
        check(n >= 64 && n <= 32768, "expected 64..32768 MiB");
        check(
            mode == "prelude" ? amount <= 32 : amount < 1024 && amount % 4 == 0,
            "expected 0..32 MiB of backlog or a page multiple in KiB"
        );
        measure(static_cast<unsigned>(n), mode, false, 0, static_cast<unsigned>(amount));
        return 0;
    }
    const bool realtime = argc >= 3 && std::string_view(argv[2]) == "--realtime";
    if (argc == 3 || (realtime && argc == 4))
    {
        const std::string_view scenario = argv[argc - 1];
        if (scenario == "--clean" || scenario == "--churn" || (!realtime && scenario == "--random"))
        {
            const auto n = std::stoul(argv[1]);
            check(n >= 64 && n <= 32768, "expected 64..32768 MiB");
            measure(static_cast<unsigned>(n), scenario.substr(2), realtime);
            return 0;
        }
    }
    const bool tight = argc == 5 && !realtime && std::string_view(argv[4]) == "--tight";
    const bool rewrite = tight || (argc == 5 && std::string_view(argv[4]) == "--rewrite");
    check(
        argc == 2 || (realtime && argc <= 4) || (rewrite && (realtime || std::string_view(argv[2]) == "--model")),
        "usage: shora_fs_log_stream MiB [--realtime [BACKLOG_PAGES] | (--model|--realtime) BACKLOG_PAGES --rewrite | "
        "--model BACKLOG_PAGES --tight "
        "| (--offset|--pending) KiB | --prelude BACKLOG_MiB | [--realtime] (--clean|--churn) | --random]"
    );
    const auto n = std::stoul(argv[1]);
    const auto backlog = argc >= 4 ? static_cast<unsigned>(std::stoul(argv[3])) : 0;
    check(!rewrite || backlog, "expected a rewrite backlog");
    check(n >= (backlog ? 256UL : 4096UL) && n <= 32768, "expected 4096..32768 MiB");
    const auto count = static_cast<unsigned>(n);
    if (backlog)
    {
        measure(count, rewrite ? "rewrite" : "direct", realtime, backlog, 0, tight);
        return 0;
    }
    const auto stage = measure(count, "stage", realtime);
    const auto direct = measure(count, "direct", realtime);
    const auto buffered = measure(count, "buffered", realtime);
    if (!realtime)
    {
        measure(count, "mixed", false);
    }
    for (const auto& run : {direct, buffered})
    {
        check(run.io.data_writes * 10 <= stage.io.data_writes * 11, "short logged member writes");
        check(run.io.commands <= n * 2, "excessive member command count");
        check((run.io.flushes + run.io.fua_writes) * 32 <= count, "too many member barriers");
        check(run.ns * 9 <= stage.ns * 10, "logged stream below 90% of stage");
    }
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
