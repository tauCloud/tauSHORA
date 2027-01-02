// Drained, folded Format 3 images. Model the member traffic of ordered
// requests separately from the cost of creating and reopening the image.
#include <tau/shora/fs/logged_session.hpp>
#include "../tests/support/v9.hpp"
#include "log-timing.hpp"

#include <iomanip>
#include <random>
#include <set>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
constexpr auto size = 2_GiB, page = 4_KiB, unit = 64_KiB;
constexpr unsigned per_turn = 1024;
using session = logged_session;
using region = timing_model::region;

// One head for both regions. Overlap independent members in a fill
// or demand, with a barrier between metadata and data, and at return.
struct service
{
    std::array<timing_model, 4> disks{
        timing_model(1, log_member(false)),
        timing_model(1, log_member(false)),
        timing_model(1, log_member(false)),
        timing_model(1, log_member(false))
    };
    std::mutex mutex;
    region last = region::metadata;
    std::uint64_t elapsed = 0;
    std::array<std::uint64_t, 4> start{};

    void sync()
    {
        std::uint64_t slowest = 0;
        for (unsigned m = 0; m < disks.size(); ++m)
        {
            const auto end = disks[m].sync();
            slowest = std::max(slowest, end - start[m]);
            start[m] = end;
        }
        elapsed += slowest;
    }

    void read(unsigned m, region where, std::uint64_t at, std::size_t n)
    {
        const std::scoped_lock lock(mutex);
        if (where != last)
        {
            sync();
            last = where;
        }
        disks[m].issue(0, timing_model::command::read, where, at, n);
    }
};

struct fixture
{
    v9_rig rig{{raid_layout::raid10, 4}, 20};
    write_log::devices logs{};
    std::shared_ptr<v9_media> log = std::make_shared<v9_media>("log", 4_GiB);
    std::vector<std::uint8_t> tags = std::vector<std::uint8_t>(size / page);
    std::mt19937 rng{620}; // NOLINT(bugprone-random-generator-seed) Reproduce the same turns.
    unsigned turns = 0;
    std::uint64_t ino = 0;
    std::mutex guard;

    zoned_file_set members() const
    {
        return {rig.metadata.devices, rig.devices};
    }

    void format()
    {
        {
            auto array = rig.create(16, unit);
            array->create_volume("files", 16);
            shora_fs fs(*array, "files", shora_fs::mode::format, 131072, 3);
            ino = fs.create("base").ino;
            const byte_buffer zeros(1_MiB);
            for (auto at = 0_MiB; at < size; at += 1_MiB)
            {
                fs.write(ino, at, zeros);
                if ((at + 1_MiB) % 128_MiB == 0)
                {
                    fs.sync();
                }
            }
            array->close();
        }
        rig.restart();
        logs[0] = std::make_shared<v9_device>(log, rig.metadata.scheduler);
        write_log_fence::bind(members(), "files", logs, write_log_fence::mode::single, 512);
    }

    session open(logged_index_cache cache = {}) const
    {
        return {members(), "files", logs, session::mode::writable, {}, shora_fs::unix_ns, 0, cache};
    }

    void install(unsigned count)
    {
        {
            auto fs = open();
            fs.enable_pipeline(guard);
            std::unique_lock lock(guard);
            byte_buffer data(page);
            while (turns < count)
            {
                std::set<unsigned> offsets;
                while (offsets.size() < per_turn)
                {
                    offsets.insert(rng() % tags.size());
                }
                ++turns;
                for (auto i : offsets)
                {
                    data.front() = tags[i] = static_cast<std::uint8_t>(turns);
                    fs.write(ino, i * page, data);
                }
                fs.sync();
                for (;;)
                {
                    const auto step = fs.background_step(lock, fs.background_budget(), true);
                    if (step.edits)
                    {
                        check(step.edits == 1 && step.pages == per_turn, "split install");
                        break;
                    }
                    check(step.remap || step.fold, "no install progress");
                }
                if (turns % 10 == 0)
                {
                    std::cerr << turns << " installed\n";
                }
            }
            fs.close();
        }
        // A live delta table contains all slots in RAM. Finish the
        // ordinary idle fold before measuring cold tree misses.
        auto fs = open({.suffix_pairs = 0});
        fs.enable_pipeline(guard);
        std::unique_lock lock(guard);
        while (fs.idle_fold_due() || fs.remap_pending())
        {
            fs.background_step(lock, 1, false);
        }
        fs.close();
    }

    void run(std::size_t target = 0, std::size_t files = 8192)
    {
        service time;
        // Scale both decoded caches by the file size ratio.
        auto fs = open({512, files});
        fs.configure_scans({.target = target});
        fs.enable_pipeline(guard);
        std::unique_lock lock(guard);
        check(!fs.stats().dirty_bytes, "undrained log");
        for (unsigned m = 0; m < 4; ++m)
        {
            rig.metadata.simulated[m]->before_read = [&, m](auto at, auto n) { time.read(m, region::metadata, at, n); };
            rig.simulated[m]->data.before_read = [&, m](auto at, auto n) { time.read(m, region::data, at, n); };
        }
        byte_buffer expected(1_MiB);
        std::uint64_t first = size;
        for (auto at = 0_MiB; at < size; at += 1_MiB)
        {
            if (auto hint = fs.prepare_read_hint(ino, at, 1_MiB))
            {
                lock.unlock();
                hint();
                lock.lock();
                time.sync();
                if (fs.read_stats().fragments.outcomes[fragment_stats::filled])
                {
                    first = std::min(first, at);
                }
            }
            for (auto j = 0_KiB; j < 1_MiB; j += page)
            {
                expected[j] = tags[(at + j) / page];
            }
            check(fs.read(ino, at, 1_MiB) == expected, "wrong scan bytes");
            time.sync();
        }
        member_io_counters total;
        for (unsigned m = 0; m < 4; ++m)
        {
            rig.metadata.simulated[m]->before_read = {};
            rig.simulated[m]->data.before_read = {};
            total += time.disks[m].totals();
        }
        const auto stats = fs.read_stats();
        const auto& f = stats.fragments;
        std::cout << turns << ',' << files << ',' << target / 1_MiB << ',' << f.started << ','
                  << f.outcomes[fragment_stats::filled] << ',' << f.started - f.outcomes[fragment_stats::filled] << ','
                  << first / 1_MiB << ',' << total.data_reads << ',' << total.reads - total.data_reads << ','
                  << total.reads << ','
                  << static_cast<double>(total.read_bytes) / 1_KiB / static_cast<double>(total.reads) << ','
                  << static_cast<double>(total.read_bytes) / size << ','
                  << 1e9 * static_cast<double>(size) / 1_MiB / static_cast<double>(time.elapsed) << ','
                  << static_cast<double>(stats.fragment_peak_bytes) / 1_MiB << ',' << f.metadata_pages << ','
                  << f.metadata_splits << ',' << f.address_splits << ',' << f.budget_splits;
        for (auto n : std::span(f.outcomes).subspan(1))
        {
            std::cout << ',' << n;
        }
        std::cout << '\n';
        fs.close();
    }
};
} // namespace

int main(int argc, char** argv)
try
{
    const bool cold = argc == 2 && std::string_view(argv[1]) == "--cold";
    check(argc == 1 || cold, "expected --cold");
    std::cout << std::unitbuf << std::fixed << std::setprecision(2)
              << "turns,cache,target,started,filled,gave_up,first_MiB,data_commands,meta_commands,commands,KiB_per_"
                 "command,amplification,MiB_s,peak_MiB,pages,meta_splits,address_splits,budget_splits,clean,cancelled,"
                 "changed,metadata,addresses,budget,inflight,error\n";
    fixture disk;
    disk.format();
    for (auto turns : {100, 200, 277, 305, 400})
    {
        disk.install(turns);
        disk.run(0, cold ? 1024 : 8192);
        if (turns == 305 && !cold)
        {
            for (auto target : {64_MiB, 128_MiB, 256_MiB, 384_MiB})
            {
                disk.run(target);
            }
        }
    }
    return 0;
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
