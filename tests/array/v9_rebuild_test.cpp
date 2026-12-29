// Sparse images retain the target member geometry, including high-zone WP,
// tail and checksum keys. No real block device is opened by these tests.
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <future>

namespace tau::shora::test
{
namespace
{
constexpr std::uint32_t last_zone = hc620_logical - 1;

void multi_piece_rebuild()
{
    v9_rig rig({raid_layout::raid10, 4}, 8, 32_MiB);
    array_options options;
    options.journal_bytes = 4_MiB;
    auto a = rig.create(5, 64_KiB, options);
    const byte_buffer data(1_MiB, 0x37);
    for (unsigned i = 0; i < 6; ++i)
    {
        a->append(0, data);
    }
    a->flush();
    a.reset();
    rig.restart({0});
    a = rig.open(true, options);
    rig.add_replacement(0);
    a->begin_replacement(rig.replacements);
    for (unsigned step = 0; step < 128 && !a->step_rebuild(16_MiB); ++step)
    {
    }
    check(a->redundancy_restored(), "verified a 3 MiB member rebuild run");
    a->scrub();
}

void large_rebuild()
{
    v9_rig rig({raid_layout::raid6, 4});
    array_options options;
    options.journal_bytes = 4_MiB;
    auto a = rig.create(hc620_logical, 64_KiB, options);
    const auto lba = a->report_zones().back().start;
    const byte_buffer bytes(2 * 128_KiB + 4_KiB, 0x57);
    a->append(last_zone, bytes);
    a->flush();
    a.reset(); // New membership must preserve the last journaled stripe and tail.
    rig.restart({0, 1});
    a = rig.open(true, options);
    rig.add_replacement(0);
    rig.add_replacement(1);
    a->begin_replacement(rig.replacements);
    check(!a->redundancy_restored(), "large v9 enrollment starts degraded");
    for (unsigned step = 0; step < 256 && !a->rebuild_status()->done[4096]; ++step)
    {
        check(!a->step_rebuild(16_MiB), "partial v9 rebuild cannot complete early");
    }
    const auto prefix = a->rebuild_status()->done;
    check(prefix[4096] && !prefix.back(), "v9 progress crosses the old annotation reserve");
    a->pause_rebuild(true);
    a.reset();
    rig.restart({0, 1});
    a = rig.open(true, options);
    const auto paused = a->rebuild_status();
    check(paused && paused->paused && paused->done == prefix, "v9 verified frontier survives reassembly");
    check(!a->step_rebuild(), "paused v9 rebuild does not advance");
    a->pause_rebuild(false);
    for (unsigned step = 0; step < 256; ++step)
    {
        const auto state = a->rebuild_status();
        if (state && state->zone == last_zone && state->copied_bytes)
        {
            break;
        }
        check(!a->step_rebuild(64_KiB), "v9 last zone must be verified before completion");
    }
    const auto partial = a->rebuild_status();
    check(
        partial && partial->done[last_zone - 1] && !partial->done.back() && partial->copied_bytes == 64_KiB,
        "one unverified target shard is outside the durable v9 frontier"
    );
    a.reset(); // Deliberately discard the volatile copy cursor.
    rig.restart({0, 1});
    a = rig.open(true, options);
    check(!a->rebuild_status()->done.back(), "v9 restart must verify the interrupted copy");
    for (unsigned step = 0; step < 64 && !a->step_rebuild(64_KiB); ++step)
    {
    }
    check(a->redundancy_restored(), "v9 completed both target slots");
    a->scrub();

    a->begin_maintenance(stripe_maintenance_kind::scrub);
    check(!a->step_maintenance(), "first v9 scrub quantum is bounded");
    const auto zone = a->maintenance_status()->zone;
    check(zone > 1 && zone < last_zone, "v9 scrub batches a sparse prefix");
    a->pause_maintenance(true);
    a.reset();
    rig.restart({0, 1});
    a = rig.open(true, options);
    const auto job = a->maintenance_status();
    check(job && job->paused && job->zone == zone, "v9 scrub progress survives reassembly");
    a->pause_maintenance(false);
    for (unsigned step = 0; step < 128 && !a->step_maintenance(16_MiB); ++step)
    {
    }
    check(!a->maintenance_status(), "v9 scrub reaches index and map verification");
    a.reset();
    // A new RAID6 failure leaves only the two replacements. They must
    // contain all map replicas and the tail as well as their data shards.
    rig.restart({0, 1, 2, 3});
    a = rig.open(false, options);
    check(
        a->read(lba, static_cast<std::uint32_t>(bytes.size() / 4096)) == bytes,
        "v9 replacement-only recovery includes a high-zone tail"
    );
}

[[maybe_unused]] void overflow_capture()
{
    v9_rig rig({raid_layout::stripe, 4}, 128, 256_MiB);
    array_options options;
    options.journal_bytes = 4_MiB;
    options.commit_hard_bytes = 16_MiB;
    // 4096 stripes x four 32-bit CRCs, 252 KiB tail and 157 bytes
    // framing fit one 320 KiB group but not the preceding 4 KiB step.
    options.group_max_bytes = 316_KiB;
    rejects([&] { (void)rig.create(124, 64_KiB, options); });
    options.group_max_bytes = 320_KiB;
    auto a = rig.create(124, 64_KiB, options);
    const auto before = a->concurrency_stats();
    constexpr auto patch = 252_KiB;
    for (std::uint8_t i = 0; i < 17; ++i)
    {
        a->append(i, byte_buffer(patch, i + 1));
    }
    a->flush();
    check(
        a->concurrency_stats().full_checkpoints > before.full_checkpoints,
        "a capture larger than the ring uses a superseding checkpoint"
    );
    a.reset();
    rig.restart();
    a = rig.open(false, options);
    const auto reports = a->report_zones();
    for (std::uint8_t i = 0; i < 17; ++i)
    {
        check(
            a->read(reports[i].start, patch / 4096) == byte_buffer(patch, i + 1),
            "ring overflow recovery preserves the entire capture"
        );
    }
}

[[maybe_unused]] void sparse_flush()
{
    v9_rig rig({raid_layout::raid10, 4});
    array_options options;
    options.threads = 1;
    options.staging_interval = std::chrono::hours(1);
    options.commit_interval = std::chrono::hours(1);
    options.journal_bytes = 4_MiB;
    std::unique_ptr<stripe_array> a;
    std::atomic<bool> armed = false;
    options.test_hook = [&](std::string_view point, std::uint64_t)
    {
        if (point == "flush.forced" && armed.exchange(false))
        {
            // The first sparse snapshot contains no batch. A later
            // admission seals its tail and must lower the capture cut.
            a->append(last_zone, byte_buffer(124_KiB, 22));
        }
        return false;
    };
    a = rig.create(hc620_logical, 64_KiB, options);
    a->append(last_zone, byte_buffer(4_KiB, 21));
    armed = true;
    a->flush();
    check(!armed && a->concurrency_stats().flush_zone_rounds > 0, "v9 FLUSH revisits a racing high-zone seal");
    {
        auto cut = rig.fork(power_cut_policy::drop_all);
        auto recovered = cut.open(false);
        const auto last = recovered->report_zones().back();
        check(
            recovered->read(last.start, 1) == byte_buffer(4_KiB, 21),
            "a cut at sparse FLUSH keeps its promised prefix"
        );
    }
    a->append(last_zone - 1, byte_buffer(128_KiB, 23));
    a->manage(last_zone - 1, zone_op::reset);
    auto writer = [&](std::uint32_t zone, std::uint8_t fill)
    {
        for (unsigned i = 0; i < 16; ++i)
        {
            a->append(zone, byte_buffer(32_KiB, fill), i % 5 == 0);
        }
    };
    auto peer = std::async(std::launch::async, writer, 0, 24);
    writer(last_zone - 2, 25);
    peer.get();
    a->flush();
    a.reset();
    rig.restart();
    a = rig.open(false);
    const auto report = a->report_zones();
    const auto start = report.back().start;
    check(
        a->read(start, 1) == byte_buffer(4_KiB, 21) && a->read(start + 1, 31) == byte_buffer(124_KiB, 22),
        "v9 sparse FLUSH captures the tail and the sealing append"
    );
    check(report[last_zone - 1].wp == report[last_zone - 1].start, "reset removes a queued high-zone batch");
    check(
        a->read(0, 128) == byte_buffer(512_KiB, 24)
            && a->read(report[last_zone - 2].start, 128) == byte_buffer(512_KiB, 25),
        "v9 concurrent FUA and FLUSH retain both low and high batch zones"
    );
}
} // namespace

void native_v9_rebuild_tests()
{
    multi_piece_rebuild();
    large_rebuild();
    if constexpr (!per_request_durability)
    {
        overflow_capture();
        sparse_flush();
    }
}
} // namespace tau::shora::test
