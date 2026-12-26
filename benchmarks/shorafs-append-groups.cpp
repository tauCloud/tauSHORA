// Compare logical member requests with identical input and cold HDD
// readback. The timing model serializes each host call, including sync.
#include <tau/shora/device/timed_device.hpp>
#include <tau/shora/fs/shora_fs.hpp>
#include "v9-scratch.hpp"

#include <algorithm>
#include <iomanip>
#include <iostream>
#include <numeric>

using namespace tau::shora;
using namespace tau::shora::test;

namespace
{
constexpr auto volume = "files";
constexpr unsigned count = 129;

void mark(byte_buffer& bytes, unsigned i)
{
    std::fill_n(bytes.begin(), 4_KiB, static_cast<std::uint8_t>(1 + i));
}

void probe(raid_layout layout, bool staged, std::size_t window, bool swaps, std::optional<bool> deferred = {})
{
    const raid_config config{layout, 4};
    v9_rig rig(config, 44);
    auto model = std::make_shared<timing_model>(4);
    for (unsigned i = 0; i < 4; ++i)
    {
        auto member = make_timed_member(model, i, rig.metadata.devices.at(i), rig.devices.at(i));
        rig.metadata.devices[i] = member.metadata;
        rig.devices[i] = member.data;
    }
    array_options options;
    if (staged)
    {
        options.stripe_stage = std::make_shared<v9_scratch>("stripe", 512_MiB);
    }
    auto a = rig.create(40, 64_KiB, options);
    a->create_volume(volume, 40);
    shora_fs fs(*a, volume, shora_fs::mode::format, 131072, 3);
    fs.configure_split_cache(64_MiB);
    fs.enable_append_batching(true, window, deferred.value_or(false));
    if (staged)
    {
        fs.enable_staging(std::make_shared<v9_scratch>("file", 512_MiB));
    }
    const auto ino = fs.create("large").ino;
    fs.sync();

    std::array<unsigned, count> order{};
    std::iota(order.begin(), order.end(), 0U);
    if (swaps)
    {
        // One neighboring pair out of order per sixteen requests.
        for (unsigned i = 7; i + 1 < count; i += 16)
        {
            std::swap(order[i], order[i + 1]);
        }
    }
    byte_buffer data(1_MiB);
    std::vector<std::uint64_t> calls;
    const auto start = model->sync();
    const auto before = model->totals();
    for (const auto i : order)
    {
        mark(data, i);
        const auto first = model->sync();
        fs.write(ino, i * 1_MiB, data);
        calls.push_back(model->sync() - first);
    }
    const auto last = model->sync();
    fs.sync();
    const auto end = model->sync();
    const auto delta = model->totals() - before;
    const auto work = fs.work_counters();
    const auto stage = fs.staging_stats();
    const auto stats = a->concurrency_stats();
    check(!stage.staged && !stage.dirty && !stats.stripe_stage_used_bytes, "unexpected dirty group");
    check(!staged || stage.bypass == count * 1_MiB, "large requests must bypass file staging");
    check(swaps || (window ? work.append_bytes == count * 1_MiB : work.append_bytes == 0), "ordered append accounting");
    auto cut = rig.fork(power_cut_policy::drop_all);
    auto array = cut.open(false);
    shora_fs cold(*array, volume, shora_fs::mode::check);
    for (unsigned i = 0; i < count; ++i)
    {
        mark(data, i);
        check(cold.read(ino, i * 1_MiB, 1_MiB) == data, "cold readback failed");
    }
    std::ranges::sort(calls);
    constexpr auto p99 = (count * 99 + 99) / 100 - 1;
    const auto ms = [](std::uint64_t ns) { return static_cast<double>(ns) / 1e6; };
    if (deferred)
    {
        std::cout << *deferred << ',' << delta.zone_commands << ',';
    }
    std::cout << config.name() << ',' << staged << ',' << swaps << ',' << window / 1_MiB << ',' << count << ','
              << work.append_batches << ',' << work.append_bytes << ',' << work.overwrite_batches << ',' << stage.staged
              << ',' << stage.bypass << ',' << stats.stripe_staged_bytes << ',' << delta.commands << ','
              << delta.data_writes << ',' << delta.data_write_bytes << ',' << delta.metadata_writes << ','
              << delta.fua_writes << ',' << delta.flushes << ',' << delta.drive_zone_reports << ',' << ms(end - start)
              << ',' << ms(calls[p99]) << ',' << ms(calls.back()) << ',' << ms(end - last) << '\n'
              << std::flush;
}
} // namespace

int main(int argc, const char* const argv[])
try
{
    const bool compare = argc == 2 && std::string_view(argv[1]) == "--band-close";
    require(argc == 1 || compare, errc::invalid, "expected [--band-close]");
    if (compare)
    {
        std::cout << "deferred,zone_commands,";
    }
    std::cout << std::fixed << std::setprecision(3)
              << "layout,staged,swaps,window_MiB,MiB,append_batches,append_bytes,overwrite_batches,staged_bytes,bypass_"
                 "bytes,stripe_staged_bytes,commands,data_writes,data_bytes,metadata_writes,fua,flushes,reports,model_"
                 "ms,write_p99_ms,write_max_ms,sync_ms\n";
    for (const auto kind : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        for (bool staged : {false, true})
        {
            if (compare)
            {
                for (bool deferred : {false, true})
                {
                    probe(kind, staged, 0, false, deferred);
                }
                continue;
            }
            for (bool swaps : {false, true})
            {
                for (const auto window : {0_MiB, 2_MiB, 3_MiB, 4_MiB, 5_MiB, 6_MiB, 7_MiB, 8_MiB})
                {
                    probe(kind, staged, window, swaps);
                }
            }
        }
    }
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
