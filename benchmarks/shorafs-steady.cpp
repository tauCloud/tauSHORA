// S4. Four regular-file members, never a block device. Each row is a
// 64 MiB window, including the time spent on reads, GC and sync barriers.
#include <tau/shora/fs/maintenance.hpp>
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
    shora_fs::statistics before, after;
    file_cache::statistics cache;
};

void run(std::string_view workload, std::string_view mode, unsigned seed)
{
    test::temp_directory scratch;
    std::vector<std::string> paths;
    for (unsigned i = 0; i < 4; ++i)
    {
        paths.push_back(scratch.path / ("member-" + std::to_string(i)));
        file_zoned_device::create(paths.back(), {4096, 256, 256, 0, 0}, 44, 48_MiB);
    }
    byte_buffer expected(74_MiB);
    byte_buffer hot(2_MiB, 0xac);
    std::mt19937 rng(seed);
    for (auto& b : expected)
    {
        b = static_cast<std::uint8_t>(rng());
    }
    std::array<window, 4> windows;
    array_options options;
    options.stripe_cache_bytes = 0;
    {
        auto members = open_zoned_files(paths, true);
        stripe_array array(
            checkpoint_store::create(members.metadata, {raid_layout::raid10, 4}, "steady"),
            members.data,
            40,
            64_KiB,
            false,
            options
        );
        array.create_volume("files", 40);
        shora_fs fs(array, "files", shora_fs::mode::format, 1024);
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
        for (auto& sample : windows)
        {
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
                auto waited = elapsed(t);
                auto prior = fs.collections();
                fs.write(target, offset, data);
                double us = elapsed(t);
                sample.writes.push_back(us);
                sample.waits.push_back(waited);
                (fs.collections() == prior ? sample.normal : sample.gc).push_back(us);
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
                    fs.sync();
                    sample.syncs.push_back(elapsed(t));
                    if (i != 1023)
                    {
                        guard.unlock();
                    }
                }
            }
            sample.us = elapsed(started);
            sample.after = fs.stats();
            sample.cache = fs.cache_stats();
            sample.cache.hits -= hits;
            require(
                sample.after.capacity == 80_MiB && sample.after.live == 76_MiB && sample.after.refused == 0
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
                  << quantile(w.waits, 99) << ',' << quantile(w.waits, 100) << ',' << quantile(w.reads, 100) << '\n';
    }
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        if (argc != 4)
        {
            throw std::invalid_argument("usage: shora_fs_steady hot|uniform off|auto|pin SEED");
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
        std::cout << "workload,cache,seed,window,live,capacity,written,seconds,write_mib_s,p50_us,p99_us,max_us,normal_"
                     "p99_us,gc_calls,gc_p99_us,read_p99_us,hits,sync_max_us,resets,copied,logical_wa,reclaimed,packs,"
                     "reopen_ms,peak_kib,gc_move_us,gc_flush_us,gc_reset_us,"
                     "batches,proactive,proactive_resets,loans,borrowed_bytes,cooled_bytes,reserve,wait_p99_us,wait_"
                     "max_us,read_max_us\n";
        run(workload, mode, seed);
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
