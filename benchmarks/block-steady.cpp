#include <tau/shora/block/block_volume.hpp>
#include <tau/shora/device/file_zoned.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>

#include <sys/resource.h>
#include <unistd.h>

using namespace tau::shora;

namespace
{
using monotonic_clock = std::chrono::steady_clock;

std::uint64_t number(const char* text)
{
    std::string_view s(text);
    std::uint64_t value = 0;
    auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), value);
    require(error == std::errc{} && end == s.data() + s.size(), errc::invalid, "invalid benchmark number");
    return value;
}

std::uint64_t random(std::uint64_t& state)
{
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

byte_buffer payload(std::uint64_t lba, std::uint64_t version)
{
    byte_buffer bytes(4096);
    std::uint64_t state = (lba + 1) * 0x9e3779b97f4a7c15ULL ^ version;
    if (!state)
    {
        state = 1;
    }
    for (std::size_t i = 0; i < bytes.size(); i += 8)
    {
        auto value = random(state);
        for (unsigned b = 0; b < 8; ++b)
        {
            bytes[i + b] = static_cast<std::uint8_t>(value >> (8 * b));
        }
    }
    return bytes;
}

std::uint64_t rss_kib()
{
    std::ifstream input("/proc/self/statm");
    std::uint64_t size = 0;
    std::uint64_t resident = 0;
    require(static_cast<bool>(input >> size >> resident), errc::io, "cannot read resident memory");
    return resident * static_cast<std::uint64_t>(sysconf(_SC_PAGESIZE)) / 1024;
}

double percentile(std::vector<double> samples, double fraction)
{
    if (samples.empty())
    {
        return 0;
    }
    std::sort(samples.begin(), samples.end());
    return samples[static_cast<std::size_t>(fraction * (samples.size() - 1))];
}

struct work_counters
{
    std::uint64_t writes = 0, reads = 0, deferrals = 0, copies = 0, reclaimed = 0, scanned = 0;
};

struct measurement_window
{
    std::uint64_t operations, reclaimed;
    double seconds;
};
} // namespace

int main(int argc, char** argv)
{
    try
    {
        require(argc == 6, errc::invalid, "usage: ROOT mirror|raid5|raid6 CACHE_SLOTS MIN_WARMUP MEASURED_OPERATIONS");
        const std::filesystem::path root = argv[1];
        const std::string layout = argv[2];
        require(
            std::filesystem::is_directory(root) && std::filesystem::is_empty(root),
            errc::invalid,
            "benchmark requires a fresh empty directory"
        );
        raid_config config;
        if (layout == "mirror")
        {
            config = {raid_layout::mirror, 2};
        }
        else if (layout == "raid5")
        {
            config = {raid_layout::raid5, 3};
        }
        else if (layout == "raid6")
        {
            config = {raid_layout::raid6, 4};
        }
        else
        {
            throw error(errc::invalid, "unknown benchmark layout");
        }
        auto slots = number(argv[3]);
        auto minimum = number(argv[4]);
        auto operations = number(argv[5]);
        require(
            slots <= 1024 && minimum >= 100 && minimum <= 20000 && operations >= 100 && operations <= 100000,
            errc::bounds,
            "benchmark workload outside bounded profile"
        );
        const std::uint64_t blocks = layout == "mirror" ? 320 : 640;
        std::vector<std::string> paths;
        zoned_file_set members;
        for (std::uint32_t i = 0; i < config.members; ++i)
        {
            auto path = (root / ("member-" + std::to_string(i))).string();
            paths.push_back(path);
            auto device = file_zoned_device::create(path, {512, 2048, 2048, 0, 0}, 6, 64_MiB);
            members.metadata.push_back(device->metadata());
            members.data.push_back(std::move(device));
        }
        auto array = std::make_shared<stripe_array>(
            checkpoint_store::create(members.metadata, config, "steady-file"),
            members.data,
            5,
            4096
        );
        array->create_volume("block", 5);
        auto block = std::make_unique<block_volume>(array, "block", blocks);
        std::shared_ptr<record_cache> cache;
        if (slots)
        {
            cache = record_cache::create_empty(
                file_device::create((root / "cache").string(), record_cache::media_size(slots)),
                slots
            );
            block->set_cache(cache);
        }
        std::vector<std::uint64_t> oracle(blocks);
        std::uint64_t version = 0;
        std::uint64_t state = 0x7428d1c093a6b5efULL;
        work_counters warm;
        work_counters measured;
        auto write = [&](std::uint64_t lba, work_counters& work)
        {
            auto value = ++version;
            auto bytes = payload(lba, value);
            unsigned attempts = 0;
            while (!block->try_write(lba, bytes))
            {
                ++work.deferrals;
                auto step = block->step_gc(256, 1);
                work.copies += step.copied;
                work.scanned += step.scanned;
                work.reclaimed += step.reclaimed;
                require(
                    step.scanned <= 256 && step.copied <= 1 && ++attempts < 100000,
                    errc::resource,
                    "GC budget or progress failure"
                );
            }
            oracle[lba] = value;
            ++work.writes;
        };
        for (std::uint64_t lba = 0; lba < blocks; ++lba)
        {
            write(lba, warm);
        }
        auto operation = [&](std::uint64_t i, work_counters& work)
        {
            auto lba = random(state) % blocks;
            if (i % 4)
            {
                write(lba, work);
                return true;
            }
            require(
                block->read(lba, 1) == payload(lba, oracle[lba]),
                errc::corrupt,
                "steady-state read differs from oracle"
            );
            ++work.reads;
            return false;
        };
        std::uint64_t warmup = 0;
        while (warmup < minimum || warm.reclaimed < 4 || (cache && cache->stats().writes < slots * 4))
        {
            require(warmup < 100000, errc::resource, "warmup failed to reach sustained reclamation");
            operation(warmup++, warm);
        }
        block->flush();
        std::vector<double> writes(operations - (operations + 3) / 4);
        std::vector<double> reads((operations + 3) / 4);
        std::vector<measurement_window> windows;
        windows.reserve((operations + 499) / 500);
        std::size_t write_at = 0;
        std::size_t read_at = 0;
        auto rss_start = rss_kib();
        auto rss_max = rss_start;
        auto start = monotonic_clock::now();
        auto window_start = start;
        std::uint64_t window_at = 0;
        std::uint64_t window_reclaimed = 0;
        for (std::uint64_t i = 0; i < operations; ++i)
        {
            auto begin = monotonic_clock::now();
            bool wrote = operation(i, measured);
            auto us = std::chrono::duration<double, std::micro>(monotonic_clock::now() - begin).count();
            if (wrote)
            {
                writes[write_at++] = us;
            }
            else
            {
                reads[read_at++] = us;
            }
            if (i % 256 == 0)
            {
                rss_max = std::max(rss_max, rss_kib());
            }
            if ((i + 1) % 500 == 0 || i + 1 == operations)
            {
                auto now = monotonic_clock::now();
                windows.push_back(
                    {i + 1 - window_at,
                     measured.reclaimed - window_reclaimed,
                     std::chrono::duration<double>(now - window_start).count()}
                );
                window_start = now;
                window_at = i + 1;
                window_reclaimed = measured.reclaimed;
            }
        }
        block->flush();
        auto seconds = std::chrono::duration<double>(monotonic_clock::now() - start).count();
        rss_max = std::max(rss_max, rss_kib());
        require(measured.reclaimed > 0, errc::resource, "measurement did not include reclamation");
        auto map = require_value(block->map_stats(), errc::invalid, "translation has no paged map");
        auto checksums = require_value(array->checksum_stats(), errc::invalid, "array has no checksum table");
        require(
            map.cached_pages <= 64 && checksums.cached_pages <= 64,
            errc::resource,
            "index cache exceeded configured bounds"
        );
        auto cache_stats = cache ? cache->stats() : record_cache::statistics{};
        // Verification is outside timing. Drop the optional cache, then close
        // every adapter before reassembly from member files alone.
        block->set_cache({});
        cache.reset();
        for (std::uint64_t lba = 0; lba < blocks; ++lba)
        {
            require(block->read(lba, 1) == payload(lba, oracle[lba]), errc::corrupt, "post-run HDD oracle mismatch");
        }
        block->scrub();
        block.reset();
        array.reset();
        members = {};
        members = open_zoned_files(paths);
        array = std::make_shared<stripe_array>(checkpoint_store::assemble(members.metadata, false), members.data);
        block = std::make_unique<block_volume>(array, "block");
        require(
            block->recovery_stats().records_read == 0,
            errc::corrupt,
            "clean measured workload required historical replay"
        );
        for (std::uint64_t lba = 0; lba < blocks; ++lba)
        {
            require(block->read(lba, 1) == payload(lba, oracle[lba]), errc::corrupt, "HDD-only reopen oracle mismatch");
        }
        rusage usage{};
        require(getrusage(RUSAGE_SELF, &usage) == 0, errc::io, "cannot read process usage");
        std::cout << R"({"backend":"regular-file","layout":")" << layout << R"(","members":)" << config.members
                  << R"(,"block_format":3,"native_paged_checksums":true,"logical_blocks":)" << blocks
                  << ",\"logical_occupancy\":1.0,\"physical_zone_bytes\":1048576,\"physical_zones_per_member\":6,"
                     "\"metadata_bytes_per_member\":67108864,\"stripe_unit_bytes\":4096,\"cache_slots\":"
                  << slots << ",\"warmup_operations\":" << warmup << ",\"warmup_reclaimed\":" << warm.reclaimed
                  << ",\"operations\":" << operations << ",\"seconds\":" << seconds
                  << ",\"iops\":" << static_cast<double>(operations) / seconds << ",\"writes\":" << measured.writes
                  << ",\"reads\":" << measured.reads << ",\"gc_deferrals\":" << measured.deferrals
                  << ",\"gc_copies\":" << measured.copies << ",\"gc_reclaimed\":" << measured.reclaimed
                  << ",\"gc_scanned\":" << measured.scanned << ",\"write_p50_us\":" << percentile(writes, .50)
                  << ",\"write_p99_us\":" << percentile(writes, .99)
                  << ",\"write_max_us\":" << *std::max_element(writes.begin(), writes.end())
                  << ",\"read_p50_us\":" << percentile(reads, .50) << ",\"read_p99_us\":" << percentile(reads, .99)
                  << ",\"rss_start_kib\":" << rss_start << ",\"rss_sampled_max_kib\":" << rss_max
                  << ",\"process_peak_rss_kib\":" << usage.ru_maxrss << ",\"map_cached_pages\":" << map.cached_pages
                  << ",\"checksum_cached_pages\":" << checksums.cached_pages
                  << ",\"cache_hits\":" << (slots ? cache_stats.hits : 0)
                  << ",\"cache_writes\":" << (slots ? cache_stats.writes : 0)
                  << R"(,"hdd_only_restart_verified":true,"windows":[)";
        for (std::size_t i = 0; i < windows.size(); ++i)
        {
            if (i)
            {
                std::cout << ',';
            }
            std::cout << "{\"operations\":" << windows[i].operations << ",\"seconds\":" << windows[i].seconds
                      << ",\"gc_reclaimed\":" << windows[i].reclaimed << '}';
        }
        std::cout << "]}\n";
    }
    catch (const std::exception& e)
    {
        std::cerr << "steady benchmark: " << e.what() << '\n';
        return 1;
    }
}
