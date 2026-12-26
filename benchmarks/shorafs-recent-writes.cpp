// Independent first reads, a previously read control file, then recent writes.
// All probes make ordinary verified file reads. No device timing model.
#include <tau/shora/cache/record_cache.hpp>
#include "v9-writeback.hpp"

#include <algorithm>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <random>
#include <string_view>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using namespace tau::shora::test::writeback;
using timer = std::chrono::steady_clock;

v9_rig initial(bool smoke)
{
    const auto mib = smoke ? 512U : 32768U;
    const auto count = smoke ? 256U : 4096U;
    v9_rig rig({raid_layout::raid10, 4}, 160);
    auto a = rig.create(156);
    a->create_volume(volume, 156);
    shora_fs fs(*a, volume, shora_fs::mode::format, smoke ? 4096 : 131072, 3);
    fs.enable_append_batching(true);
    a->set_index_cache_pages(index_id, 65536);
    a->set_index_cache_pages("native/checksums", 8192);
    const auto ino = fs.create("large").ino;
    const auto ctrl = fs.create("control").ino;
    const byte_buffer zero(1_MiB);
    for (unsigned i = 0; i < mib; ++i)
    {
        fs.write(ino, i * 1_MiB, zero);
    }
    for (std::uint64_t at = 0; at < 4 * page * count; at += 1_MiB)
    {
        fs.write(ctrl, at, zero);
    }
    fs.sync();
    return rig.fork(power_cut_policy::drop_all);
}

void run(const v9_rig& source, bool smoke, bool enabled, unsigned trial)
{
    const auto mib = smoke ? 512U : 32768U;
    const auto pages = mib * (1_MiB / page);
    const auto count = smoke ? 256U : 4096U;
    const auto ram = smoke ? 128_KiB : 16_MiB;
    const auto slots = (smoke ? 96_MiB : 6144_MiB) / record_cache::slot_size - 1;
    v9_rig rig(source);
    array_options options;
    options.stripe_stage = std::make_shared<v9_scratch>("raid", 512_MiB);
    options.index_cache_pages = 65536;
    options.index_cache_id = index_id;
    auto a = rig.open(true, options);
    shora_fs fs(*a, volume, shora_fs::mode::mount);
    fs.configure_split_cache(64_MiB);
    auto tier =
        record_cache::create_empty(std::make_shared<v9_scratch>("clean", record_cache::media_size(slots)), slots);
    tier->enable_random_fills();
    fs.configure_cache(ram, true, tier, enabled);
    fs.enable_append_batching(true);
    a->set_index_cache_pages(index_id, 65536);
    a->set_index_cache_pages("native/checksums", 8192);
    fs.enable_staging(std::make_shared<v9_scratch>("file", 512_MiB));
    const auto ino = require_value(fs.lookup("large"), errc::corrupt, "missing large baseline").ino;
    const auto ctrl = require_value(fs.lookup("control"), errc::corrupt, "missing control baseline").ino;
    const auto phase = [&](const char* name, unsigned batch, unsigned calls, bool barrier, auto action)
    {
        const auto cold = fs.tier_stats();
        const sample before(fs, *a, rig);
        const auto start = timer::now();
        for (unsigned i = 0; i < calls; ++i)
        {
            action(i);
        }
        const auto sync = timer::now();
        if (barrier)
        {
            fs.sync();
        }
        const auto end = timer::now();
        const auto warm = fs.tier_stats();
        const sample after(fs, *a, rig);
        check(!after.stage.dirty && !after.stage.failures && !warm.errors && !warm.corrupt, "cache control failure");
        std::cout << mib << ',' << trial << ',' << enabled << ',' << name << ',' << batch << ',' << calls << ','
                  << std::chrono::duration<double, std::milli>(sync - start).count() << ','
                  << std::chrono::duration<double, std::milli>(end - sync).count() << ','
                  << warm.eligible - cold.eligible << ',' << warm.eligible_hits - cold.eligible_hits << ','
                  << warm.writes - cold.writes << ',' << (warm.writes - cold.writes) * record_cache::slot_size << ','
                  << after.reads - before.reads << ',' << after.bytes - before.bytes << ','
                  << after.writes - before.writes << ',' << after.meta_reads - before.meta_reads << ','
                  << after.meta_bytes - before.meta_bytes << ',' << after.meta_writes - before.meta_writes << ','
                  << after.stage.packed_runs - before.stage.packed_runs << '\n'
                  << std::flush;
    };
    byte_buffer expected(page);
    const auto control = [&](unsigned i) { check(fs.read(ctrl, 2 * page * i, page) == expected, "control data"); };
    phase("control_initial", 0, 2 * count, false, control);
    // A different deterministic stream for writes, random probes and the replay order.
    std::mt19937 generator(1463); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
    std::map<std::uint64_t, std::uint32_t> stamps;
    byte_buffer update(page);
    for (unsigned batch = 0; batch < 4; ++batch)
    {
        phase(
            "write",
            batch,
            count,
            true,
            [&](unsigned i)
            {
                const auto pos = generator() % pages;
                const auto serial = batch * count + i + 1;
                stamps[pos] = serial;
                stamp(update, serial);
                fs.write(ino, pos * page, update);
            }
        );
    }
    phase("control_after", 0, 2 * count, false, control);
    auto read = [&](std::uint64_t pos)
    {
        if (auto it = stamps.find(pos); it != stamps.end())
        {
            stamp(expected, it->second);
        }
        else
        {
            std::ranges::fill(expected, 0);
        }
        check(fs.read(ino, pos * page, page) == expected, "verified read mismatch");
    };
    std::mt19937 probes(93467); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
    phase("uniform", 0, 2 * count, false, [&](unsigned) { read(probes() % pages); });
    std::vector<std::uint64_t> recent;
    recent.reserve(stamps.size());
    for (const auto& entry : stamps)
    {
        recent.push_back(entry.first);
    }
    std::mt19937 order(8182); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
    std::shuffle(recent.begin(), recent.end(), order);
    phase("recent", 0, static_cast<unsigned>(recent.size()), false, [&](unsigned i) { read(recent[i]); });
    auto cut = rig.fork(power_cut_policy::drop_all);
    array_options verified;
    verified.index_cache_pages = 65536;
    verified.index_cache_id = index_id;
    auto cold = cut.open(false, verified);
    shora_fs check_fs(*cold, volume, shora_fs::mode::check);
    check_fs.configure_cache(0);
    for (const auto& [pos, serial] : stamps)
    {
        stamp(expected, serial);
        check(check_fs.read(ino, pos * page, page) == expected, "cold cut read");
    }
}
} // namespace

int main(int argc, char** argv)
{
    const bool smoke = argc == 2 && std::string_view(argv[1]) == "--smoke";
    if (argc != 1 && !smoke)
    {
        return 2;
    }
    std::cout
        << std::setprecision(9)
        << "mib,trial,recent,phase,batch,calls,host_ms,sync_ms,eligible,hits,tier_writes,tier_write_bytes,hdd_reads,"
           "hdd_read_bytes,hdd_write_bytes,meta_reads,meta_read_bytes,meta_write_bytes,packs\n";
    const auto source = initial(smoke);
    unsigned trial = 0;
    for (bool enabled : {false, true, true, false})
    {
        run(source, smoke, enabled, ++trial);
    }
}
