// S4. Four regular-file members, never a block device. Each row is a
// 64 MiB window, including the time spent on reads, GC and sync barriers.
#include <tau/shora/fs/maintenance.hpp>
#include <tau/shora/io/engine.hpp>
#include "../tests/support/fixtures.hpp"

#include <charconv>
#include <chrono>
#include <random>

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
    shora_fs::statistics before, after;
    file_cache::statistics cache;
};

// Only the foreground thread submits logical work under the maintenance
// guard. The commit thread is disabled. Reset completions run independently
// and carry FIFO tickets back to the submitting request, even across sync.
struct request_sample
{
    unsigned window, op;
    const char* kind;
    double us, lock_us;
    std::uint64_t gc;
    stripe_concurrency_stats before, after;
};

void emit_trace(const std::vector<request_sample>& requests, const std::vector<array_options::reset_event>& jobs)
{
    std::clog.precision(12);
    std::clog
        << "window,op,kind,us,lock_us,gc,journals,prepare_ns,flush_ns,fua_ns,checkpoints,checkpoint_ns,"
           "checkpoint_flush_ns,inline,inline_ns,wait_ns,first_ticket,queued,queue_ns,service_ns,max_service_ns,peak\n";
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
                  << b.reset_peak << '\n';
    }
}

void run(
    std::string_view workload,
    std::string_view mode,
    unsigned seed,
    bool trace,
    unsigned zones,
    unsigned depth,
    bool scheduled
)
{
    test::temp_directory scratch;
    std::vector<std::string> paths;
    for (unsigned i = 0; i < 4; ++i)
    {
        paths.push_back(scratch.path / ("member-" + std::to_string(i)));
        file_zoned_device::create(paths.back(), {4096, 256, 256, 0, 0}, zones + 4, zones == 40 ? 48_MiB : 128_MiB);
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
    std::vector<window> windows(zones == 40 ? 4 : 6);
    std::vector<request_sample> requests;
    std::vector<array_options::reset_event> jobs;
    array_options options;
    options.stripe_cache_bytes = 0;
    if (trace)
    {
        requests.reserve(windows.size() * 1041);
        jobs.reserve(windows.size() * 1024);
        options.deferred_reset_limit = depth;
        options.schedule_reclamation = scheduled;
        options.io = std::make_shared<io::engine>(io::backend::threads);
        options.reset_observer = [&](auto job) { jobs.push_back(job); };
    }
    {
        auto members = open_zoned_files(paths, true, scheduled);
        auto persistence = [&]
        {
            std::pair<std::uint64_t, std::uint64_t> totals{};
            for (const auto& member : members.data)
            {
                const auto& file = static_cast<const file_zoned_device&>(*member);
                totals.first += file.flush_count();
                totals.second += file.range_writes();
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
        shora_fs fs(array, "files", shora_fs::mode::format, zones == 40 ? 1024 : 4096);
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
                action();
                double us = elapsed(t);
                auto gc = fs.collections() - prior;
                if (trace)
                {
                    requests.push_back({number, op, kind, us, waited, gc, before, array.concurrency_stats()});
                }
                return std::tuple{us, waited, gc};
            };
            const auto initial = array.concurrency_stats();
            const auto counts = persistence();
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
            sample.yields = final.reset_yields - initial.reset_yields;
            sample.fsyncs = persistence().first - counts.first;
            sample.range_fua = persistence().second - counts.second;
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
        emit_trace(requests, jobs);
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
        }
        std::cout << '\n';
    }
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        if (argc != 4 && argc != 6 && argc != 7)
        {
            throw std::invalid_argument(
                "usage: shora_fs_steady hot|uniform off|auto|pin SEED [40|160 0|8 [scheduled]]"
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
        const bool scheduled = argc == 7;
        std::string_view count = trace ? argv[4] : "40";
        std::string_view depth = trace ? argv[5] : "0";
        if ((scheduled && (std::string_view(argv[6]) != "scheduled" || depth != "8"))
            || (count != "40" && count != "160") || (depth != "0" && depth != "8"))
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
        }
        std::cout << '\n';
        run(workload, mode, seed, trace, count == "40" ? 40 : 160, depth == "0" ? 0 : 8, scheduled);
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
