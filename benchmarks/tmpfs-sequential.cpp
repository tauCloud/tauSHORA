// Native RAID0 sequential writes on tmpfs file members (RFC 0023 10.4, S1-12b acceptance: at least
// 1.6 GiB/s with thread queues). This measures the software path, not storage: tmpfs takes the bytes at
// memory speed, so the encoding, staging, queues and commits are what it times.
//
//   shora_tmpfs_sequential [DIRECTORY] [GIB] [DEPTH] [--write-through] [--minimum GIBPS]
//
// Creates four file members in DIRECTORY (default /dev/shm) with 256 MiB zones, a RAID0 array with one
// thread queue per member and a commit thread, and writes GIB GiB (default 4) of 1 MiB writes through a
// volume_view, DEPTH of them in flight (default 16), then one FLUSH. It then reads everything back in order,
// 1 MiB at a time on one thread (S1-15: parallel member reads and read-ahead), checking a byte of every 4 KiB,
// prints both throughputs and the staging and read counters, closes the array and removes the members. It fails
// when the throughput is below --minimum (default 1.6 GiB/s; 0 disables the check). --write-through turns
// staging off, for comparison.
#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/device/file_zoned.hpp>
#include <tau/shora/io/engine.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <string>
#include <string_view>

#include <unistd.h>

using namespace tau::shora;

namespace
{
constexpr std::uint32_t members = 4;
constexpr std::uint32_t sector = 4096;
constexpr std::uint64_t zone_bytes = 256_MiB;

// The byte at offset `i` of the request that writes MiB `mib`.
std::uint8_t pattern(std::uint64_t mib, std::size_t i)
{
    return static_cast<std::uint8_t>(mib * 31 + i * 7 + (i >> 12));
}
} // namespace

int main(int argc, char** argv)
{
    std::filesystem::path directory = "/dev/shm";
    std::uint64_t gib = 4;
    std::size_t depth = 16;
    bool staging = true;
    double minimum = 1.6;
    try
    {
        int position = 0;
        for (int i = 1; i < argc; ++i)
        {
            const std::string_view arg = argv[i];
            if (arg == "--write-through")
            {
                staging = false;
            }
            else if (arg == "--minimum" && i + 1 < argc)
            {
                minimum = std::strtod(argv[++i], nullptr);
            }
            else if (position == 0)
            {
                directory = argv[i];
                ++position;
            }
            else if (position == 1)
            {
                gib = std::strtoull(argv[i], nullptr, 10);
                ++position;
            }
            else
            {
                depth = std::strtoull(argv[i], nullptr, 10);
            }
        }
        require(gib >= 1 && gib <= 64 && depth >= 1 && depth <= 256, errc::invalid, "invalid benchmark arguments");
        const auto root = directory / ("tau-shora-tmpfs-" + std::to_string(::getpid()));
        std::filesystem::create_directories(root);

        // The members are removed whatever happens.
        const std::unique_ptr<const std::filesystem::path, void (*)(const std::filesystem::path*)> remove(
            &root,
            [](const std::filesystem::path* path)
            {
                std::error_code ignored;
                std::filesystem::remove_all(*path, ignored);
            }
        );

        // Enough zones for the run, one logical zone and one spare band beyond the volume.
        const auto volume_zones =
            static_cast<std::uint32_t>((gib * 1_GiB + zone_bytes * members - 1) / (zone_bytes * members));
        const physical_geometry geometry{sector, zone_bytes / sector, zone_bytes / sector, 0, 0};
        std::vector<std::shared_ptr<storage_device>> metadata;
        std::vector<std::shared_ptr<zoned_device>> data;
        for (std::uint32_t i = 0; i < members; ++i)
        {
            auto member = file_zoned_device::create(
                (root / ("member-" + std::to_string(i))).string(),
                geometry,
                volume_zones + 2,
                64_MiB
            );
            metadata.push_back(member->metadata());
            data.push_back(member);
        }
        array_options options;
        options.io = std::make_shared<io::engine>(io::backend::threads);
        options.threads = 1;
        options.staging = staging;
        stripe_array array(
            checkpoint_store::create(metadata, {raid_layout::stripe, members}, "tmpfs-sequential"),
            data,
            volume_zones + 1,
            64_KiB,
            false,
            options
        );
        array.create_volume("seq", volume_zones);
        const auto zone = array.report_volume_zone("seq", 0);
        const auto blocks = 1_MiB / array.block_size();
        const auto total = gib * 1024; // MiB
        std::vector<byte_buffer> payloads(depth);

        struct slot
        {
            volume_request request;
            std::size_t payload = 0;
        };

        std::deque<slot> flight;
        auto view = array.open_view("seq");
        auto retire = [&]
        {
            while (!flight.front().request.completed)
            {
                view->poll(true);
            }
            require(static_cast<bool>(flight.front().request.result), errc::io, "a benchmark write failed");
            flight.pop_front();
        };
        const auto begin = std::chrono::steady_clock::now();
        for (std::uint64_t mib = 0; mib < total; ++mib)
        {
            if (flight.size() == depth)
            {
                retire();
            }
            // Each payload buffer is reused once its request completed.
            auto& bytes = payloads[mib % depth];
            bytes.resize(1_MiB);
            for (std::size_t i = 0; i < bytes.size(); i += 4096)
            {
                bytes[i] = pattern(mib, i);
            }
            const auto index = mib * blocks / zone.capacity;
            auto& s = flight.emplace_back();
            s.request.op = volume_op::write;
            s.request.lba = index * zone.length + mib * blocks % zone.capacity;
            s.request.data = bytes;
            view->submit(s.request);
        }
        while (!flight.empty())
        {
            retire();
        }
        volume_request flush;
        flush.op = volume_op::flush;
        require(static_cast<bool>(view->run(flush)), errc::io, "the FLUSH failed");
        const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
        view.reset();
        // Everything reads back in order.
        const auto read_begin = std::chrono::steady_clock::now();
        for (std::uint64_t mib = 0; mib < total; ++mib)
        {
            const auto index = mib * blocks / zone.capacity;
            const auto bytes = array.read_volume(
                "seq",
                index * zone.length + mib * blocks % zone.capacity,
                static_cast<std::uint32_t>(blocks)
            );
            for (std::size_t i = 0; i < bytes.size(); i += 4096)
            {
                require(bytes[i] == pattern(mib, i), errc::corrupt, "a read back differs");
            }
        }
        const auto read_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - read_begin).count();
        const auto stats = array.concurrency_stats();
        const auto reads = array.read_stats();
        array.close();
        const auto gibps = static_cast<double>(total) / 1024.0 / seconds;
        std::printf(
            "tmpfs RAID0x%u %s: %llu MiB in %.3f s = %.2f GiB/s; %llu staged, %llu batches, %llu forced, %llu "
            "timed, at most %llu member writes per member in flight\n",
            members,
            staging ? "staging" : "write-through",
            static_cast<unsigned long long>(total),
            seconds,
            gibps,
            static_cast<unsigned long long>(stats.staged),
            static_cast<unsigned long long>(stats.batches),
            static_cast<unsigned long long>(stats.forced),
            static_cast<unsigned long long>(stats.timed),
            static_cast<unsigned long long>(stats.peak_member_writes)
        );
        std::printf(
            "tmpfs RAID0x%u sequential read: %llu MiB in %.3f s = %.2f GiB/s; %llu member reads, %llu cache hits, "
            "%llu shards read ahead\n",
            members,
            static_cast<unsigned long long>(total),
            read_seconds,
            static_cast<double>(total) / 1024.0 / read_seconds,
            static_cast<unsigned long long>(reads.member_reads),
            static_cast<unsigned long long>(reads.cache_hits),
            static_cast<unsigned long long>(reads.prefetched)
        );
        if (minimum > 0 && gibps < minimum)
        {
            std::fprintf(stderr, "FAIL: %.2f GiB/s is below %.2f GiB/s\n", gibps, minimum);
            return 2;
        }
        return 0;
    }
    catch (const std::exception& e)
    {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
