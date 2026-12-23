// S4. Four regular-file members, never a block device. Each row is a
// 64 MiB window, including the time spent on reads, GC and sync barriers.
#include <tau/shora/fs/maintenance.hpp>
#include <tau/shora/io/engine.hpp>
#include "../tests/support/fixtures.hpp"

#include <charconv>
#include <chrono>
#include <random>
#include <thread>

#include <sys/resource.h>

namespace
{
using namespace tau::shora;
using timer = std::chrono::steady_clock;
using samples = std::vector<double>;

double elapsed(timer::time_point start)
{
    return std::chrono::duration<double, std::micro>(timer::now() - start).count();
}

double quantile(samples values, unsigned percent)
{
    if (values.empty())
    {
        return 0;
    }
    std::ranges::sort(values);
    return values[(values.size() * percent + 99) / 100 - 1];
}

struct window
{
    samples writes, reads, syncs, gc, normal, waits;
    double us = 0;
    std::uint64_t groups = 0, early = 0, limited = 0, yields = 0, fsyncs = 0, range_fua = 0;
    std::uint64_t merged = 0, competing = 0;
    file_device::writeback_stats wb;
    std::uint64_t graces = 0, urgent = 0, delay_ns = 0;
    shora_fs::statistics before, after;
    file_cache::statistics cache;
};

// Only the foreground thread submits logical work under the maintenance
// guard. The commit thread is disabled. Reset completions run independently
// and carry FIFO tickets back to the submitting request, even across sync.
struct barrier
{
    std::uint64_t queue = 0, service = 0;
    std::uint64_t lock = 0, worker = 0, prior = 0, submit = 0, wait = 0, fsync = 0, merged = 0, issued = 0;
};

using barriers = std::array<barrier, 4>;

struct request_sample
{
    unsigned window, op;
    const char* kind;
    double us, lock_us;
    std::uint64_t gc;
    stripe_concurrency_stats before, after;
    barriers data;
    timer::time_point begin, end;
};

using write_event = file_zoned_device::write_sample;

// The foreground caller can return well before a reset it queued even
// starts. Join actual service intervals after the final drain. One reset
// worker processes the FIFO, so distinct groups never overlap each other.
struct write_timeline
{
    std::array<std::vector<write_event>, 4> events;
    std::array<std::mutex, 4> guards;

    void attach(const zoned_file_set& files)
    {
        for (unsigned slot = 0; slot < events.size(); ++slot)
        {
            auto& device = static_cast<file_zoned_device&>(*files.data.at(slot));
            device.observe_writes(
                [this, slot](const write_event& sample)
                {
                    const std::scoped_lock lock(guards[slot]);
                    events[slot].push_back(sample);
                }
            );
        }
    }

    static void header()
    {
        std::clog << ",reset_overlap_ns,overlap_ticket,overlap_groups";
        for (unsigned i = 0; i < 4; ++i)
        {
            std::clog << ",writes" << i << ",wp_lock" << i << "_ns,pointer" << i << "_ns,payload" << i
                      << "_ns,write_overlap" << i << "_ns";
        }
    }

    void emit(const request_sample& r, const std::vector<array_options::reset_event>& jobs) const
    {
        using ns = std::chrono::nanoseconds;
        const auto finish = [](const auto& job) { return job.started + ns(job.service_ns); };
        auto first = std::ranges::partition_point(jobs, [&](const auto& job) { return finish(job) <= r.begin; });
        auto overlap = [&](auto begin, auto end)
        {
            std::uint64_t elapsed_ns = 0;
            for (auto it = first; it != jobs.end() && it->started < end;
                 it += static_cast<std::ptrdiff_t>(it->group_size))
            {
                const auto low = std::max(begin, it->started);
                const auto high = std::min(end, finish(*it));
                if (high > low)
                {
                    elapsed_ns += std::chrono::duration_cast<ns>(high - low).count();
                }
            }
            return elapsed_ns;
        };
        std::uint64_t groups = 0;
        for (auto it = first; it != jobs.end() && it->started < r.end;
             it += static_cast<std::ptrdiff_t>(it->group_size))
        {
            ++groups;
        }
        std::clog << ',' << overlap(r.begin, r.end) << ',' << (groups ? first->ticket : 0) << ',' << groups;
        for (const auto& member : events)
        {
            std::uint64_t writes = 0;
            std::uint64_t lock = 0;
            std::uint64_t pointer = 0;
            std::uint64_t payload = 0;
            std::uint64_t concurrent = 0;
            auto it = std::ranges::lower_bound(member, r.begin, {}, &write_event::begin);
            for (; it != member.end() && it->begin < r.end; ++it)
            {
                require(it->written <= r.end, errc::invalid, "member write crosses a request boundary");
                ++writes;
                lock += std::chrono::duration_cast<ns>(it->locked - it->begin).count();
                pointer += std::chrono::duration_cast<ns>(it->published - it->locked).count();
                payload += std::chrono::duration_cast<ns>(it->written - it->published).count();
                concurrent += overlap(it->begin, it->written);
            }
            std::clog << ',' << writes << ',' << lock << ',' << pointer << ',' << payload << ',' << concurrent;
        }
    }
};

void emit_trace(
    const std::vector<request_sample>& requests,
    const std::vector<array_options::reset_event>& jobs,
    bool detail,
    bool breakdown,
    const write_timeline* timeline
)
{
    std::clog.precision(12);
    std::clog
        << "window,op,kind,us,lock_us,gc,journals,prepare_ns,flush_ns,fua_ns,checkpoints,checkpoint_ns,"
           "checkpoint_flush_ns,inline,inline_ns,wait_ns,first_ticket,queued,queue_ns,service_ns,max_service_ns,peak";
    if (detail)
    {
        for (unsigned i = 0; i < 4; ++i)
        {
            std::clog << ",data_queue" << i << "_ns,data_service" << i << "_ns";
            if (breakdown)
            {
                std::clog << ",lock" << i << "_ns,worker" << i << "_ns,prior" << i << "_ns,wb_submit" << i
                          << "_ns,wb_wait" << i << "_ns,fsync" << i << "_ns,merged" << i << ",issued" << i;
            }
        }
    }
    if (timeline)
    {
        write_timeline::header();
    }
    std::clog << '\n';
    for (const auto& r : requests)
    {
        const auto& a = r.before;
        const auto& b = r.after;
        std::uint64_t queue = 0;
        std::uint64_t service = 0;
        std::uint64_t longest = 0;
        for (auto i = a.resets_queued; i < b.resets_queued;)
        {
            const auto& job = jobs.at(i);
            require(
                job.first_ticket == i + 1 && job.group_size && i + job.group_size <= b.resets_queued,
                errc::invalid,
                "group crosses a release boundary"
            );
            for (std::uint64_t j = 0; j < job.group_size; ++j)
            {
                const auto& member = jobs.at(i + j);
                require(
                    member.ticket == i + j + 1 && member.first_ticket == job.first_ticket
                        && member.service_ns == job.service_ns,
                    errc::invalid,
                    "unordered reset completion"
                );
            }
            i += job.group_size;
            queue += job.queued_ns;
            service += job.service_ns;
            longest = std::max(longest, job.service_ns);
        }
        std::clog << r.window << ',' << r.op << ',' << r.kind << ',' << r.us << ',' << r.lock_us << ',' << r.gc << ','
                  << b.journal_transactions - a.journal_transactions << ','
                  << b.journal_prepare_ns - a.journal_prepare_ns << ',' << b.journal_flush_ns - a.journal_flush_ns
                  << ',' << b.journal_fua_ns - a.journal_fua_ns << ',' << b.full_checkpoints - a.full_checkpoints << ','
                  << b.checkpoint_ns - a.checkpoint_ns << ',' << b.checkpoint_flush_ns - a.checkpoint_flush_ns << ','
                  << b.inline_resets - a.inline_resets << ',' << b.inline_reset_ns - a.inline_reset_ns << ','
                  << b.reset_wait_ns - a.reset_wait_ns << ',' << a.resets_queued + 1 << ','
                  << b.resets_queued - a.resets_queued << ',' << queue << ',' << service << ',' << longest << ','
                  << b.reset_peak;
        if (detail)
        {
            for (auto member : r.data)
            {
                std::clog << ',' << member.queue << ',' << member.service;
                if (breakdown)
                {
                    std::clog << ',' << member.lock << ',' << member.worker << ',' << member.prior << ','
                              << member.submit << ',' << member.wait << ',' << member.fsync << ',' << member.merged
                              << ',' << member.issued;
                }
            }
        }
        if (timeline)
        {
            timeline->emit(r, jobs);
        }
        std::clog << '\n';
    }
}

// Ring on a separate disposable file in the same scratch directory.
// One 1 MiB write and fsync per tick. A slow device never incurs a burst
// of catch-up writes. Errors fail the run after the worker has joined.
class competitor
{
    std::atomic<std::uint64_t> completed_{0};
    std::exception_ptr failure_;
    std::jthread worker_;

public:
    competitor(const std::string& path, unsigned rate)
    {
        if (!rate)
        {
            return;
        }
        auto disk = file_device::create(path, 256_MiB);
        worker_ = std::jthread(
            [this, disk, rate](std::stop_token stop)
            {
                try
                {
                    byte_buffer data(1_MiB);
                    // Identical competing bytes in both arms, independent of the workload generator.
                    // NOLINTNEXTLINE(bugprone-random-generator-seed)
                    std::mt19937 random(181);
                    for (auto& b : data)
                    {
                        b = static_cast<std::uint8_t>(random());
                    }
                    while (!stop.stop_requested())
                    {
                        auto next = timer::now() + std::chrono::nanoseconds(1000000000 / rate);
                        const auto sequence = completed_.load();
                        ++data[sequence % data.size()];
                        disk->write_durable((sequence % 256) * 1_MiB, data);
                        ++completed_;
                        std::this_thread::sleep_until(next);
                    }
                }
                catch (...)
                {
                    failure_ = std::current_exception();
                }
            }
        );
    }

    std::uint64_t completed() const
    {
        return completed_.load();
    }

    void finish()
    {
        if (worker_.joinable())
        {
            worker_.request_stop();
            worker_.join();
        }
        if (failure_)
        {
            std::rethrow_exception(failure_);
        }
    }
};

void emit_members(const std::vector<request_sample>& requests)
{
    std::clog << "window,op,kind,slot,queue_ns,invalidate_ns,write_ns,flush_ns,verify_ns,certificate_ns,queued_ops\n";
    for (const auto& r : requests)
    {
        if (r.before.full_checkpoints == r.after.full_checkpoints)
        {
            continue;
        }
        const auto& members = r.after.last_commit.members;
        require(
            r.after.full_checkpoints == r.before.full_checkpoints + 1 && members && members->size() == 4,
            errc::invalid,
            "checkpoint attribution ambiguous"
        );
        unsigned slot = 0;
        for (const auto& m : *members)
        {
            std::clog << r.window << ',' << r.op << ',' << r.kind << ',' << slot++ << ',' << m.queue_ns << ','
                      << m.invalidate_ns << ',' << m.write_ns << ',' << m.flush_ns << ',' << m.verify_ns << ','
                      << m.certificate_ns << ',' << m.queued_ops << '\n';
        }
    }
}

void run(
    std::string_view workload,
    std::string_view mode,
    unsigned seed,
    bool trace,
    unsigned zones,
    unsigned depth,
    bool scheduled,
    bool merge,
    unsigned rounds,
    unsigned rate,
    bool breakdown,
    file_writeback_options wb,
    bool track,
    bool paced
)
{
    test::temp_directory scratch;
    std::vector<std::string> paths;
    for (unsigned i = 0; i < 4; ++i)
    {
        paths.push_back(scratch.path / ("member-" + std::to_string(i)));
        file_zoned_device::create(
            paths.back(),
            {4096, 256, 256, 0, 0},
            zones + 4,
            zones == 40    ? 48_MiB
            : zones == 160 ? 128_MiB
                           : 256_MiB
        );
    }
    const auto capacity = zones * 2_MiB;
    const auto live = capacity * 95 / 100;
    byte_buffer expected(live - 2_MiB);
    byte_buffer hot(2_MiB, 0xac);
    std::mt19937 rng(seed);
    for (auto& b : expected)
    {
        b = static_cast<std::uint8_t>(rng());
    }
    std::vector<window> windows(rounds ? rounds : zones == 40 ? 4 : 6);
    std::vector<request_sample> requests;
    std::vector<array_options::reset_event> jobs;
    barriers data_barriers{};
    write_timeline timeline;
    array_options options;
    if (rounds)
    {
        options.data_flush_observer = [&](std::size_t slot, std::uint64_t queue, std::uint64_t service)
        {
            auto& item = data_barriers.at(slot);
            item.queue += queue;
            item.service += service;
        };
    }
    if (breakdown)
    {
        options.data_flush_phases = [&](std::size_t slot, const flush_sample& sample)
        {
            auto& item = data_barriers.at(slot);
            item.lock += sample.lock_ns;
            item.worker += sample.worker_ns;
            item.prior += sample.prior_ns;
            item.submit += sample.submit_ns;
            item.wait += sample.wait_ns;
            item.fsync += sample.fsync_ns;
            item.merged += sample.merged;
            item.issued += !sample.merged;
        };
    }
    options.stripe_cache_bytes = 0;
    if (trace)
    {
        requests.reserve(windows.size() * 1041);
        jobs.reserve(windows.size() * 1024);
        options.deferred_reset_limit = depth;
        options.schedule_reclamation = scheduled;
        options.pace_resets = paced;
        options.io = std::make_shared<io::engine>(io::backend::threads);
        options.reset_observer = [&](auto job) { jobs.push_back(job); };
    }
    {
        auto members = open_zoned_files(paths, true, scheduled, merge, wb);
        auto persistence = [&]
        {
            std::array<std::uint64_t, 7> totals{};
            for (const auto& member : members.data)
            {
                const auto& file = static_cast<const file_zoned_device&>(*member);
                totals[0] += file.flush_count();
                totals[2] += file.merged_flushes();
                totals[1] += file.range_writes();
                if (wb.early)
                {
                    auto stats = file.writeback_counters();
                    totals[3] += stats.calls;
                    totals[4] += stats.bytes;
                    totals[5] += stats.dropped;
                    totals[6] += stats.submit_ns;
                }
            }
            return totals;
        };
        stripe_array array(
            checkpoint_store::create(members.metadata, {raid_layout::raid10, 4}, "steady"),
            members.data,
            zones,
            64_KiB,
            false,
            options
        );
        array.create_volume("files", zones);
        shora_fs fs(array, "files", shora_fs::mode::format, zones == 40 ? 1024 : zones == 160 ? 4096 : 8192);
        fs.configure_cache(mode == "off" ? 0 : 2_MiB);
        auto target = fs.create("data").ino;
        auto control = fs.create("hot").ino;
        fs.write(control, 0, hot);
        for (std::size_t i = 0; i < expected.size(); i += 1_MiB)
        {
            fs.write(target, i, std::span(expected).subspan(i, 1_MiB));
        }
        fs.sync();
        if (mode == "pin")
        {
            fs.cache_file(control, shora_fs::selection::pin);
        }
        fs_maintenance maintenance(fs);
        auto guard = maintenance.acquire();
        byte_buffer data(64_KiB);
        if (track)
        {
            timeline.attach(members);
        }
        competitor load((scratch.path / "competitor").string(), rate);
        unsigned number = 0;
        for (auto& sample : windows)
        {
            ++number;
            auto record = [&](unsigned op, const char* kind, timer::time_point t, auto&& action)
            {
                auto waited = elapsed(t);
                auto prior = fs.collections();
                stripe_concurrency_stats before;
                if (trace)
                {
                    before = array.concurrency_stats();
                }
                data_barriers = {};
                action();
                const auto end = timer::now();
                double us = std::chrono::duration<double, std::micro>(end - t).count();
                auto gc = fs.collections() - prior;
                if (trace)
                {
                    requests.push_back(
                        {number, op, kind, us, waited, gc, before, array.concurrency_stats(), data_barriers, t, end}
                    );
                }
                return std::tuple{us, waited, gc};
            };
            const auto initial = array.concurrency_stats();
            const auto counts = persistence();
            const auto other = load.completed();
            sample.before = fs.stats();
            auto hits = fs.cache_stats().hits;
            auto started = timer::now();
            guard.unlock();
            for (unsigned i = 0; i < 1024; ++i)
            {
                const auto offset =
                    (rng() % ((workload == "hot" ? 4_MiB : expected.size()) / data.size())) * data.size();
                auto value = static_cast<std::uint8_t>(rng());
                std::ranges::fill(data, value);
                auto t = timer::now();
                guard = maintenance.acquire();
                auto [us, waited, gc] = record(i + 1, "write", t, [&] { fs.write(target, offset, data); });
                sample.writes.push_back(us);
                sample.waits.push_back(waited);
                (gc ? sample.gc : sample.normal).push_back(us);
                guard.unlock();
                std::ranges::copy(data, std::span(expected).subspan(offset).begin());
                const auto page = rng() % (hot.size() / 4096);
                t = timer::now();
                guard = maintenance.acquire();
                auto read = fs.read(control, page * 4096, 4096);
                sample.reads.push_back(elapsed(t));
                guard.unlock();
                require(
                    read.size() == 4096 && std::ranges::all_of(read, [](auto b) { return b == 0xac; }),
                    errc::corrupt,
                    "bad hot read"
                );
                if ((i + 1) % 64 == 0)
                {
                    t = timer::now();
                    guard = maintenance.acquire();
                    auto sync = record(i + 1, "sync", t, [&] { fs.sync(); });
                    sample.syncs.push_back(std::get<0>(sync));
                    if (i != 1023)
                    {
                        guard.unlock();
                    }
                }
            }
            if (trace)
            {
                record(1024, "drain", timer::now(), [&] { array.drain_resets(); });
                auto stats = array.concurrency_stats();
                require(
                    stats.resets_queued == stats.resets_done && stats.resets_done == jobs.size()
                        && stats.reset_peak <= depth && !stats.resets_failed,
                    errc::invalid,
                    "reset queue accounting"
                );
            }
            sample.us = elapsed(started);
            const auto final = array.concurrency_stats();
            sample.groups = final.reset_groups - initial.reset_groups;
            sample.early = final.early_checkpoints - initial.early_checkpoints;
            sample.limited = final.reserve_limits - initial.reserve_limits;
            sample.graces = final.reset_graces - initial.reset_graces;
            sample.urgent = final.reset_urgent - initial.reset_urgent;
            sample.delay_ns = final.reset_delay_ns - initial.reset_delay_ns;
            sample.yields = final.reset_yields - initial.reset_yields;
            const auto end = persistence();
            sample.fsyncs = end[0] - counts[0];
            sample.range_fua = end[1] - counts[1];
            sample.merged = end[2] - counts[2];
            sample.wb = {end[3] - counts[3], end[4] - counts[4], end[5] - counts[5], end[6] - counts[6]};
            sample.competing = load.completed() - other;
            sample.after = fs.stats();
            sample.cache = fs.cache_stats();
            sample.cache.hits -= hits;
            require(
                sample.after.capacity == capacity && sample.after.live == live && sample.after.refused == 0
                    && sample.after.resets > sample.before.resets,
                errc::invalid,
                "steady window failed"
            );
        }
        load.finish();
        fs.clear_cache();
        // Destruct after acknowledged sync, leaving the journal for replay.
    }
    auto start = timer::now();
    auto members = open_zoned_files(paths, false);
    stripe_array array(checkpoint_store::assemble(members.metadata, false), members.data, options);
    shora_fs fs(array, "files", shora_fs::mode::check);
    auto recovery = elapsed(start);
    require(
        fs.read(2, 0, expected.size()) == expected && fs.read(3, 0, hot.size()) == hot,
        errc::corrupt,
        "bad recovered data"
    );
    if (trace)
    {
        if (track)
        {
            for (auto& member : timeline.events)
            {
                std::ranges::sort(member, {}, &write_event::begin);
            }
        }
        emit_trace(requests, jobs, rounds != 0, breakdown, track ? &timeline : nullptr);
        if (rounds)
        {
            emit_members(requests);
        }
    }
    struct rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    unsigned number = 0;
    for (const auto& w : windows)
    {
        auto copied = w.after.relocated - w.before.relocated;
        std::cout << workload << ',' << mode << ',' << seed << ',' << ++number << ',' << w.after.live << ','
                  << w.after.capacity << ',' << w.after.written << ',' << w.us / 1e6 << ',' << 64e6 / w.us << ','
                  << quantile(w.writes, 50) << ',' << quantile(w.writes, 99) << ',' << quantile(w.writes, 100) << ','
                  << quantile(w.normal, 99) << ',' << w.gc.size() << ',' << quantile(w.gc, 99) << ','
                  << quantile(w.reads, 99) << ',' << w.cache.hits << ',' << quantile(w.syncs, 100) << ','
                  << w.after.resets - w.before.resets << ',' << copied << ','
                  << 1.0 + static_cast<double>(copied) / 64_MiB << ',' << w.after.reclaimed - w.before.reclaimed << ','
                  << w.after.packed_writes - w.before.packed_writes << ',' << recovery / 1000 << ',' << usage.ru_maxrss
                  << ',' << w.after.move_us - w.before.move_us << ',' << w.after.barrier_us - w.before.barrier_us << ','
                  << w.after.reset_us - w.before.reset_us << ',' << w.after.batches - w.before.batches << ','
                  << w.after.proactive - w.before.proactive << ','
                  << w.after.proactive_resets - w.before.proactive_resets << ',' << w.after.loans - w.before.loans
                  << ',' << w.after.borrowed_bytes - w.before.borrowed_bytes << ','
                  << w.after.cooled_bytes - w.before.cooled_bytes << ',' << w.after.reserve << ','
                  << quantile(w.waits, 99) << ',' << quantile(w.waits, 100) << ',' << quantile(w.reads, 100);
        if (trace)
        {
            std::cout << ',' << scheduled << ',' << w.groups << ',' << w.early << ',' << w.limited << ',' << w.yields
                      << ',' << w.fsyncs << ',' << w.range_fua;
            if (rounds)
            {
                std::cout << ',' << merge << ',' << w.merged << ',' << rate << ',' << w.competing;
                if (breakdown)
                {
                    std::cout << ',' << wb.early << ',' << wb.probe << ',' << w.wb.calls << ',' << w.wb.bytes << ','
                              << w.wb.dropped << ',' << w.wb.submit_ns;
                    if (track)
                    {
                        std::cout << ',' << paced << ',' << w.graces << ',' << w.urgent << ',' << w.delay_ns;
                    }
                }
            }
        }
        std::cout << '\n';
    }
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        if (argc != 4 && argc != 6 && argc != 7 && argc != 9 && argc != 10 && argc != 11)
        {
            throw std::invalid_argument(
                "usage: shora_fs_steady hot|uniform off|auto|pin SEED [40|160 0|8 [scheduled] | 320 8 scheduled|merged "
                "WINDOWS COMPETING_MIB_S [demand|early|probe|early-probe [base|paced]]]"
            );
        }
        std::string_view workload = argv[1];
        std::string_view mode = argv[2];
        std::string_view arg = argv[3];
        unsigned seed = 0;
        auto [end, ec] = std::from_chars(arg.data(), arg.data() + arg.size(), seed);
        if ((workload != "hot" && workload != "uniform") || (mode != "off" && mode != "auto" && mode != "pin")
            || ec != std::errc{} || end != arg.data() + arg.size())
        {
            throw std::invalid_argument("bad benchmark arguments");
        }
        const bool trace = argc >= 6;
        const bool scheduled = argc >= 7;
        const bool extended = argc >= 9;
        const bool breakdown = argc >= 10;
        const bool track = argc == 11;
        const bool paced = track && std::string_view(argv[10]) == "paced";
        if (track && !paced && std::string_view(argv[10]) != "base")
        {
            throw std::invalid_argument("bad reset policy");
        }
        std::string_view policy = breakdown ? argv[9] : "demand";
        file_writeback_options wb{
            policy == "early" || policy == "early-probe",
            policy == "probe" || policy == "early-probe"
        };
        if (!wb.early && !wb.probe && policy != "demand")
        {
            throw std::invalid_argument("bad writeback policy");
        }
        const bool merge = extended && std::string_view(argv[6]) == "merged";
        auto number = [](std::string_view value)
        {
            unsigned result = 0;
            auto [ptr, code] = std::from_chars(value.data(), value.data() + value.size(), result);
            if (code != std::errc{} || ptr != value.data() + value.size())
            {
                throw std::invalid_argument("bad load arguments");
            }
            return result;
        };
        unsigned rounds = extended ? number(argv[7]) : 0;
        unsigned rate = extended ? number(argv[8]) : 0;
        std::string_view count = trace ? argv[4] : "40";
        std::string_view depth = trace ? argv[5] : "0";
        if ((scheduled && ((!merge && std::string_view(argv[6]) != "scheduled") || depth != "8"))
            || (extended ? (count != "320" || rounds < 2 || rounds > 256 || rate > 256)
                         : (count != "40" && count != "160"))
            || (depth != "0" && depth != "8"))
        {
            throw std::invalid_argument("bad trace geometry or depth");
        }
        std::cout << "workload,cache,seed,window,live,capacity,written,seconds,write_mib_s,p50_us,p99_us,max_us,normal_"
                     "p99_us,gc_calls,gc_p99_us,read_p99_us,hits,sync_max_us,resets,copied,logical_wa,reclaimed,packs,"
                     "reopen_ms,peak_kib,gc_move_us,gc_flush_us,gc_reset_us,"
                     "batches,proactive,proactive_resets,loans,borrowed_bytes,cooled_bytes,reserve,wait_p99_us,wait_"
                     "max_us,read_max_us";
        if (trace)
        {
            std::cout << ",scheduled,reset_groups,early_checkpoints,reserve_limits,reset_yields,fsyncs,range_fua";
            if (extended)
            {
                std::cout << ",merge,merged_flushes,competing_target,competing_mib";
                if (breakdown)
                {
                    std::cout << ",early_writeback,probe,wb_calls,wb_bytes,wb_dropped,wb_submit_ns";
                    if (track)
                    {
                        std::cout << ",paced,graces,urgent,delay_ns";
                    }
                }
            }
        }
        std::cout << '\n';
        run(workload,
            mode,
            seed,
            trace,
            number(count),
            depth == "0" ? 0 : 8,
            scheduled,
            merge,
            rounds,
            rate,
            breakdown,
            wb,
            track,
            paced);
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
