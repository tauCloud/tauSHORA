// Installed layout only. No log hits, GC, metadata I/O or host time.
#include "../src/array/scan_plan.hpp"
#include "../tests/support/read_timing.hpp"
#include "log-timing.hpp"

#include <iomanip>
#include <iostream>
#include <random>
#include <set>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
constexpr auto page = 4_KiB, unit = 64_KiB, size = 32_GiB, pages = size / page;

struct placement
{
    std::uint32_t position, pack;
};

struct shard
{
    std::uint64_t primary, at;
    auto operator<=>(const shard&) const = default;
};

void compare(const std::vector<placement>& file, unsigned width, unsigned draws, unsigned groups, unsigned mib)
{
    const auto window = mib * 1_MiB / page;
    const auto count = pages / window;
    timing_model fixed(4, log_member(false));
    timing_model forward(4, scan_disk(250_MiB));
    std::size_t touched = 0;
    std::size_t least = groups;
    std::size_t most = 0;
    std::size_t peak = 0;
    for (std::size_t start = 0; start < pages; start += window)
    {
        std::vector<shard> reads;
        std::set<unsigned> packs;
        for (auto i = start; i < start + window; ++i)
        {
            const auto [pos, pack] = file[i];
            if (pack)
            {
                packs.insert(pack);
            }
            const auto index = pos / (unit / page);
            reads.push_back({index % 2, index / 2 * unit});
        }
        least = std::min(least, packs.size());
        most = std::max(most, packs.size());
        touched += packs.size();
        std::ranges::sort(reads);
        reads.erase(std::unique(reads.begin(), reads.end()), reads.end());
        peak = std::max(peak, reads.size() * unit);
        const auto lanes = detail::scan_plan(reads, 2, unit);
        for (std::size_t i = 0;; ++i)
        {
            bool any = false;
            for (unsigned m = 0; m < 4; ++m)
            {
                if (i < lanes[m].size())
                {
                    const auto [first, n] = lanes[m][i];
                    for (auto* model : {&fixed, &forward})
                    {
                        model->issue(
                            m,
                            timing_model::command::read,
                            timing_model::region::data,
                            reads[first].at,
                            n * unit
                        );
                    }
                    any = true;
                }
            }
            if (!any)
            {
                break;
            }
            fixed.sync();
            forward.sync();
        }
    }
    const auto total = fixed.totals();
    const auto rate = [](std::uint64_t ns)
    { return static_cast<double>(size) / 1_MiB * 1e9 / static_cast<double>(ns); };
    std::cout << draws << ',' << width << ',' << groups << ',' << mib << ',' << least << ','
              << static_cast<double>(touched) / count << ',' << most << ','
              << static_cast<double>(total.other_seeks) / count << ','
              << static_cast<double>(total.read_bytes) / count / 1_MiB << ',' << static_cast<double>(peak) / 1_MiB
              << ',' << 4 * rate(total.busy_ns) << ',' << rate(fixed.sync()) << ',' << rate(forward.sync()) << '\n';
}

void run(unsigned draws, unsigned width)
{
    std::vector<placement> file(pages);
    for (unsigned i = 0; i < pages; ++i)
    {
        file[i] = {i, 0};
    }
    std::mt19937 rng(620); // NOLINT(bugprone-random-generator-seed) Same page choices at each width.
    unsigned groups = 0;
    unsigned next = pages;
    for (unsigned i = 0; i < draws; i += width)
    {
        std::vector<unsigned> batch(std::min(width, draws - i));
        std::ranges::generate(batch, [&] { return rng() % pages; });
        std::ranges::sort(batch);
        batch.erase(std::unique(batch.begin(), batch.end()), batch.end());
        ++groups;
        for (auto pos : batch)
        {
            file[pos] = {next++, groups};
        }
    }
    std::cerr << draws << " draws, " << std::ranges::count_if(file, [](auto p) { return p.pack != 0; }) << " distinct, "
              << next - pages << " installed\n";
    for (auto mib : {8, 32, 64, 128, 256})
    {
        compare(file, width, draws, groups, mib);
    }
}
} // namespace

int main()
{
    std::cout << std::fixed << std::setprecision(2)
              << "draws,width,packs,MiB,min,mean,max,seeks,read_MiB,peak_MiB,ideal,fixed,forward\n";
    for (auto width : {16384, 4096, 2560})
    {
        run(3600000, width);
    }
}
