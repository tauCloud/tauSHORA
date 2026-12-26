// Paired small-write traces on four simulated members. Host times include the
// simulator. Model times cover the HDDs alone. Byte counts are member commands.
#include <tau/shora/cache/direct_file.hpp>
#include <tau/shora/device/timed_device.hpp>
#include "../tests/support/fixtures.hpp"

#include <chrono>
#include <iomanip>

using namespace tau::shora;

namespace
{
using timer = std::chrono::steady_clock;
constexpr std::size_t page = 4_KiB;
constexpr unsigned requests = 2048;
constexpr unsigned zones = 2;

// A bounded flat device avoids a simulator write-cache list whose read cost
// grows with the number of earlier writes. No Optane service time is assumed.
class stage_device final : public storage_device
{
    std::string name_ = "simulated-stage";
    byte_buffer bytes_ = byte_buffer(1_MiB);

public:
    const std::string& identity() const override
    {
        return name_;
    }

    std::uint64_t size() const override
    {
        return bytes_.size();
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const override
    {
        require(offset <= size() && length <= size() - offset, errc::bounds, "stage read");
        auto data = std::span(bytes_).subspan(offset, length);
        return {data.begin(), data.end()};
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> data) override
    {
        require(offset <= size() && data.size() <= size() - offset, errc::bounds, "stage write");
        std::copy(data.begin(), data.end(), std::span(bytes_).subspan(offset).begin());
    }

    void flush() override
    {
    }
};

double p99(std::vector<double>& samples)
{
    std::sort(samples.begin(), samples.end());
    return samples.at((99 * samples.size() + 99) / 100 - 1);
}

void run(raid_config config, bool staged, unsigned interval, unsigned round, const std::filesystem::path& directory)
{
    test::native_rig rig(config, page);
    const auto model = std::make_shared<timing_model>(config.members);
    for (auto& image : rig.media)
    {
        image = std::make_shared<zoned_media_image>(
            image->data->identity,
            physical_geometry{page, 1024, 1024, 0, 0},
            zones + 2
        );
    }
    rig.restart();
    for (std::uint32_t i = 0; i < config.members; ++i)
    {
        auto member = make_timed_member(model, i, rig.metadata.devices[i], rig.devices[i]);
        rig.metadata.devices[i] = member.metadata;
        rig.devices[i] = member.data;
    }

    std::array<byte_buffer, zones> expected;
    for (unsigned i = 0; i < requests; ++i)
    {
        expected[i % zones].insert(expected[i % zones].end(), page, static_cast<std::uint8_t>(i % 251 + 1));
    }

    std::vector<double> writes;
    std::vector<double> flushes;
    std::vector<double> disk_flushes;
    writes.reserve(requests);
    flushes.reserve(requests / interval);
    disk_flushes.reserve(requests / interval);
    double seconds = 0;
    member_io_counters costs;
    stripe_concurrency_stats stats;
    {
        array_options options;
        if (staged && directory.empty())
        {
            options.stripe_stage = std::make_shared<stage_device>();
        }
        else if (staged)
        {
            const auto name = std::string(config.name()) + "-" + std::to_string(interval) + "-" + std::to_string(round);
            options.stripe_stage = direct_cache_file::create_scratch((directory / name).string(), 1_MiB);
        }
        stripe_array array(rig.metadata.create(), rig.devices, zones, 64_KiB, false, options);
        const auto before = model->totals();
        model->sync();
        const auto start = timer::now();
        for (unsigned i = 0; i < requests; ++i)
        {
            const auto zone = i % zones;
            const auto bytes = std::span(expected[zone]).subspan(i / zones * page, page);
            const auto begin = timer::now();
            array.append(zone, bytes);
            writes.push_back(std::chrono::duration<double, std::micro>(timer::now() - begin).count());
            const auto issued = model->sync();
            if ((i + 1) % interval == 0)
            {
                const auto sync_start = timer::now();
                array.flush();
                flushes.push_back(std::chrono::duration<double, std::micro>(timer::now() - sync_start).count());
                disk_flushes.push_back(static_cast<double>(model->sync() - issued) / 1e6);
            }
        }
        seconds = std::chrono::duration<double>(timer::now() - start).count();
        costs = model->totals() - before;
        stats = array.concurrency_stats();
        require(stats.stripe_stage_errors == 0 && stats.stripe_stage_corrupt == 0, errc::io, "stage degraded");
        require((stats.stripe_stage_writes > 0) == staged, errc::io, "unexpected stage usage");
    }

    // Drop the scratch, the array, and all volatile member writes. Check each
    // byte and the logical write pointers before publishing a sample.
    rig.restart();
    stripe_array recovered(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    const auto reports = recovered.report_zones();
    for (unsigned z = 0; z < zones; ++z)
    {
        const auto blocks = requests / zones;
        require(reports[z].wp - reports[z].start == blocks, errc::corrupt, "replay length");
        constexpr auto chunk = 1_MiB / page;
        for (unsigned offset = 0; offset < blocks; offset += chunk)
        {
            const auto bytes = recovered.read(reports[z].start + offset, chunk);
            require(
                std::ranges::equal(bytes, std::span(expected[z]).subspan(offset * page, chunk * page)),
                errc::corrupt,
                "replay data"
            );
        }
    }
    constexpr auto logical = requests * page;
    const double amplification = static_cast<double>(costs.metadata_write_bytes + costs.data_write_bytes) / logical;
    const std::string_view mode = !staged ? "ram" : directory.empty() ? "stage" : "direct";
    std::cout << config.name() << ',' << round << ',' << mode << ',' << interval << ',' << requests << ','
              << flushes.size() << ',' << logical << ',' << costs.data_write_bytes << ',' << costs.metadata_write_bytes
              << ',' << amplification << ',' << stats.stripe_stage_writes << ',' << stats.stripe_stage_reads << ','
              << static_cast<double>(logical) / 1_MiB / seconds << ',' << p99(writes) << ',' << p99(flushes) << ','
              << p99(disk_flushes) << '\n';
}
} // namespace

int main(int argc, char** argv)
try
{
    require(argc == 1 || argc == 2, errc::invalid, "usage: shora_raid_staging [NEW_DIRECTORY]");
    std::filesystem::path directory;
    require(!per_request_durability, errc::unsupported, "benchmark requires write-back mode");
    if (argc == 2)
    {
        directory = argv[1];
        require(std::filesystem::create_directory(directory), errc::invalid, "scratch directory exists");
    }
    std::cout << "layout,round,mode,sync_every,writes,syncs,logical_bytes,hdd_data_bytes,hdd_metadata_bytes,hdd_wa,"
                 "stage_writes,stage_reads,host_mib_s,host_write_p99_us,host_sync_p99_us,hdd_model_sync_p99_ms\n";
    std::cout << std::fixed << std::setprecision(4);
    for (unsigned round = 1; round <= 3; ++round)
    {
        for (auto layout : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
        {
            for (unsigned interval : {1U, 16U})
            {
                run({layout, 4}, round % 2 == 0, interval, round, directory);
                run({layout, 4}, round % 2 != 0, interval, round, directory);
            }
        }
    }
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
