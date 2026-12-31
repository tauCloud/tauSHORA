// Cold Format 3 reads. Keep real callback threads and member queues so
// time spent waiting for a checksum under the guard delays other readers.
#include <tau/shora/fs/logged_session.hpp>
#include <tau/shora/io/engine.hpp>
#include "../apps/shorafs/fair_requests.hpp"
#include "../tests/support/read_timing.hpp"
#include "../tests/support/v9.hpp"
#include "log-timing.hpp"

#include <future>
#include <iomanip>
#include <numeric>
#include <random>
#include <set>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using timer = std::chrono::steady_clock;
using region = timing_model::region;
constexpr auto page = 4_KiB, unit = 64_KiB, size = 32_GiB;
// Give the sparse simulator time to copy and verify the bytes. The
// rate and missed-turn test use the same scaled clock on both paths.
constexpr unsigned stretch = 8;

// One head and one queue per drive, shared by CMR and SMR. Reserve
// service in arrival order, then wait outside the scheduling lock.
struct spindle
{
    timing_model model;
    timer::time_point free{};
    std::uint64_t sums = 0, other = 0, cursor = 0, late = 0, queued = 0;

    explicit spindle(bool rotation)
        : model(1, rotation ? scan_disk(250_MiB) : log_member(false))
    {
    }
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
    bool rotation = false, concurrent = true;
    unsigned placement = 0, prefix = 0;
    std::array<std::set<std::uint64_t>, 2> fetched;
    std::uint64_t repeated = 0;
    cli::fair_requests queue;
    std::size_t requests = 0;
    timer::duration longest{}, wait{};
    double seconds = 0;

    explicit workload(bool turns = false)
        : disks{spindle(turns), spindle(turns), spindle(turns), spindle(turns)}
        , rotation(turns)
    {
    }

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
            if (placement || rotation)
            {
                for (auto p = at; p < at + n; p += unit)
                {
                    repeated += fetched[m % 2].insert(p).second ? 0 : unit;
                }
            }
        }
        peak_total = std::max(peak_total, active + metadata);
        const auto before = d.model.sync();
        d.model.issue(0, timing_model::command::read, view, at, n);
        const auto service = std::chrono::nanoseconds(d.model.sync() - before);
        const auto now = timer::now();
        if (rotation && view == region::data && at == d.cursor && d.free != timer::time_point{})
        {
            // An empty queue misses the next sector. Charge the rest
            // of the turn, including time already spent on the host.
            if (now > d.free)
            {
                const std::chrono::nanoseconds turn(stretch * turn_ns);
                d.free += ((now - d.free) / turn + 1) * turn;
                ++d.late;
            }
            else
            {
                ++d.queued;
            }
        }
        d.cursor = view == region::data ? at + n : UINT64_MAX;
        const auto end = d.free = std::max(now, d.free) + service * (rotation ? stretch : 1);
        lock.unlock();
        if (!placement)
        {
            std::this_thread::sleep_until(end);
        }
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
        offsets.resize(placement ? 256 : scan ? 1024 : depth == 1 ? 128 : 512);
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
        unsigned issued = 0;
        std::vector<std::future<void>> tasks;
        tasks.reserve(depth);
        const auto begin = timer::now();
        const auto worker = [&]
        {
            byte_buffer tag;
            if (placement)
            {
                tag.resize(length);
            }
            for (;;)
            {
                const auto i = next++;
                if (i >= offsets.size())
                {
                    return;
                }
                const auto arrival = timer::now();
                auto lock = fifo ? queue.acquire(*this, [] { return false; }) : acquire();
                auto waiting = timer::now() - arrival;
                // Compare identical ordered demands even if workers
                // race to join the FIFO in a different order.
                const auto at = offsets[rotation ? issued++ : i];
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
                if (placement)
                {
                    tag.front() = static_cast<std::uint8_t>(i);
                }
                check(fs.read(ino, at, length) == (placement ? tag : expected), "wrong file data");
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
        seconds = std::chrono::duration<double>(timer::now() - begin).count();
        requests = offsets.size();
    }

    // Read the device counters only after the last speculative callback.
    void report(unsigned depth, bool scan)
    {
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
        check(scan || (data == requests && bytes == data * unit), "unexpected shard reads");
        if (rotation || placement)
        {
            std::uint64_t late = 0;
            std::uint64_t queued = 0;
            for (const auto& d : disks)
            {
                late += d.late;
                queued += d.queued;
            }
            check(!rotation || (!repeated && bytes == requests * 1_MiB), "ordered scan repeated a shard");
            std::cout << concurrent << ',' << placement << ',' << prefix << ',' << requests << ',' << data << ','
                      << bytes / 1_KiB << ',' << repeated / 1_KiB << ',' << sums << ',' << other << ',' << late << ','
                      << queued << ',' << (rotation ? stretch * requests / seconds : 0) << '\n';
            return;
        }
        std::cout
            << (fifo   ? "fifo"
                : scan ? "scan"
                       : "point")
            << ',' << depth << ',' << requests << ',' << requests / seconds << ','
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
            lanes[m]->subrange_reads = concurrent;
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
            if (!rotation)
            {
                fs.enable_staging(
                    std::make_shared<v9_device>(std::make_shared<v9_media>("stage", 16_MiB), rig.metadata.scheduler)
                );
            }
            std::cout << (rotation ? "ordinary," : "stage,");
            run(fs, rig, depth, scan);
        }
        report(depth, scan);
    }
};

// Change only write order. A logged direct WRITE records the native
// address allocated in that order. Demand still walks the file in order.
void placement_pass(unsigned width, unsigned prefix)
{
    v9_rig rig({raid_layout::raid10, 4}, 12);
    std::uint64_t journal = 0;
    {
        auto array = rig.create(8, unit);
        journal = checkpoint_store::media_size + array->journal_layout().region_offset;
        array->create_volume("files", 8);
        shora_fs fs(*array, "files", shora_fs::mode::format, 8192, 3);
        fs.create("large");
        fs.sync();
        array->close();
    }
    rig.restart();
    write_log::devices logs{};
    logs[0] = std::make_shared<v9_device>(std::make_shared<v9_media>("log", 4_GiB), rig.metadata.scheduler);
    const zoned_file_set members{rig.metadata.devices, rig.devices};
    write_log_fence::bind(members, "files", logs, write_log_fence::mode::single);
    {
        logged_session fs(members, "files", logs, logged_session::mode::writable);
        const auto ino = require_value(fs.lookup("large"), errc::corrupt, "missing file").ino;
        if (prefix)
        {
            fs.write(fs.create("prefix").ino, 0, byte_buffer(prefix * 1_KiB));
        }
        byte_buffer data(1_MiB);
        std::mt19937 rng(620); // NOLINT(bugprone-random-generator-seed) Repeat the same placement.
        std::vector<unsigned> order(256);
        std::iota(order.begin(), order.end(), 0U);
        for (unsigned i = 0; i < order.size(); i += width)
        {
            std::shuffle(order.begin() + i, order.begin() + i + width, rng);
        }
        for (auto i : order)
        {
            data.front() = static_cast<std::uint8_t>(i);
            fs.write(ino, i * 1_MiB, data);
        }
        fs.sync();
        fs.drain();
    }
    rig.restart();
    for (bool concurrent : {false, true})
    {
        workload job;
        job.placement = width;
        job.journal = journal;
        job.prefix = prefix;
        job.concurrent = concurrent;
        job.trial(rig, logs, 1, true);
    }
}

void compare(bool cold, bool both, bool fragmented, bool rotation)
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
        for (std::uint64_t at = 0; at < (rotation ? 1_GiB : size); at += zeros.size())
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
        if (rotation)
        {
            for (bool concurrent : {false, true})
            {
                workload job(true);
                job.concurrent = concurrent;
                job.journal = journal;
                job.fifo = true;
                job.trial(rig, logs, 16, true);
            }
            continue;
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
    const std::string_view option = argc == 2 ? argv[1] : "";
    std::cout << std::unitbuf << std::fixed << std::setprecision(2);
    if (option == "--rotation" || option == "--placement")
    {
        std::cout << "mode,concurrent,write_width,prefix_KiB,MiB,commands,data_KiB,repeated_KiB,sums,other,late,queued,"
                     "MiB_s\n";
        if (option == "--rotation")
        {
            compare(false, false, false, true);
        }
        else
        {
            for (auto width : {1U, 4U, 16U, 32U, 64U})
            {
                placement_pass(width, 0);
                placement_pass(width, 196);
            }
        }
        return 0;
    }
    std::cout << "mode,job,depth,requests,iops,max_ms,wait_at_max_ms,data,data_KiB,sums,other,meta_KiB,seeks,busy_ns,"
                 "peak_data,peak_meta,peak_total,guarded_meta,m0,m1,m2,m3\n";
    check(
        argc == 1 || option == "--cold" || option == "--both" || option == "--fragmented",
        "expected --cold, --both, --fragmented, --rotation or --placement"
    );
    compare(option == "--cold" || option == "--both", option == "--both", option == "--fragmented", false);
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
