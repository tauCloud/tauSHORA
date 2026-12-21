// Disposable QEMU guest only. Create four memory-backed null_blk members with
// explicit command latency. No existing device names are accepted.
#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/device/linux_zoned.hpp>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>

#include <unistd.h>

namespace
{
using namespace tau::shora;
namespace fs = std::filesystem;

std::string read_value(const fs::path& path)
{
    std::string result;
    std::ifstream(path) >> result;
    return result;
}

void set(const fs::path& path, unsigned value)
{
    std::ofstream file(path);
    file << value;
    file.close();
    require(file.good(), errc::io, "null_blk setup failed");
}

struct scratch
{
    std::vector<fs::path> owned;
    std::vector<std::string> members;

    void add()
    {
        auto config = fs::path("/sys/kernel/config/nullb") / ("shora-cp-" + std::to_string(owned.size()));
        require(fs::create_directory(config), errc::io, "scratch name occupied");
        owned.push_back(config);
        set(config / "memory_backed", 1);
        set(config / "blocksize", 4096);
        set(config / "size", 80);
        set(config / "zoned", 1);
        set(config / "zone_size", 8);
        set(config / "zone_nr_conv", 4);
        set(config / "irqmode", 2);
        set(config / "completion_nsec", 4000000);
        set(config / "power", 1);
        require(
            read_value(config / "memory_backed") == "1" && read_value(config / "completion_nsec") == "4000000",
            errc::io,
            "unexpected null_blk settings"
        );
        const auto path = "/dev/" + config.filename().string();
        const auto numbered = "/dev/nullb" + read_value(config / "index");
        for (int n = 0; n < 100; ++n)
        {
            for (const auto& name : {path, numbered})
            {
                if (fs::is_block_file(name))
                {
                    members.push_back(name);
                    return;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        throw std::runtime_error("scratch device missing");
    }

    ~scratch()
    {
        for (const auto& path : owned)
        {
            std::ofstream(path / "power") << 0;
            std::error_code ec;
            fs::remove(path, ec);
        }
    }
};
} // namespace

int main(int argc, char** argv)
try
{
    require(
        geteuid() == 0 && fs::exists("/etc/taushora-disposable-vm")
            && read_value("/sys/class/dmi/id/sys_vendor") == "QEMU",
        errc::unsupported,
        "requires disposable QEMU"
    );
    scratch disks;
    constexpr unsigned leaves = 768;
    std::vector<paged_index::index_payload> expected(leaves);
    {
        std::vector<std::shared_ptr<storage_device>> metadata;
        std::vector<std::shared_ptr<zoned_device>> data;
        for (unsigned i = 0; i < 4; ++i)
        {
            disks.add();
            auto d = linux_zoned_device::create_empty(disks.members.back());
            metadata.push_back(d->metadata());
            data.push_back(d);
        }
        auto engine = std::make_shared<io::engine>();
        array_options options;
        options.io = engine;
        const bool paced = argc == 2 && std::string_view(argv[1]) == "--paced";
        require(paced || argc == 1, errc::invalid, "usage: fragmented-checkpoint [--paced]");
        options.checkpoint_run_target = paced ? 64 : 0;
        options.commit_interval = std::chrono::hours(1);
        unsigned early = 0;
        stripe_array array(
            checkpoint_store::create(metadata, {raid_layout::raid10, 4}, "test"),
            data,
            5,
            64_KiB,
            false,
            options
        );
        array.create_volume("v", 1);
        auto lease = array.acquire_volume("v");
        array.create_index("v", "sparse", leaves * 64, 1280, lease);
        array.set_index_cache_pages("sparse", 1280);
        for (unsigned round = 0; round < 4; ++round)
        {
            std::vector<paged_index::index_change> changes;
            for (unsigned i = 0; i < leaves; ++i)
            {
                if (!round || (i + round) % 2 == 0)
                {
                    expected[i].fill(round + 1);
                    changes.push_back({i * 64, expected[i]});
                }
            }
            for (auto left = std::span(changes); !left.empty();)
            {
                auto n = std::min<std::size_t>(32, left.size());
                array.index_apply("v", "sparse", left.first(n), {}, lease);
                left = left.subspan(n);
                const auto before = array.concurrency_stats().full_checkpoints;
                array.tick();
                if (array.concurrency_stats().full_checkpoints != before)
                {
                    throw std::runtime_error("run target bypassed the commit timer");
                }
                // Exercise the run target below the normal half-free watermark.
                // Build the initial fragmented bitmap with full captures.
                if ((!round && changes.size() - left.size() <= 256)
                    || (round == 2 && changes.size() - left.size() <= 192))
                {
                    array.flush();
                }
                const auto after = array.concurrency_stats();
                if (before != after.full_checkpoints)
                {
                    require(paced && round >= 2, errc::invalid, "unexpected early publication");
                    ++early;
                    std::cout << "early runs=" << after.last_checkpoint_runs
                              << " checkpoint_ms=" << after.last_checkpoint_ns / 1e6 << std::endl;
                }
            }
            const auto start = std::chrono::steady_clock::now();
            array.checkpoint();
            const auto elapsed = std::chrono::steady_clock::now() - start;
            auto stats = array.concurrency_stats();
            std::cout << "round=" << round << " runs=" << stats.last_checkpoint_runs
                      << " checkpoint_ms=" << std::chrono::duration<double, std::milli>(elapsed).count()
                      << " ring_writes=" << engine->paths().ring_writes << std::endl;
        }
        const auto peak = array.concurrency_stats().max_checkpoint_runs;
        require(paced ? early && peak >= 64 && peak < 104 : peak >= 100, errc::invalid, "unexpected fragmentation");
    }
    auto members = open_zoned_members(disks.members, true);
    stripe_array recovered(checkpoint_store::assemble(members.metadata), members.data);
    for (unsigned i = 0; i < leaves; ++i)
    {
        require(recovered.index_get("sparse", 64 * i) == expected[i], errc::corrupt, "stale checkpoint entry");
    }
    recovered.scrub();
    std::cout << "PASS 768 leaves and scrub" << std::endl;
    return 0;
}
catch (const std::exception& e)
{
    std::cerr << e.what() << std::endl;
    return 1;
}
