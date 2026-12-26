// Compare physical member address gaps, not elapsed time or seek cost.
// Each issued read goes through the ordinary native sealed-shard verifier.
#include "../tests/support/v9.hpp"

#include <algorithm>
#include <array>
#include <iostream>
#include <numeric>
#include <random>
#include <string_view>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
constexpr auto unit = 64_KiB;
constexpr auto zone = 256_MiB;
constexpr auto per_zone = zone / unit;
constexpr auto sector = 4_KiB;
constexpr unsigned requests = 8192;

struct issue
{
    std::uint64_t count = 0, end = 0;
};

using counts = std::array<std::uint64_t, 4>;

counts data_reads(const v9_rig& rig)
{
    counts out{};
    for (std::size_t i = 0; i < out.size(); ++i)
    {
        out[i] = rig.simulated.at(i)->data.reads;
    }
    return out;
}

std::uint64_t metadata_reads(const v9_rig& rig)
{
    std::uint64_t total = 0;
    for (const auto& d : rig.metadata.simulated)
    {
        total += d->reads;
    }
    return total;
}

std::uint64_t location(std::string_view workload, unsigned i, std::uint64_t length, std::mt19937& rng)
{
    const auto sample = rng();
    if (workload == "ends")
    {
        const auto width = length / 32;
        return (i % 2 ? length - width : 0) + sample % width;
    }
    if (workload == "shift")
    {
        const auto width = length / 16;
        return (i / (requests / 4)) * (5 * width) + sample % width;
    }
    return sample % length;
}

void trace(v9_rig& rig, bool rotate, bool nearby, unsigned seed, std::string_view workload)
{
    array_options options;
    options.nearby_mirror_reads = nearby;
    options.readahead_streams = 0;
    options.index_cache_pages = 65536;
    auto a = rig.open(false, options);
    const auto config = rig.metadata.config;
    const auto k = config.data_members();
    auto bands = a->zone_bands();
    auto reports = a->report_zones();
    const auto meta = metadata_reads(rig);
    const auto before = a->read_stats();
    std::mt19937 rng(seed);
    std::array<issue, 4> heads{};
    std::vector<std::uint64_t> gaps;
    const bool raw = workload == "page";
    const byte_buffer expected(raw ? sector : unit);
    for (unsigned i = 0; i < requests; ++i)
    {
        // One aligned shard request, as for an intact Format 3 checkpoint
        // interval, or the first 4 KiB page via the partial-shard LRU.
        const auto id = location(workload, i, per_zone * k * bands.size(), rng);
        const auto stripe = id / k % per_zone;
        const auto z = id / k / per_zone;
        const auto member_unit = bands[z] * per_zone + stripe;
        const auto lba = reports[z].start + (id % (per_zone * k)) * (unit / sector);
        const auto start = data_reads(rig);
        require(
            a->read(lba, static_cast<std::uint32_t>(expected.size() / sector)) == expected,
            errc::corrupt,
            "data mismatch"
        );
        const auto after = data_reads(rig);
        unsigned issued = 0;
        for (std::size_t m = 0; m < heads.size(); ++m)
        {
            if (start[m] == after[m])
            {
                continue;
            }
            const auto lane = id % k;
            const auto mirror = config.layout == raid_layout::raid10 && m == lane + k;
            require(
                (mirror || m == (lane + (rotate ? stripe : 0)) % heads.size()) && after[m] == start[m] + 1,
                errc::corrupt,
                "wrong member"
            );
            auto& head = heads[m];
            if (head.count++)
            {
                gaps.push_back(member_unit < head.end ? head.end - member_unit : member_unit - head.end);
            }
            head.end = member_unit + 1;
            ++issued;
        }
        require(issued == 1 || (!issued && raw), errc::corrupt, "unexpected member count");
    }
    const auto after = a->read_stats();
    const auto reads = after.member_reads - before.member_reads;
    const auto hits = after.cache_hits - before.cache_hits;
    require(
        metadata_reads(rig) == meta && hits + reads == requests && !after.degraded && !gaps.empty(),
        errc::corrupt,
        "unexpected CMR, recovery or cache accounting"
    );
    std::ranges::sort(gaps);
    std::cout << config.name() << ',' << (rotate ? "rotate" : "fixed") << ',' << (nearby ? "nearby" : "default") << ','
              << bands.size() * k * zone / 1_MiB << ',' << workload << ',' << seed << ',' << requests << ',' << reads
              << ',' << hits;
    for (const auto& head : heads)
    {
        std::cout << ',' << head.count;
    }
    std::cout << ',' << gaps.size() << ',' << std::accumulate(gaps.begin(), gaps.end(), std::uint64_t{0}) << ','
              << gaps[(99 * gaps.size() - 1) / 100] << ',' << gaps.back() << '\n';
}

void run(raid_layout layout, bool rotate)
{
    const raid_config config{layout, 4};
    const bool mirrored = layout == raid_layout::raid10;
    const auto logical = mirrored ? 64U : 4U;
    v9_rig rig(config, logical + 1, 512_MiB);
    {
        array_options options;
        options.format_version = 9;
        stripe_array a(rig.metadata.create(), rig.devices, logical, unit, rotate, options);
        const byte_buffer zeros(1_MiB);
        for (unsigned z = 0; z < logical; ++z)
        {
            for (std::uint64_t at = 0; at < zone * config.data_members(); at += zeros.size())
            {
                a.append(z, zeros);
            }
        }
        a.close();
    }
    for (unsigned seed : {1709U, 29131U, 79193U})
    {
        trace(rig, rotate, false, seed, "uniform");
        if (mirrored)
        {
            trace(rig, false, true, seed, "uniform");
            for (const auto* w : {"ends", "shift", "page"})
            {
                trace(rig, false, false, seed, w);
                trace(rig, false, true, seed, w);
            }
        }
    }
}
} // namespace

int main()
{
    try
    {
        std::cout << std::unitbuf
                  << "layout,placement,policy,mib,trace,seed,requests,reads,hits,r0,r1,r2,r3,gaps,sum_units,p99_units,"
                     "max_units\n";
        run(raid_layout::raid10, false);
        run(raid_layout::raid5, false);
        run(raid_layout::raid5, true);
        run(raid_layout::raid6, false);
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
