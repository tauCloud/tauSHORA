// Cold Format 3 reads. Keep real callback threads and member queues so
// time spent waiting for a checksum under the guard delays other readers.
#include <tau/shora/fs/logged_session.hpp>
#include <tau/shora/io/engine.hpp>
#include "../apps/shorafs/fair_requests.hpp"
#include "../tests/support/v9.hpp"
#include "log-timing.hpp"

#include <future>
#include <iomanip>
#include <numeric>
#include <random>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using timer = std::chrono::steady_clock;
using region = timing_model::region;
constexpr auto page = 4_KiB, unit = 64_KiB, size = 32_GiB;

// One head and one queue per drive, shared by CMR and SMR. Reserve
// service in arrival order, then wait outside the scheduling lock.
struct spindle
{
    timing_model model{1, log_member(false)};
    timer::time_point free{};
    std::uint64_t sums = 0, other = 0;
};

struct workload
{
    std::mutex scheduling;
    std::array<spindle, 4> disks;
    std::array<std::shared_ptr<native_io_counts>, 4> lanes;
    unsigned active = 0, peak = 0, metadata = 0, peak_metadata = 0, peak_total = 0;
    // Index reads run on the caller, including during guarded demand.
    static inline thread_local bool in_hint = false;
    std::uint64_t guarded_metadata = 0;
    bool cold = false, both = false;
    std::mutex guard;
    std::uint64_t journal = 0;
    bool fifo = false, fragmented = false;
    cli::fair_requests queue;

    std::unique_lock<std::mutex> acquire()
    {
        return std::unique_lock(guard);
    }

    void read(unsigned m, region view, std::uint64_t at, std::size_t n)
    {
        std::unique_lock lock(scheduling);
        auto& d = disks[m];
        if (view == region::metadata)
        {
            guarded_metadata += !in_hint;
            peak_metadata = std::max(peak_metadata, ++metadata);
            // V9 reserves two padded tail records per slot before the
            // checksum index. The journal immediately follows the index.
            constexpr auto first = checkpoint_store::media_size + 2048 * (2 * unit + page);
            if (at >= first && at + n <= journal)
            {
                ++d.sums;
            }
            else
            {
                ++d.other;
            }
        }
        else
        {
            peak = std::max(peak, ++active);
        }
        peak_total = std::max(peak_total, active + metadata);
        const auto before = d.model.sync();
        d.model.issue(0, timing_model::command::read, view, at, n);
        const auto service = std::chrono::nanoseconds(d.model.sync() - before);
        const auto end = d.free = std::max(timer::now(), d.free) + service;
        lock.unlock();
        std::this_thread::sleep_until(end);
        lock.lock();
        --(view == region::data ? active : metadata);
    }

    template <class Fs>
    void run(Fs& fs, v9_rig& rig, unsigned depth, bool scan)
    {
        const auto ino = require_value(fs.lookup("large"), errc::corrupt, "missing file").ino;
        const auto length = scan ? 1_MiB : page;
        const byte_buffer expected(length);
        std::vector<std::uint64_t> offsets(size / unit);
        std::iota(offsets.begin(), offsets.end(), 0ULL);
        if (!scan)
        {
            std::mt19937 rng(620); // NOLINT(bugprone-random-generator-seed) Identical cold shards.
            // Warm every checksum leaf with one demand, on a shard
            // excluded from the timed trace. Let a small LRU evict.
            constexpr auto leaf = 64 * (2 * unit);
            for (auto pos = 0_MiB; pos < size; pos += leaf)
            {
                check(fs.read(ino, pos, page) == expected, "bad warmup");
            }
            std::erase_if(offsets, [](auto i) { return i % (leaf / unit) == 0; });
            if (fragmented)
            {
                std::erase_if(offsets, [](auto i) { return i % 16 != 1 + (i / 16) % 2; });
            }
            std::ranges::shuffle(offsets, rng);
        }
        offsets.resize(scan ? 1024 : depth == 1 ? 128 : 512);
        for (auto& at : offsets)
        {
            // The fragmented fixture replaces page seven in every
            // one MiB window. Probe surviving pages on both sides.
            at = scan         ? at * length
                 : fragmented ? at * unit + (at / 16 % 2 ? 8 : 6) * page
                              : at * unit + (at % 16) * page;
        }
        for (unsigned m = 0; m < disks.size(); ++m)
        {
            rig.metadata.simulated[m]->before_read = [&, m](auto at, auto n) { read(m, region::metadata, at, n); };
            lanes[m]->trace_read = [&, m](auto at, auto n) { read(m, region::data, at, n); };
            lanes[m]->reads = lanes[m]->read = 0;
        }

        std::atomic<unsigned> next{};
        timer::duration longest{};
        timer::duration wait{};
        std::vector<std::future<void>> tasks;
        tasks.reserve(depth);
        const auto begin = timer::now();
        const auto worker = [&]
        {
            for (;;)
            {
                const auto i = next++;
                if (i >= offsets.size())
                {
                    return;
                }
                const auto at = offsets[i];
                const auto arrival = timer::now();
                auto lock = fifo ? queue.acquire(*this, [] { return false; }) : acquire();
                auto waiting = timer::now() - arrival;
                if (!scan)
                {
                    if (auto hint = fs.prepare_read_hint(ino, at, length))
                    {
                        lock.unlock();
                        in_hint = true;
                        hint();
                        in_hint = false;
                        const auto retry = timer::now();
                        lock.lock();
                        waiting += timer::now() - retry;
                    }
                }
                check(fs.read(ino, at, length) == expected, "wrong file data");
                fs.touch_access(ino);
                const auto elapsed = timer::now() - arrival;
                if (elapsed > longest)
                {
                    longest = elapsed;
                    wait = waiting;
                }
            }
        };
        for (unsigned i = 0; i < depth; ++i)
        {
            tasks.push_back(std::async(std::launch::async, worker));
        }
        for (auto& t : tasks)
        {
            t.get();
        }
        const auto seconds = std::chrono::duration<double>(timer::now() - begin).count();
        member_io_counters total;
        std::uint64_t sums = 0;
        std::uint64_t other = 0;
        std::uint64_t data = 0;
        std::uint64_t bytes = 0;
        for (auto& d : disks)
        {
            sums += d.sums;
            other += d.other;
            total += d.model.totals();
        }
        for (const auto& lane : lanes)
        {
            data += lane->reads;
            bytes += lane->read;
        }
        check(total.reads == sums + other + data, "unaccounted member read");
        check(scan || (data == offsets.size() && bytes == data * unit), "unexpected shard reads");
        std::cout
            << (fifo   ? "fifo"
                : scan ? "scan"
                       : "point")
            << ',' << depth << ',' << offsets.size() << ',' << offsets.size() / seconds << ','
            << std::chrono::duration<double, std::milli>(longest).count() << ','
            << std::chrono::duration<double, std::milli>(wait).count() << ',' << data << ',' << bytes / 1_KiB << ','
            << sums << ',' << other << ',' << (total.read_bytes - bytes) / 1_KiB << ',' << total.other_seeks << ','
            << total.busy_ns << ',' << peak << ',' << peak_metadata << ',' << peak_total << ',' << guarded_metadata;
        for (const auto& lane : lanes)
        {
            std::cout << ',' << lane->reads;
        }
        std::cout << '\n';
    }

    void trial(const v9_rig& image, const write_log::devices& logs, unsigned depth, bool scan)
    {
        v9_rig rig(image);
        for (unsigned m = 0; m < disks.size(); ++m)
        {
            lanes[m] = std::make_shared<native_io_counts>();
            lanes[m]->subrange_reads = true;
            rig.devices[m] = std::make_shared<counted_zoned_device>(rig.devices[m], lanes[m]);
        }
        if (logs[0])
        {
            logged_index_cache cache;
            if (cold)
            {
                cache.checksums = 256;
                if (both)
                {
                    cache.files = 256;
                }
            }
            logged_session fs(
                {rig.metadata.devices, rig.devices},
                "files",
                logs,
                logged_session::mode::writable,
                {},
                shora_fs::unix_ns,
                0,
                cache
            );
            fs.enable_pipeline(guard);
            std::cout << "log,";
            run(fs, rig, depth, scan);
        }
        else
        {
            array_options options;
            options.index_cache_id = "fs/files";
            options.index_cache_pages = 8192;
            options.io = std::make_shared<io::engine>(io::backend::threads);
            options.retain_single_shards = true;
            auto array = rig.open(true, options);
            shora_fs fs(*array, "files", shora_fs::mode::mount);
            if (cold)
            {
                array->set_index_cache_pages("native/checksums", 256);
                if (both)
                {
                    array->set_index_cache_pages("fs/files", 256);
                }
            }
            fs.enable_staging(
                std::make_shared<v9_device>(std::make_shared<v9_media>("stage", 16_MiB), rig.metadata.scheduler)
            );
            std::cout << "stage,";
            run(fs, rig, depth, scan);
        }
    }
};

void compare(bool cold, bool both, bool fragmented)
{
    v9_rig rig({raid_layout::raid10, 4});
    std::uint64_t journal = 0;
    {
        auto array = rig.create(130, unit);
        journal = checkpoint_store::media_size + array->journal_layout().region_offset;
        array->create_volume("files", 130);
        shora_fs fs(*array, "files", shora_fs::mode::format, 393216, 3);
        const auto ino = fs.create("large").ino;
        const byte_buffer zeros(1_MiB);
        for (std::uint64_t at = 0; at < size; at += zeros.size())
        {
            fs.write(ino, at, zeros);
            if ((at + zeros.size()) % 128_MiB == 0)
            {
                fs.sync();
            }
        }
        if (fragmented)
        {
            // The same shuffled 4 KiB replacements on both builds.
            std::vector<std::uint64_t> positions(size / 1_MiB);
            std::iota(positions.begin(), positions.end(), 0ULL);
            std::mt19937 rng(12345); // NOLINT(bugprone-random-generator-seed) Fixed layout.
            std::ranges::shuffle(positions, rng);
            for (auto i : positions)
            {
                fs.write(ino, i * 1_MiB + (1 + i % 2) * unit + 7 * page, std::span(zeros).first(page));
            }
        }
        fs.sync();
        array->close();
    }
    rig.restart();
    write_log::devices logs{};
    for (bool logged : {false, true})
    {
        if (fragmented && !logged)
        {
            continue;
        }
        if (logged)
        {
            logs[0] = std::make_shared<v9_device>(std::make_shared<v9_media>("log", 4_GiB), rig.metadata.scheduler);
            write_log_fence::bind({rig.metadata.devices, rig.devices}, "files", logs, write_log_fence::mode::single);
        }
        for (unsigned depth : {1U, 32U, 16U})
        {
            if (cold && depth == 16)
            {
                continue;
            }
            workload job;
            job.fragmented = fragmented;
            job.cold = cold;
            job.both = both;
            job.journal = journal;
            job.trial(rig, logs, depth, depth == 16);
        }
        if (logged && !cold && !fragmented)
        {
            workload job;
            job.journal = journal;
            job.fifo = true;
            job.trial(rig, logs, 16, true);
        }
    }
}
} // namespace

int main(int argc, char** argv)
try
{
    std::cout << std::unitbuf << std::fixed << std::setprecision(2)
              << "mode,job,depth,requests,iops,max_ms,wait_at_max_ms,data,data_KiB,sums,other,meta_KiB,seeks,busy_ns,"
                 "peak_data,peak_meta,peak_total,guarded_meta,m0,m1,m2,m3\n";
    const std::string_view option = argc == 2 ? argv[1] : "";
    check(
        argc == 1 || option == "--cold" || option == "--both" || option == "--fragmented",
        "expected --cold, --both or --fragmented"
    );
    compare(option == "--cold" || option == "--both", option == "--both", option == "--fragmented");
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
