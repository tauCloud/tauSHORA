#include <tau/shora/fs/maintenance.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <atomic>
#include <future>

namespace tau::shora::test
{
namespace
{
using mode = shora_fs::mode;
using select = shora_fs::selection;

void cache_lifecycle()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 9);
    stripe_array array(rig.metadata.create(), rig.devices, 6, 4096);
    array.create_volume("files", 6);
    shora_fs fs(array, "files", mode::format);
    fs.configure_cache(8192);
    auto ino = fs.create("hot").ino;
    auto expected = byte_buffer(4099, 17);
    fs.write(ino, 0, expected);
    for (unsigned i = 0; i < 3; ++i)
    {
        check(fs.read(ino, 0, 8192) == expected, "hot content");
    }
    check(fs.cache_stats().promotions == 2 && fs.cache_stats().hits == 2, "second-touch cache admission");
    fs.cache_file(ino, select::pin, 4095, 2);
    fs.rename("hot", "renamed");
    check(fs.cache_stats().pinned_bytes == 8192, "rename preserves selected pages");
    fs.cache_file(ino, select::unpin, 0, 1);
    check(fs.cache_stats().pinned_bytes == 4096, "unpin one touched page");
    rejects([&] { fs.cache_file(ino, select::pin, 4099, 1); });
    fs.write(ino, 4096, byte_buffer{9});
    expected[4096] = 9;
    check(!fs.cache_stats().resident_bytes && fs.read(ino, 0, 8192) == expected, "overwrite retires pinned version");
    fs.cache_file(ino, select::pin);
    fs.truncate(ino, 7);
    fs.truncate(ino, 4099);
    expected.resize(7);
    expected.resize(4099);
    check(
        !fs.cache_stats().pinned_bytes && fs.read(ino, 0, 8192) == expected,
        "truncate does not resurrect cached data"
    );
    fs.configure_cache(4096, false);
    rejects([&] { fs.cache_file(ino, select::pin); });
    fs.cache_file(ino, select::pin, 0, 4096);
    check(fs.read(ino, 0, 8192) == expected && fs.cache_stats().pinned_bytes == 4096, "pinned pressure reads through");
    fs.cache_file(ino, select::drop);
    fs.cache_file(ino, select::prefetch, 0, 1);
    check(fs.cache_stats().resident_bytes == 4096 && !fs.cache_stats().pinned_bytes, "manual prefetch");
    fs.rename(fs.create("new").name, "renamed");
    check(!fs.cache_stats().resident_bytes, "replacement evicts old victim");
    rejects([&] { fs.cache_file(ino, select::pin); });
    auto file = fs.lookup("renamed")->ino;
    fs.write(file, 0, byte_buffer(4096, 23));
    fs.cache_file(file, select::pin);
    fs.unlink("renamed");
    check(!fs.cache_stats().resident_bytes, "unlink evicts pins");
    auto dir = fs.mkdir("dir").ino;
    rejects([&] { fs.cache_file(dir, select::prefetch); });

    cache_rig tier(1);
    fs.configure_cache(4096, true, tier.cache);
    ino = fs.create("verified").ino;
    fs.write(ino, 0, byte_buffer(4100, 8));
    // Hold the only RAM slot. Demand reads now probe a verified external page.
    fs.cache_file(ino, select::pin, 0, 4096);
    for (unsigned i = 0; i < 3; ++i)
    {
        check(fs.read(ino, 4096, 4) == byte_buffer(4, 8), "tier short page");
    }
    check(tier.cache->stats().hits == 1, "learned tail checksum permits tier hit");
    tier.device->flush();
    tier.media->bytes[record_cache::header_size + record_cache::page_size + 1] ^= 1;
    check(fs.read(ino, 4096, 4) == byte_buffer(4, 8) && tier.cache->stats().corrupt == 1, "corrupt tier bypass");
    tier.media->online = false;
    check(fs.read(ino, 4096, 4) == byte_buffer(4, 8) && !tier.cache->stats().enabled, "failed tier bypass");
    fs.write(ino, 4096, byte_buffer{19});
    fs.clear_cache();
    check(fs.read(ino, 4096, 4) == byte_buffer({19, 8, 8, 8}), "no stale bytes after losing all caches");
}

void packing()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 9);
    for (auto& m : rig.media)
    {
        m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{4096, 32, 28, 0, 0}, 9);
    }
    rig.restart();
    stripe_array array(rig.metadata.create(), rig.devices, 6, 4096);
    array.create_volume("files", 6);
    shora_fs fs(array, "files", mode::format);
    auto first = fs.create("a").ino;
    auto second = fs.create("b").ino;
    auto third = fs.create("c").ino;
    fs.write(first, 0, byte_buffer(4096, 1));
    fs.write(second, 0, byte_buffer(4096, 2));
    fs.write(first, 0, byte_buffer(4096, 4));
    fs.write(third, 0, byte_buffer(4096, 3));
    auto zones = array.report_volume("files");
    check(
        zones[0].wp == 3 && zones[1].wp == zones[1].start + 1 && !fs.stats().mixed_bytes,
        "separate overwrite stream"
    );
    fs.cache_file(second, select::pin);
    check(fs.collect(), "partial zone collection");
    auto s = fs.stats();
    check(s.resets == 1 && s.relocated == 8192 && s.reclaimed == 4096 && s.packed_writes == 1, "cross-file pack");
    check(fs.cache_stats().pinned_bytes == 4096 && fs.read(second, 0, 1) == byte_buffer{2}, "relocation preserves pin");
    fs.clear_cache();
    check(
        fs.read(first, 0, 1) == byte_buffer{4} && fs.read(third, 0, 1) == byte_buffer{3},
        "relocation preserves payload"
    );
    check(!fs.collect(), "no garbage means no reset");
    fs.unlink("a");
    fs.unlink("b");
    fs.unlink("c");
    while (fs.collect())
    {
    }
    check(!fs.stats().written && !fs.stats().live, "empty zones reclaimed without copying");
    fs.write(fs.create("full").ino, 0, byte_buffer(140 * 4_KiB, 1));
    rejects([&] { fs.write(fs.create("extra").ino, 0, byte_buffer(4096, 1)); });
    check(
        fs.stats().refused == 1 && fs.stats().written == fs.stats().capacity - fs.stats().reserve,
        "hold final reserve"
    );
}

void steady(raid_layout layout, bool limited, bool paced = false, bool stage = false, bool tree = false)
{
    native_rig rig({layout, 4}, 4096, 44);
    if (!limited)
    {
        for (auto& m : rig.media)
        {
            m->geometry.max_open = m->geometry.max_active = 0;
        }
        rig.restart();
    }
    byte_buffer expected;
    shora_fs::attributes durable;
    {
        array_options options;
        options.deferred_reset_limit = 3;
        options.schedule_reclamation = true;
        options.pace_resets = paced;
        if (tree && stage)
        {
            options.stripe_stage = std::make_shared<memory_device>(
                std::make_shared<media_image>("stripe-stage", 32_KiB),
                std::make_shared<simulation_scheduler>()
            );
        }
        stripe_array array(rig.metadata.create(), rig.devices, 40, 4096, false, options);
        array.create_volume("files", 40);
        shora_fs fs(array, "files", mode::format, 0, tree ? 3 : 2);
        cache_rig tier(8);
        if (paced)
        {
            fs.configure_cache(4096, true, tier.cache);
        }
        auto f = fs.create("hot").ino;
        if (tree)
        {
            fs.set_attributes(f, shora_fs::attribute_change{1234, 4567, 0640, {}, {}});
        }
        auto zone = fs.stats().capacity / 40;
        expected.resize(zone * 38, 0x43);
        for (unsigned i = 0; i < 38; ++i)
        {
            fs.write(f, i * zone, std::span(expected).subspan(i * zone, zone));
        }
        fs.sync();
        if (paced)
        {
            for (unsigned i = 0; i < 2; ++i)
            {
                check(fs.read(f, 0, 4096) == byte_buffer(4096, 0x43), "warm tier at 95 percent");
            }
            tier.media->online = false;
        }
        if (stage)
        {
            fs.enable_staging(
                std::make_shared<memory_device>(
                    std::make_shared<media_image>("stage", 32_KiB),
                    std::make_shared<simulation_scheduler>()
                )
            );
        }
        for (unsigned i = 0; i < 200; ++i)
        {
            auto offset = (i * 17ULL % 32) * 4096;
            auto data = byte_buffer(4096, static_cast<std::uint8_t>(i));
            fs.write(f, offset, data);
            std::ranges::copy(data, std::span(expected).subspan(offset).begin());
            if (stage)
            {
                check(fs.read(f, offset, data.size()) == data, "dirty read during GC pressure");
                fs.writeback_step();
            }
            if (i % 31 == 0)
            {
                fs.sync();
            }
        }
        fs.sync();
        if (stage)
        {
            auto t = fs.staging_stats();
            check(t.proactive && !t.dirty && t.drained == 200 * 4_KiB, "drain staged overwrites at 95 percent");
        }
        durable = fs.stat(f)->attrs;
        auto s = fs.stats();
        check(s.live * 100 == s.capacity * 95 && s.resets && s.pressure && !s.refused, "95 percent steady GC");
        array.drain_resets();
        auto timing = array.concurrency_stats();
        check(
            limited && !paced ? !timing.resets_queued && timing.inline_resets && timing.inline_reset_ns
                              : timing.resets_done && timing.resets_done == timing.resets_queued
                                    && (limited || !timing.inline_resets),
            "physical reset routing and fallback"
        );
        check(
            timing.journal_transactions && timing.journal_prepare_ns && timing.journal_flush_ns && timing.journal_fua_ns
                && timing.checkpoint_ns >= timing.checkpoint_flush_ns,
            "journal and checkpoint phase timings"
        );
        if (tree && stage)
        {
            check(
                timing.stripe_stage_writes && timing.stripe_stage_reads && !timing.stripe_stage_used_bytes
                    && !timing.stripe_stage_errors && !timing.stripe_stage_corrupt,
                "file and RAID scratch drained under pressure"
            );
        }
        check(fs.read(f, 0, expected.size()) == expected, "whole file after collection");
    }
    rig.restart(layout == raid_layout::stripe ? std::set<unsigned>{} : std::set<unsigned>{0});
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "files", mode::check);
    check(fs.read(2, 0, expected.size()) == expected, "reopen with no cache after steady writes");
    if (tree)
    {
        check(
            fs.format_version() == 3 && fs.stat(2)->attrs == durable && durable.uid == 1234 && durable.gid == 4567
                && durable.mode == 0640,
            "tree ownership and timestamps after losing all tiers and a redundant member"
        );
    }
    rejects([&] { fs.collect(); });
}

// At 95% occupancy one zone is the evacuation floor and only one
// more is available for deferred writes. Scratch is larger than both.
void staged_capacity(raid_layout layout)
{
    native_rig rig({layout, 4}, 4096, 44);
    for (auto& disk : rig.media)
    {
        disk = std::make_shared<zoned_media_image>(disk->data->identity, physical_geometry{4096, 32, 32, 0, 0}, 44);
    }
    rig.restart();
    byte_buffer expected;
    {
        stripe_array array(rig.metadata.create(), rig.devices, 40, 4096);
        array.create_volume("files", 40);
        shora_fs fs(array, "files", mode::format, 384, 3);
        const auto ino = fs.create("hot").ino;
        const auto zone = fs.stats().capacity / 40;
        const auto report = array.report_volume_zone("files", 0);
        check((report.length > report.capacity) == (layout == raid_layout::raid5), "exercise padded zone stride");
        expected.assign(38 * zone, 0x31);
        fs.write(ino, 0, expected);
        fs.sync();
        fs.enable_append_batching(true);
        fs.enable_staging(
            std::make_shared<memory_device>(
                std::make_shared<media_image>("scratch", 1_MiB),
                std::make_shared<simulation_scheduler>()
            )
        );

        // Each two-byte update spans two fresh pages. Scatter the pairs
        // across the file so reclamation must move surviving extents.
        for (std::size_t i = 0; i < 100; ++i)
        {
            const auto offset = (149 * i % (expected.size() / 16_KiB)) * 16_KiB + 4095;
            const byte_buffer data{static_cast<std::uint8_t>(i), 0x81};
            fs.write(ino, offset, data);
            std::ranges::copy(data, std::span(expected).subspan(offset).begin());
        }
        fs.sync();
        const auto s = fs.stats();
        const auto staged = fs.staging_stats();
        check(staged.peak == zone && !staged.dirty && staged.packed_runs, "dirty limit uses one writable zone");
        check(s.live * 100 == s.capacity * 95 && s.resets && s.relocated && !s.refused, "95 percent writeback GC");
        check(fs.read(ino, 0, expected.size()) == expected, "misaligned write lost data across GC");
        array.close();
    }
    rig.restart({1});
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "files", mode::check);
    check(fs.read(2, 0, expected.size()) == expected, "staged capacity recovery without scratch and one member");
}

// Match the 38/40-zone HC620 occupancy and 3/4-zone hot stream
// with smaller zones. Reopen after losing the scratch and one mirror.
void pipeline_pressure()
{
    native_rig rig({raid_layout::raid10, 4}, 4096, 44);
    for (auto& m : rig.media)
    {
        m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{4096, 512, 512, 0, 0}, 44);
    }
    rig.restart();
    byte_buffer hot(3_MiB);
    {
        array_options options;
        options.deferred_reset_limit = 8;
        options.schedule_reclamation = true;
        options.pace_resets = true;
        stripe_array array(rig.metadata.create(), rig.devices, 40, 16_KiB, false, options);
        array.create_volume("files", 40);
        shora_fs fs(array, "files", mode::format);
        fs.enable_append_batching(true);
        fs.enable_staging(
            std::make_shared<memory_device>(
                std::make_shared<media_image>("stage", 2_MiB),
                std::make_shared<simulation_scheduler>()
            )
        );
        auto f = fs.create("stream").ino;
        const byte_buffer initial(128_KiB, 0x33);
        for (std::size_t i = 0; i < 152_MiB; i += initial.size())
        {
            fs.write(f, i, initial);
        }
        fs.sync();
        for (unsigned turn = 1; turn <= 8; ++turn)
        {
            std::ranges::fill(hot, static_cast<std::uint8_t>(turn));
            for (std::size_t i = 0; i < hot.size(); i += 128_KiB)
            {
                fs.write(f, i, std::span(hot).subspan(i, 128_KiB));
            }
            fs.sync();
            for (unsigned j = 0; j < 16; ++j)
            {
                const auto offset = ((j * 7 + turn) % 16) * 128_KiB;
                auto range = std::span(hot).subspan(offset, 64_KiB);
                std::ranges::fill(range, static_cast<std::uint8_t>(turn + j));
                fs.write(f, offset, range);
            }
            fs.sync();
            check(fs.read(f, 0, hot.size()) == hot, "hot stream at 95 percent");
            const auto s = fs.stats();
            check(s.live * 100 == s.capacity * 95 && !s.refused, "pipeline preserves occupancy");
        }
        const auto s = fs.stats();
        check(
            s.resets && s.relocated && s.overwrite_batches == 8 && fs.staging_stats().packed_runs,
            "pipeline evacuation with disjoint updates"
        );
        array.close();
    }
    rig.restart({1});
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "files", mode::check);
    check(
        fs.read(2, 0, hot.size()) == hot && fs.read(2, hot.size(), 128_KiB) == byte_buffer(128_KiB, 0x33),
        "pipeline reopens after pressure without scratch"
    );
}

// A 124 KiB live source looks cheap, but its 8 KiB tail puts the
// worst case over half a zone. Neither sliced GC nor a loan may
// assume that the still-writable bytes stay unused.
void loan_boundary(bool fits)
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 43);
    for (auto& m : rig.media)
    {
        m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{4096, 64, 64, 0, 0}, 43);
    }
    rig.restart();
    stripe_array array(rig.metadata.create(), rig.devices, 40, 16_KiB);
    array.create_volume("files", 40);
    shora_fs fs(array, "files", mode::format);
    fs.enable_append_batching(true);
    auto f = fs.create("boundary").ino;
    const byte_buffer initial(256_KiB, 1);
    for (unsigned i = 0; i < 38; ++i)
    {
        fs.write(f, i * initial.size(), initial);
    }
    fs.sync();
    const byte_buffer hot(fits ? 120_KiB : 124_KiB, 2);
    fs.write(f, 192_KiB, hot);
    fs.write(f, 192_KiB, hot);
    if (fits)
    {
        fs.write(f, 192_KiB, std::span(hot).first(8_KiB));
    }
    const auto before = fs.stats();
    check(before.capacity - before.written == 264_KiB, "short ordinary tail before reserve");
    check(fs.maintain() == fits, "charge the whole source tail against the half-zone limit");
    fs.write(f, 0, byte_buffer(128_KiB, 3));
    fs.sync();
    const auto s = fs.stats();
    check(!s.loans && s.resets == 1 && s.partial_slices == (fits ? 1U : 0U), "no unsafe loan against an open source");
    check(s.blocking_gc == (fits ? 0U : 1U) && s.sync_blocking == s.blocking_gc, "attribute a forced fallback to sync");
    if (!fits)
    {
        check(
            s.blocking_request == 128_KiB && s.blocking_free == 264_KiB && s.blocking_tail == 256_KiB
                && s.blocking_moved == hot.size(),
            "fallback reports the pre-collection geometry"
        );
    }
    check(
        fs.read(f, 192_KiB, hot.size()) == hot && fs.read(f, 0, 128_KiB) == byte_buffer(128_KiB, 3),
        "contents after the two boundary paths"
    );
}

// The last ordinary tail is shorter than a pending contiguous staged
// drain. Every full zone holds more than half a zone of live data.
void partial_reserve(bool worker)
{
    native_rig rig({raid_layout::raid10, 4}, 4096, 44);
    for (auto& m : rig.media)
    {
        m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{4096, 512, 512, 0, 0}, 44);
    }
    rig.restart();
    const auto tail = worker ? 64_KiB : 384_KiB;
    const auto start = 3328_KiB;
    byte_buffer expected(8_MiB, 1);
    {
        stripe_array array(rig.metadata.create(), rig.devices, 40, 16_KiB);
        array.create_volume("files", 40);
        shora_fs fs(array, "files", mode::format);
        fs.enable_append_batching(true);
        auto ino = fs.create("hot").ino;
        for (unsigned i = 0; i < 19; ++i)
        {
            fs.write(ino, i * expected.size(), expected);
        }
        auto overwrite = [&](std::size_t bytes, std::uint8_t value)
        {
            fs.write(ino, start, byte_buffer(bytes, value));
            fs.sync();
            std::fill_n(expected.begin() + start, bytes, value);
        };
        overwrite(1536_KiB, 2);
        overwrite(1536_KiB, 3);
        overwrite(1_MiB - tail, 4);
        const auto before = fs.stats();
        check(
            before.live * 100 == before.capacity * 95 && before.capacity - before.written == 4_MiB + tail,
            "partial source just above the last reserve"
        );
        check(fs.maintain() == worker, "worker lead is bounded by zone size");
        fs.enable_staging(
            std::make_shared<memory_device>(
                std::make_shared<media_image>("stage", 4_MiB),
                std::make_shared<simulation_scheduler>()
            )
        );
        for (unsigned i = 0; i < 16; ++i)
        {
            fs.write(ino, i * 64_KiB, byte_buffer(64_KiB, 5));
        }
        std::fill_n(expected.begin(), 1_MiB, 5);
        check(fs.staging_stats().dirty == 1_MiB, "pending drain exceeds ordinary tail");
        fs.sync();
        auto s = fs.stats();
        check(
            !s.blocking_gc && !s.sync_blocking && s.early_slices == 1 && s.assists == 1
                && s.partial_slices == (worker ? 2U : 1U),
            "stage drains with bounded partial GC"
        );
        if (!worker)
        {
            check(
                s.partial_loans == 1 && s.borrowed_bytes == 1_MiB && s.reserve >= 2_MiB,
                "loan covers source even if the entire tail fills"
            );
            check(fs.maintain(), "resume partial evacuation after loan");
        }
        check(
            fs.collections() == 1 && !fs.staging_stats().dirty && fs.read(ino, 0, expected.size()) == expected,
            "staged drain preserves relocated and unmoved bytes"
        );
        fs.sync();
        array.close();
    }
    rig.restart({1});
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "files", mode::check);
    check(fs.read(2, 0, expected.size()) == expected, "partial source recovery without staging and one mirror");
}

// A sealed victim with 5/8 live data and an ordinary half-MiB
// tail. The first publication must leave that smaller tail usable.
void paced_evacuation(bool switch_stream)
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 24);
    for (auto& m : rig.media)
    {
        m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{4096, 1024, 1024, 0, 0}, 24);
    }
    rig.restart();
    byte_buffer expected(3 * 4_MiB, 1);
    {
        stripe_array array(rig.metadata.create(), rig.devices, 20, 64_KiB);
        array.create_volume("files", 20);
        shora_fs fs(array, "files", mode::format);
        fs.enable_append_batching(true);
        const auto f = fs.create("dense").ino;
        // Descending logical order prevents adjacent physical records
        // from being merged into a single checksum extent at append.
        for (unsigned i = 64; i-- > 0;)
        {
            fs.write(f, i * 64_KiB, byte_buffer(64_KiB, 1));
        }
        for (unsigned i = 1; i < 18; ++i)
        {
            fs.write(f, i * 4_MiB, byte_buffer(4_MiB, 1));
        }
        fs.sync();
        fs.enable_staging(
            std::make_shared<memory_device>(
                std::make_shared<media_image>("dense", 16_MiB),
                std::make_shared<simulation_scheduler>()
            )
        );
        auto update = [&](std::size_t start, std::size_t count, std::uint8_t value)
        {
            for (std::size_t i = 0; i < count; i += 64_KiB)
            {
                fs.write(f, start + i, byte_buffer(64_KiB, value));
            }
            std::fill_n(expected.begin() + start, count, value);
            fs.sync();
        };
        if (switch_stream)
        {
            auto bypass = [&](std::size_t start, std::size_t count)
            {
                fs.write(f, start, byte_buffer(count, 7));
                std::ranges::fill(std::span(expected).subspan(start, count), 7);
                fs.sync();
            };
            bypass(0, 1536_KiB);
            bypass(4_MiB, 1_MiB);
            bypass(8_MiB, 1280_KiB);
            bypass(10_MiB, 128_KiB);
            auto before = fs.work_counters();
            check(
                before.stream_turns == 1 && before.gc_spare_writes == 1,
                "advance collection before bypass publication"
            );
            update(11_MiB, 64_KiB, 9);
            auto after = fs.work_counters();
            check(
                after.gc_paced_turns == 2 && after.stream_turns == 1 && !after.blocking_gc,
                "first staged overwrite checks pressure after stream"
            );
            check(fs.maintain() && fs.collections() == 1, "finish before running out of tails");
        }
        else
        {
            update(0, 1536_KiB, 2);
            update(4_MiB, 1_MiB, 3);
            update(8_MiB, 1_MiB, 4);
            check(fs.maintain(), "start dense victim at one eighth of a zone");
            auto a = fs.work_counters();
            check(
                a.gc_dense_turns == 1 && a.relocated == 1_MiB && a.gc_extents == 16 && a.gc_reads == 1,
                "merge adjacent reads and validate each extent"
            );
            update(10_MiB, 512_KiB, 5);
            auto b = fs.work_counters();
            check(b.gc_spare_writes == 1 && !b.loans && !b.blocking_gc, "spend spare tail before reserve");
            update(11_MiB, 128_KiB, 6);
            auto c = fs.work_counters();
            check(c.gc_paced_turns && c.resets && !c.blocking_gc, "admission and placement finish evacuation in turns");
        }
        check(fs.read(f, 0, expected.size()) == expected, "verify fragmented source across collection");
        array.close();
    }
    rig.restart({1});
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "files", mode::check);
    check(fs.read(2, 0, expected.size()) == expected, "dense collection survives lost scratch and mirror");
}

void replan_after_yield()
{
    native_rig rig({raid_layout::raid10, 4}, 4096, 24);
    for (auto& m : rig.media)
    {
        m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{4096, 1024, 1024, 0, 0}, 24);
    }
    rig.restart();
    stripe_array array(rig.metadata.create(), rig.devices, 20, 16_KiB);
    array.create_volume("files", 20);
    shora_fs fs(array, "files", mode::format);
    fs.enable_append_batching(true);
    auto f = fs.create("loan").ino;
    const byte_buffer full(8_MiB, 1);
    for (unsigned i = 0; i < 18; ++i)
    {
        fs.write(f, i * full.size(), full);
    }
    fs.write(f, 0, byte_buffer(5_MiB, 2));
    fs.sync();
    check(!fs.maintain(), "wait for ongoing overwrites while ordinary headroom remains");
    fs.write(f, 8_MiB, byte_buffer(3_MiB, 2));
    fs.sync();
    check(
        fs.maintain() && fs.stats().yields == 1 && fs.stats().relocated == 1_MiB,
        "one published slice before foreground admission"
    );
    // The writer moves one more MiB before borrowing. The overwrite
    // supersedes that MiB and the remaining unpublished suffix.
    fs.write(f, 6_MiB, byte_buffer(2_MiB, 3));
    fs.sync();
    check(
        fs.stats().loans == 1 && fs.stats().assists == 1 && !fs.stats().blocking_gc && fs.maintain(),
        "loan preserves room to finish the victim"
    );
    check(
        fs.stats().relocated == 2_MiB && fs.collections() == 1 && fs.read(f, 6_MiB, 2_MiB) == byte_buffer(2_MiB, 3),
        "replan discards obsolete relocation work"
    );
    // Keep taking the foreground guard through the worker's idle interval.
    // The next half-live source must still get four distinct publications.
    fs.write(f, 16_MiB, byte_buffer(4_MiB, 4));
    fs.sync();
    const auto before = fs.stats();
    {
        fs_maintenance worker(fs);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            const auto hold = worker.acquire();
            check(fs.read(f, 20_MiB, 1) == byte_buffer{1}, "foreground read through worker evacuation");
            if (fs.collections() != before.resets)
            {
                break;
            }
        }
    }
    const auto after = fs.stats();
    check(
        after.resets == before.resets + 1 && after.yields == before.yields + 3 && after.slices == before.slices + 4
            && after.assists == before.assists,
        "worker splits live data under continued foreground activity"
    );
    check(
        fs.read(f, 16_MiB, 4_MiB) == byte_buffer(4_MiB, 4) && fs.read(f, 20_MiB, 4_MiB) == byte_buffer(4_MiB, 1),
        "both sides of a partially relocated source"
    );
}

void batch_and_worker()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 8);
    stripe_array array(rig.metadata.create(), rig.devices, 4, 4096);
    array.create_volume("files", 4);
    const auto zone = array.report_volume("files").front().capacity * 4096;
    {
        auto lease = array.acquire_volume("files");
        const std::array<std::uint32_t, 2> duplicate{0, 0};
        const std::array<std::uint32_t, 2> outside{0, 4};
        const std::array<std::uint32_t, 2> valid{0, 1};
        auto before = array.report_volume_zone("files", 0);
        rejects([&] { array.reset_volume_zones("files", duplicate, lease); });
        rejects([&] { array.reset_volume_zones("files", outside, lease); });
        rejects([&] { array.reset_volume_zones("files", valid, {}); });
        check(
            array.report_volume_zone("files", 0).generation == before.generation,
            "validate whole batch before reset"
        );
    }
    shora_fs fs(array, "files", mode::format);
    rejects([&] { fs.collect_batch(0); });
    rejects([&] { fs.collect_batch(5); });
    auto file = fs.create("batch").ino;
    byte_buffer expected(zone * 2, 17);
    fs.write(file, 0, expected);
    check(!fs.maintain(), "no collection with headroom");
    for (auto offset : {std::uint64_t{0}, zone})
    {
        auto bytes = std::span(expected).subspan(offset, zone / 2);
        std::ranges::fill(bytes, 41);
        fs.write(file, offset, bytes);
    }
    fs.cache_file(file, select::pin);
    {
        fs_maintenance worker(fs);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            const auto hold = worker.acquire();
            if (fs.collections())
            {
                break;
            }
        }
    }
    auto s = fs.stats();
    check(s.batches == 1 && s.proactive == 1 && s.proactive_resets == 2 && s.resets == 2, "one idle batch");
    check(s.relocated == zone && s.packed_writes == 1 && s.reclaimed == zone, "two victims share a pack");
    check(fs.cache_stats().pinned_bytes == expected.size(), "background collection preserves pins");
    fs.clear_cache();
    check(fs.read(file, 0, expected.size()) == expected && !fs.maintain(), "worker stops above low water");
    fs.unlink("batch");
    check(fs.collect_batch() && !fs.stats().written && fs.stats().resets == 4, "group dead releases after unlink");
}

// Fill one ordinary tail and leave two pages of garbage in each of
// 32 sealed zones. The last evacuation target can safely lend two
// pages, but the six staged updates need three distinct publications.
void funded_prefix()
{
    constexpr auto page = 4_KiB;
    constexpr auto zone = 64 * page;
    v9_rig rig({raid_layout::raid10, 4}, 44, 128_MiB, {4096, 32, 32, 0, 0});
    auto array = rig.create(40, 64_KiB);
    array->create_volume("files", 40);
    shora_fs fs(*array, "files", mode::format, 1024, 3);
    fs.enable_append_batching(true);
    auto ino = fs.create("prefix").ino;
    byte_buffer expected(38 * zone, 41);
    for (unsigned i = 0; i < 38; ++i)
    {
        fs.write(ino, i * zone, std::span(expected).subspan(i * zone, zone));
    }
    fs.sync();
    auto put = [&](std::uint64_t pos, std::uint8_t value)
    {
        auto body = std::span(expected).subspan(pos, page);
        std::ranges::fill(body, value);
        fs.write(ino, pos, body);
    };
    for (unsigned i = 0; i < 64; ++i)
    {
        put(i % 32 * zone + i / 32 * page, i + 1);
    }
    fs.sync();
    check(!fs.stats().resets && fs.stats().reserve == zone, "one protected tail before the loan");
    fs.enable_staging(
        std::make_shared<memory_device>(
            std::make_shared<media_image>("stage", 1_MiB),
            std::make_shared<simulation_scheduler>()
        )
    );
    for (unsigned i = 32; i < 38; ++i)
    {
        put(i * zone, 100 + i);
    }
    fs.sync();
    const auto s = fs.stats();
    check(
        s.loans == 3 && s.borrowed_bytes == 6 * page && s.blocking_gc == 2 && s.resets == 2
            && s.relocated == 2 * (zone - 2 * page) && s.reserve == zone - 2 * page,
        "only collect for the prefix that must be published"
    );
    check(fs.staging_stats().packed_runs == 3 && !fs.staging_stats().dirty, "each loan drains one pack");
    auto check_recovery = [&](const v9_rig& live)
    {
        auto cut = live.fork(power_cut_policy::drop_all);
        cut.restart({0});
        auto reopened = cut.open(false);
        shora_fs verify(*reopened, "files", mode::check);
        check(verify.read(ino, 0, expected.size()) == expected, "funded prefix recovery without a mirror or stage");
    };
    check_recovery(rig);
    auto stable = rig.fork(power_cut_policy::drop_all);
    check(
        fs.maintain() && fs.stats().proactive_resets == 1 && !fs.maintain(),
        "one funded idle reset once no further loan fits"
    );
    fs.sync();
    check_recovery(rig);

    // A cut during the funded move must preserve all three acknowledged
    // packs even without the stage and one redundant member.
    auto idle = [](v9_rig& image, std::optional<std::size_t> site)
    {
        auto active = image.open();
        shora_fs mounted(*active, "files", mode::mount);
        mounted.enable_append_batching(true);
        auto& scheduler = *image.metadata.scheduler;
        const auto first = scheduler.events;
        if (site)
        {
            scheduler.plan = fault_plan{first + *site, fault_kind::crash_after, 0};
        }
        check(mounted.maintain(), "resume funded move after reopen");
        return scheduler.events - first;
    };
    v9_rig control(stable);
    const auto events = idle(control, {});
    check(events > 0, "no persistence events during idle collection");
    for (auto site : {std::size_t{0}, events / 2, events - 1})
    {
        v9_rig image(stable);
        bool cut = false;
        try
        {
            idle(image, site);
        }
        catch (const power_cut_event&)
        {
            cut = true;
        }
        check(cut, "idle GC interruption was missed");
        check_recovery(image);
    }
}

// The first turn can move exactly one MiB. Delete an unprocessed inode,
// reuse its slots and clip another run between turns. Cached positions
// must resolve through the new root before they can supply a move.
void checked_gc_hints()
{
    v9_rig rig({raid_layout::raid10, 4}, 10, 128_MiB, {4096, 512, 512, 0, 0});
    {
        auto array = rig.create(6, 64_KiB);
        array->create_volume("files", 6);
        shora_fs fs(*array, "files", mode::format, 1024, 3);
        fs.write(fs.create("trash").ino, 0, byte_buffer(2_MiB, 1));
        fs.write(fs.create("first").ino, 0, byte_buffer(1_MiB, 2));
        fs.write(fs.create("stale").ino, 0, byte_buffer(128_KiB, 3));
        fs.write(fs.create("tail").ino, 0, byte_buffer(896_KiB, 4));
        const auto pad = fs.create("pad").ino;
        for (std::uint64_t offset = 0; offset < 15_MiB; offset += 1_MiB)
        {
            fs.write(pad, offset, byte_buffer(1_MiB, 5));
        }
        fs.unlink("trash");
        fs.sync();
    }
    const auto stable = rig.fork(power_cut_policy::drop_all);
    auto exercise = [](v9_rig& image, std::optional<std::size_t> fault)
    {
        auto array = image.open();
        shora_fs fs(*array, "files", mode::mount);
        fs.enable_append_batching(true);
        check(fs.maintain() && fs.stats().yields == 1 && fs.stats().relocated == 1_MiB, "first slice");
        fs.unlink("stale");
        fs.create("stale");
        fs.truncate(require_value(fs.lookup("tail"), errc::corrupt, "missing tail").ino, 384_KiB);
        fs.rename("tail", "short");
        fs.sync();
        auto& scheduler = *image.metadata.scheduler;
        const auto start = scheduler.events;
        if (fault)
        {
            scheduler.plan = fault_plan{start + *fault, fault_kind::crash_after, 0};
        }
        check(fs.maintain(), "resume after a foreground edit");
        fs.sync();
        const auto stats = fs.work_counters();
        check(
            stats.gc_resumed_slices == 1 && stats.gc_stale_hints == 1 && stats.resets == 1,
            "revalidated the live key and discarded the unlinked key"
        );
        check(stats.relocated == 1_MiB + 384_KiB, "moved only the surviving bytes");
        return scheduler.events - start;
    };
    const auto recover = [](const v9_rig& image)
    {
        auto cut = image.fork(power_cut_policy::drop_all);
        cut.restart({0});
        auto array = cut.open(false);
        shora_fs fs(*array, "files", mode::check);
        auto get = [&](const char* name) { return require_value(fs.lookup(name), errc::corrupt, "missing GC file"); };
        check(get("stale").size == 0 && !fs.lookup("tail") && !fs.lookup("trash"), "old name resurrected");
        check(fs.read(get("first").ino, 0, 1_MiB) == byte_buffer(1_MiB, 2), "lost prior slice");
        check(
            get("short").size == 384_KiB && fs.read(get("short").ino, 0, 384_KiB) == byte_buffer(384_KiB, 4),
            "lost concurrent truncate"
        );
        check(fs.read(get("pad").ino, 0, 15_MiB) == byte_buffer(15_MiB, 5), "changed unrelated mapping");
    };
    v9_rig control(stable);
    const auto events = exercise(control, {});
    check(events > 2, "no GC resume fault sites");
    recover(control);
    for (auto site : {std::size_t{0}, events / 2, events - 1})
    {
        v9_rig image(stable);
        bool fired = false;
        try
        {
            exercise(image, site);
        }
        catch (const power_cut_event&)
        {
            fired = true;
        }
        check(fired, "missed GC resume interruption");
        recover(image);
    }
}

// An intervening overwrite can introduce an offset absent from the
// original plan. Never release the zone on the strength of the last key.
void split_gc_hints()
{
    v9_rig rig({raid_layout::raid10, 4}, 10, 128_MiB, {4096, 512, 512, 0, 0});
    {
        auto array = rig.create(6, 64_KiB);
        array->create_volume("files", 6);
        shora_fs fs(*array, "files", mode::format, 1024, 3);
        fs.write(fs.create("trash").ino, 0, byte_buffer(3_MiB - 256_KiB, 1));
        fs.write(fs.create("first").ino, 0, byte_buffer(1_MiB, 2));
        fs.write(fs.create("last").ino, 0, byte_buffer(256_KiB, 3));
        const auto pad = fs.create("pad").ino;
        for (std::uint64_t offset = 0; offset < 14_MiB; offset += 1_MiB)
        {
            fs.write(pad, offset, byte_buffer(1_MiB, 4));
        }
        fs.write(pad, 14_MiB, byte_buffer(768_KiB, 4));
        fs.unlink("trash");
        fs.sync();
    }
    for (auto offset : {0_KiB, 64_KiB})
    {
        auto image = rig.fork(power_cut_policy::drop_all);
        byte_buffer expected(256_KiB, 3);
        const byte_buffer patch(4_KiB, 5);
        std::ranges::copy(patch, std::span(expected).subspan(offset).begin());
        auto recover = [&]
        {
            auto cut = image.fork(power_cut_policy::drop_all);
            cut.restart({1});
            auto array = cut.open(false);
            shora_fs fs(*array, "files", mode::check);
            const auto ino = require_value(fs.lookup("last"), errc::corrupt, "missing split file").ino;
            check(fs.read(ino, 0, expected.size()) == expected, "lost surviving fragment");
        };
        auto array = image.open();
        shora_fs fs(*array, "files", mode::mount);
        fs.enable_append_batching(true);
        check(fs.maintain() && fs.stats().relocated == 1_MiB, "first partial evacuation");
        const auto last = require_value(fs.lookup("last"), errc::corrupt, "missing split file").ino;
        fs.write(last, offset, patch);
        fs.sync();
        check(fs.maintain(), "follow the current root after a split");
        if (offset)
        {
            const auto stats = fs.work_counters();
            check(stats.gc_resumed_slices == 1 && stats.relocated == 1_MiB + offset, "revalidate shorter prefix");
            check(stats.resets == 0 && stats.yields == 2, "suffix still needed the source");
            fs.sync();
            recover();
            check(fs.maintain(), "replan to find the surviving suffix");
        }
        else
        {
            const auto stats = fs.work_counters();
            check(stats.gc_resumed_slices == 0 && stats.gc_stale_hints == 1, "replan when all keys are stale");
        }
        fs.sync();
        check(fs.stats().relocated == 1_MiB + 252_KiB && fs.stats().resets == 1, "exactly one safe reset");
        recover();
    }
}

// Scan a sealed source, then split its pending 2 MiB mapping through
// writeback. A rediscovery should re-resolve the surviving logical keys,
// while the final audit must independently walk all the unrelated data.
void staged_gc_fragments()
{
    constexpr auto zone = 64_MiB;
    v9_rig rig({raid_layout::raid10, 4}, 24, 512_MiB, {4096, 8192, 8192, 0, 0});
    const byte_buffer original(12_MiB, 0x47);
    std::uint64_t target = 0;
    {
        auto array = rig.create(20);
        array->create_volume("files", 20);
        shora_fs fs(*array, "files", mode::format, 2048, 3);
        const byte_buffer zero(8_MiB);
        const auto trash = fs.create("trash").ino;
        for (auto i = 0_MiB; i < 52_MiB; i += 8_MiB)
        {
            fs.write(trash, i, std::span(zero).first(std::min(8_MiB, 52_MiB - i)));
        }
        target = fs.create("target").ino;
        fs.write(target, 0, std::span(original).first(8_MiB));
        fs.write(target, 8_MiB, std::span(original).subspan(8_MiB));
        const auto padding = fs.create("padding").ino;
        for (auto i = 0_MiB; i < 18 * zone - 8_MiB; i += 8_MiB)
        {
            fs.write(padding, i, zero);
        }
        fs.unlink("trash");
        fs.sync();
    }
    for (unsigned edits : {1U, 2U, 64U, 65U, 255U, 256U, 257U})
    {
        auto image = rig.fork(power_cut_policy::drop_all);
        std::atomic<bool> fail = false;
        array_options options;
        options.test_hook = [&](const char* point, std::uint64_t)
        {
            if (std::string_view(point) == "index.scan_pair" && fail.exchange(false))
            {
                throw error(errc::unavailable, "interrupted final scan");
            }
            return false;
        };
        auto array = image.open(true, options);
        shora_fs fs(*array, "files", mode::mount);
        fs.enable_append_batching(true);
        fs.enable_staging(
            std::make_shared<memory_device>(
                std::make_shared<media_image>("stage", 16_MiB),
                std::make_shared<simulation_scheduler>()
            )
        );
        const byte_buffer patch(4_KiB, 0x62);
        auto expected = original;
        for (unsigned i = 0; i < edits; ++i)
        {
            const auto pos = 9_MiB + i * 8_KiB;
            std::ranges::copy(patch, std::span(expected).subspan(pos).begin());
            fs.write(target, pos, patch);
        }
        check((fs.work_counters().slices || fs.maintain()) && fs.work_counters().relocated == 8_MiB, "first GC move");
        fs.sync();
        if (edits == 2)
        {
            // A new transaction retires one of the two retained keys.
            expected.resize(9_MiB + 12_KiB);
            fs.truncate(target, expected.size());
            fs.sync();
        }
        check(fs.maintain() && fs.work_counters().relocated == 9_MiB && !fs.collections(), "move original prefix");
        const bool interrupt = edits == 1 || edits == 255;
        if (interrupt)
        {
            auto& scheduler = *image.metadata.scheduler;
            scheduler.plan = fault_plan{scheduler.events, fault_kind::crash_after, 0};
        }
        bool cut = false;
        try
        {
            const auto counters = fs.work_counters();
            const auto before = fs.tree_stats().nodes_read;
            check(fs.maintain() && !fs.collections(), "yield after moving retained keys");
            const auto reads = fs.tree_stats().nodes_read - before;
            const auto after = fs.work_counters();
            const bool overflow = edits > 256;
            check(after.gc_full_plans == counters.gc_full_plans + overflow, "full discovery only on fragment overflow");
            check(after.gc_fragment_plans == counters.gc_fragment_plans + !overflow, "lost exact fragment plan");
            check(after.gc_fragment_fallbacks == counters.gc_fragment_fallbacks + overflow, "missed fragment fallback");
            // This counts path lookups and the CoW publication as well
            // as discovery. The two-edit case retired one candidate.
            check(overflow ? reads >= 140 : reads <= (edits <= 65 ? 6 : 8) * edits + 12, "bounded fragment probes");
            // The foreground publication limit is 256 pairs. The tail
            // after the last patch also rewrites both of its checksum
            // slots, so it only fits behind at most 253 fragments.
            const auto bytes = expected.size() - edits * patch.size();
            check(edits > 254 ? after.relocated < bytes : after.relocated == bytes, "fragment publication budget");
            if (edits == 2)
            {
                check(fs.work_counters().gc_stale_hints == 1, "missed retired fragment");
                fail = true;
                rejects([&] { fs.maintain(); });
                check(!fail && !fs.collections(), "incomplete audit released source");
            }
            const auto moved = fs.tree_stats().nodes_read;
            check(fs.maintain() && fs.collections() == 1, "reset after rediscovery");
            check(fs.tree_stats().nodes_read >= moved + 140, "skipped independent final audit");
            check(fs.work_counters().relocated == bytes, "moved stale fragment");
            fs.sync();
        }
        catch (const power_cut_event&)
        {
            cut = true;
        }
        check(cut == interrupt, "missed GC fault");
        auto durable = image.fork(power_cut_policy::drop_all);
        durable.restart({0});
        auto replica = durable.open(false);
        shora_fs cold(*replica, "files", mode::check);
        check(cold.read(target, 0, original.size()) == expected, "lost split after cache and mirror loss");
    }
}

// One full publication is followed by a key that a foreground unlink
// invalidates. Recheck it only when its turn arrives, once, before reset.
void bounded_gc_hints()
{
    v9_rig rig({raid_layout::raid10, 4}, 10, 128_MiB, {4096, 1024, 1024, 0, 0});
    auto a = rig.create(6, 64_KiB);
    a->create_volume("files", 6);
    shora_fs fs(*a, "files", mode::format, 1024, 3);
    fs.write(fs.create("trash").ino, 0, byte_buffer(4_MiB, 1));
    fs.write(fs.create("first").ino, 0, byte_buffer(1_MiB, 2));
    fs.write(fs.create("second").ino, 0, byte_buffer(1_MiB, 3));
    fs.write(fs.create("stale").ino, 0, byte_buffer(1_MiB, 4));
    const auto last = fs.create("last").ino;
    fs.write(last, 0, byte_buffer(1_MiB, 5));
    const auto pad = fs.create("pad").ino;
    const byte_buffer zero(1_MiB);
    for (std::uint64_t pos = 0; pos < 31_MiB; pos += zero.size())
    {
        fs.write(pad, pos, zero);
    }
    fs.unlink("trash");
    fs.sync();
    fs.enable_append_batching(true);
    check(fs.maintain() && fs.work_counters().relocated == 1_MiB, "first hint window");
    fs.unlink("stale");
    check(fs.maintain() && fs.work_counters().relocated == 2_MiB, "second hint window");
    check(!fs.work_counters().gc_stale_hints, "probed beyond the publication budget");
    check(fs.maintain() && fs.collections() == 1, "complete a bounded hint sequence");
    const auto gc = fs.work_counters();
    check(gc.gc_resumed_slices == 2 && gc.gc_stale_hints == 1 && gc.relocated == 3_MiB, "deferred stale hint");
    fs.sync();
    auto cut = rig.fork(power_cut_policy::drop_all);
    cut.restart({0});
    auto recovered = cut.open(false);
    shora_fs cold(*recovered, "files", mode::check);
    check(!cold.lookup("stale") && cold.read(last, 0, 1_MiB) == byte_buffer(1_MiB, 5), "hint replay mismatch");
}

// At 95% live, 32 sealed sources can have only 2 MiB of garbage
// apiece. A worker must still be able to fund a bounded move and
// make progress before the next foreground sync.
void small_zone_writeback()
{
    constexpr auto zone = 64_MiB;
    constexpr auto offset = 37 * zone;
    v9_rig initial({raid_layout::raid10, 4}, 44, 1_GiB, {4096, 8192, 8192, 0, 0});
    const byte_buffer zero(8_MiB);
    const byte_buffer patch(64_KiB, 0x86);
    const byte_buffer guard(64_KiB, 0x53);
    std::uint64_t ino = 0;
    {
        auto array = initial.create(40);
        array->create_volume("files", 40);
        shora_fs fs(*array, "files", mode::format, 16384, 3);
        ino = fs.create("dense").ino;
        for (std::uint64_t pos = 0; pos < 38 * zone; pos += zero.size())
        {
            if (!pos)
            {
                auto first = zero;
                std::ranges::copy(guard, first.begin() + 2_MiB);
                fs.write(ino, pos, first);
            }
            else
            {
                fs.write(ino, pos, zero);
            }
        }
        for (unsigned i = 0; i < 32; ++i)
        {
            fs.write(ino, i * zone, std::span(zero).first(2_MiB));
        }
        fs.sync();
        const auto stats = fs.stats();
        check(stats.live == 38 * zone && stats.written == 39 * zone && stats.reserve == zone, "small-zone prefill");
    }
    for (bool interrupt : {false, true})
    {
        auto live = initial.fork(power_cut_policy::drop_all);
        auto array = live.open();
        shora_fs fs(*array, "files", mode::mount);
        fs.enable_append_batching(true);
        fs.enable_staging(
            std::make_shared<memory_device>(
                std::make_shared<media_image>("stage", 16_MiB),
                std::make_shared<simulation_scheduler>()
            )
        );
        for (std::size_t pos = 0; pos < 8_MiB; pos += patch.size())
        {
            fs.write(ino, offset + pos, patch);
        }
        auto& scheduler = *live.metadata.scheduler;
        if (interrupt)
        {
            scheduler.plan = fault_plan{scheduler.events, fault_kind::crash_after, 0};
        }
        bool cut = false;
        try
        {
            for (unsigned i = 0; i < 128 && fs.work_counters().resets < 4; ++i)
            {
                const auto before = fs.work_counters();
                check(fs.writeback_step(), "small-zone turn missed");
                const auto after = fs.work_counters();
                check(
                    after.slices == before.slices + 1 && after.relocated - before.relocated <= 8_MiB,
                    "small-zone collection exceeded one publication"
                );
            }
            check(
                fs.work_counters().resets == 4 && fs.staging_stats().dirty == 8_MiB,
                "relocation preempted the drain"
            );
            fs.sync();
            check(!fs.stats().blocking_gc && !fs.staging_stats().dirty, "small-zone sync required blocking GC");
        }
        catch (const power_cut_event&)
        {
            cut = true;
        }
        check(cut == interrupt, "small-zone relocation interruption missed");
        auto durable = live.fork(power_cut_policy::drop_all);
        durable.restart({0});
        auto replica = durable.open(false);
        shora_fs cold(*replica, "files", mode::check);
        check(cold.read(ino, 2_MiB, guard.size()) == guard, "small-zone GC lost a retained extent");
        check(cold.read(ino, offset, 8_MiB) == byte_buffer(8_MiB, cut ? 0 : 0x86), "small-zone recovery mismatch");
    }
}

// Eight dense sources each have 56 MiB left. Fragment the final
// 6 MiB of the first one so one foreground publication cannot finish it.
void late_pressure()
{
    constexpr auto zone = 64_MiB;
    constexpr auto offset = 17 * zone;
    v9_rig rig({raid_layout::raid10, 4}, 24, 512_MiB, {4096, 8192, 8192, 0, 0});
    const byte_buffer zero(8_MiB);
    const byte_buffer patch(64_KiB, 0x42);
    byte_buffer tail(6_MiB);
    {
        auto a = rig.create(20, 64_KiB);
        a->create_volume("files", 20);
        shora_fs fs(*a, "files", mode::format, 2048, 3);
        const auto ino = fs.create("late").ino;
        // Force one turn to expire between inodes. A later nonempty
        // tree must still contribute its sectors to the independent sum.
        fs.create("moved");
        for (unsigned i = 0; i < 320; ++i)
        {
            fs.create("empty-" + std::to_string(i));
        }
        const auto last = fs.create("last").ino;
        for (std::uint64_t pos = 0; pos < 18 * zone; pos += zero.size())
        {
            if (pos == zone - 8_MiB)
            {
                fs.write(ino, pos, std::span(zero).first(2_MiB));
                for (auto p = tail.size(); p; p -= 16_KiB)
                {
                    tail[p - 1] = static_cast<std::uint8_t>(p / 16_KiB);
                    fs.write(ino, zone - tail.size() + p - 16_KiB, std::span(tail).subspan(p - 16_KiB, 16_KiB));
                }
            }
            else if (pos + zero.size() == 18 * zone)
            {
                fs.write(last, 0, zero);
            }
            else
            {
                fs.write(ino, pos, zero);
            }
        }
        for (unsigned i = 0; i < 8; ++i)
        {
            fs.write(ino, i * zone, zero);
        }
        fs.sync();
    }
    enum class route
    {
        resume,
        change,
        fault,
        drop,
        sync
    };
    for (auto way : {route::resume, route::change, route::fault, route::drop, route::sync})
    {
        auto image = rig.fork(power_cut_policy::drop_all);
        bool armed = false;
        array_options options;
        options.test_hook = [&](const char* event, std::uint64_t)
        {
            if (armed && std::string_view(event) == "index.scan_pair")
            {
                armed = false;
                throw error(errc::unavailable, "interrupted reference audit");
            }
            return false;
        };
        auto a = image.open(true, options);
        shora_fs fs(*a, "files", mode::mount);
        const auto scratch = std::make_shared<memory_device>(
            std::make_shared<media_image>("stage", 16_MiB),
            std::make_shared<simulation_scheduler>()
        );
        fs.enable_append_batching(true);
        rejects([&] { fs.enable_staging(scratch, false, 255); });
        rejects([&] { fs.enable_staging(scratch, false, 65537); });
        fs.enable_staging(scratch, true, 256);
        for (std::size_t pos = 0; pos < 8_MiB; pos += patch.size())
        {
            fs.write(2, offset + pos, patch);
        }
        for (unsigned i = 0; i < 20 && !fs.work_counters().gc_audit_yields; ++i)
        {
            check(fs.writeback_step(), "missing audit turn");
        }
        const auto first = fs.work_counters();
        check(
            first.gc_audit_yields == 1 && !first.gc_audit_resumes && !first.resets && first.relocated == 56_MiB,
            "released before complete audit"
        );
        const auto wp = a->report_volume_zone("files", 0);
        check(wp.wp == wp.start + wp.capacity, "intermediate audit changed the source pointer");
        if (way == route::change)
        {
            fs.rename("late", "moved");
            check(fs.work_counters().gc_audit_invalidations == 1, "mutation retained the old audit");
        }
        if (way == route::fault)
        {
            armed = true;
            rejects([&] { fs.writeback_step(); });
            check(!armed && !fs.collections(), "interrupted scan released the source");
        }
        if (way == route::sync)
        {
            fs.sync();
            check(
                fs.work_counters().gc_audit_resumes == 1 && fs.collections() == 1,
                "foreground did not finish the audit"
            );
        }
        else if (way != route::drop)
        {
            fs.write(2, offset, patch);
            bool restarted = way == route::change || way == route::fault;
            for (unsigned i = 0; i < 8 && !fs.collections(); ++i)
            {
                auto before = fs.tree_stats().nodes_read;
                check(fs.writeback_step(), "missing resumed audit");
                check(fs.tree_stats().nodes_read - before <= 256, "audit exceeded the node budget");
                if (!i && restarted)
                {
                    check(!fs.collections() && fs.work_counters().gc_audit_yields == 2, "continued a discarded prefix");
                }
            }
            const auto now = fs.work_counters();
            check(
                now.gc_audit_resumes >= 3 && now.resets == 1 && !now.blocking_gc && now.gc_predictions == 1,
                "failed to release after complete audit"
            );
            fs.sync();
        }
        auto durable = image.fork(power_cut_policy::drop_all);
        durable.restart({0});
        auto replica = durable.open(false);
        shora_fs cold(*replica, "files", mode::check);
        check(cold.read(2, zone - tail.size(), tail.size()) == tail, "lost reference during GC audit");
        check(
            cold.read(2, offset, 8_MiB) == byte_buffer(8_MiB, way == route::drop ? 0 : patch.front()),
            "wrong overlay after audit"
        );
        const auto source = cold.lookup(way == route::change ? "moved" : "late");
        check(source && source->ino == 2, "lost replacement rename during audit");
        const auto last = cold.lookup("last");
        check(last && cold.read(last->ino, 0, zero.size()) == zero, "lost the last tree after empty inodes");
    }

    // Publish an unrelated edit before every worker turn. Each one discards
    // the partial audit, but must not hold up the reset and drain forever.
    {
        auto image = rig.fork(power_cut_policy::drop_all);
        auto a = image.open();
        shora_fs fs(*a, "files", mode::mount);
        const auto scratch = std::make_shared<memory_device>(
            std::make_shared<media_image>("stage", 16_MiB),
            std::make_shared<simulation_scheduler>()
        );
        fs.enable_append_batching(true);
        fs.enable_staging(scratch, true, 256);
        for (std::size_t pos = 0; pos < 8_MiB; pos += patch.size())
        {
            fs.write(2, offset + pos, patch);
        }
        for (unsigned i = 0; i < 40 && fs.staging_stats().dirty; ++i)
        {
            fs.rename(i % 2 ? "renamed" : "empty-0", i % 2 ? "empty-0" : "renamed");
            if (!fs.writeback_step())
            {
                // Below the measured threshold only old pages are due.
                std::this_thread::sleep_for(std::chrono::milliseconds(110));
                check(fs.writeback_step(), "missing worker turn between edits");
            }
        }
        const auto now = fs.work_counters();
        check(now.gc_audit_invalidations == 4 && now.gc_audit_yields == 4, "expected a bounded number of discards");
        check(now.resets == 1 && !now.blocking_gc, "steady edits starved the reset");
        check(!fs.staging_stats().dirty, "steady edits starved the drain");
        fs.sync();
        auto durable = image.fork(power_cut_policy::drop_all);
        durable.restart({0});
        auto replica = durable.open(false);
        shora_fs cold(*replica, "files", mode::check);
        check(cold.read(2, offset, 8_MiB) == byte_buffer(8_MiB, patch.front()), "wrong overlay after steady edits");
        check(cold.read(2, zone - tail.size(), tail.size()) == tail, "lost reference during steady edits");
    }

    for (unsigned failure = 0; failure < 3; ++failure)
    {
        auto image = rig.fork(power_cut_policy::drop_all);
        auto a = image.open();
        shora_fs fs(*a, "files", mode::mount);
        auto scratch = std::make_shared<simulation_scheduler>();
        fs.enable_append_batching(true);
        fs.enable_staging(std::make_shared<memory_device>(std::make_shared<media_image>("stage", 16_MiB), scratch));
        for (std::size_t pos = 0; pos < 8_MiB; pos += patch.size())
        {
            fs.write(2, offset + pos, patch);
        }
        for (unsigned i = 0; i < 6; ++i)
        {
            check(fs.writeback_step(), "missed late worker turn");
        }
        for (std::size_t pos = 8_MiB; pos < 10_MiB; pos += patch.size())
        {
            fs.write(2, offset + pos, patch);
        }
        const auto old = fs.work_counters();
        check(old.relocated == 48_MiB && fs.staging_stats().dirty == 10_MiB, "wrong late pressure geometry");
        if (failure == 1)
        {
            auto& scheduler = *image.metadata.scheduler;
            scheduler.plan = fault_plan{scheduler.events, fault_kind::crash_after, 0};
        }
        if (failure == 2)
        {
            scratch->plan = fault_plan{scratch->events, fault_kind::io_error};
        }
        bool interrupted = false;
        try
        {
            fs.write(2, offset + 10_MiB, patch);
        }
        catch (const power_cut_event&)
        {
            check(failure == 1, "unexpected late relocation cut");
            interrupted = true;
        }
        catch (const error& e)
        {
            check(failure == 2 && e.code == errc::io, "unexpected late write refusal");
            check(fs.read(2, offset, patch.size()) == patch, "pressure lost earlier staging");
            check(fs.read(2, offset + 10_MiB, patch.size()) == byte_buffer(patch.size()), "failed slot exposed");
            interrupted = true;
        }
        check(interrupted == (failure != 0), "missed late GC fault");
        if (failure != 1)
        {
            const auto now = fs.work_counters();
            check(
                now.gc_pressure_yields == 1 && now.slices == old.slices + 1 && !now.blocking_gc && !now.resets,
                "drain ran through a second collection under the writer guard"
            );
            check(now.relocated == 52_MiB && !fs.staging_stats().drained, "pressure bypassed the publication budget");
            check(fs.writeback_step() && fs.collections() == 1, "worker failed to finish the move");
            fs.sync();
            check(!fs.staging_stats().dirty && !fs.work_counters().blocking_gc, "late pressure blocked sync");
        }
        auto durable = image.fork(power_cut_policy::drop_all);
        durable.restart({0});
        auto replica = durable.open(false);
        shora_fs cold(*replica, "files", mode::check);
        check(cold.read(2, zone - tail.size(), tail.size()) == tail, "late GC lost a fragment");
        byte_buffer expected(10_MiB + patch.size(), failure == 1 ? 0 : patch.front());
        if (failure == 2)
        {
            std::fill(expected.begin() + 10_MiB, expected.end(), 0);
        }
        check(cold.read(2, offset, expected.size()) == expected, "wrong durable staged data after pressure");
    }
}

// Eight almost-live sources. After a fully funded drain the last
// 64 MiB reserve must still be able to hold the full 56 MiB victim.
// Fragment zone zero to require several independent publications.
void dense_writeback()
{
    constexpr auto zone = 64_MiB;
    constexpr auto offset = 17 * zone + 4_KiB;
    v9_rig rig({raid_layout::raid10, 4}, 24, 512_MiB, {4096, 8192, 8192, 0, 0});
    const byte_buffer zero(8_MiB);
    byte_buffer segment(zero);
    const byte_buffer patch(4_KiB, 0x42);
    const auto scratch = []
    {
        return std::make_shared<memory_device>(
            std::make_shared<media_image>("stage", 16_MiB),
            std::make_shared<simulation_scheduler>()
        );
    };
    {
        auto a = rig.create(20, 64_KiB);
        a->create_volume("files", 20);
        shora_fs fs(*a, "files", mode::format, 2048, 3);
        const auto ino = fs.create("dense").ino;
        for (std::uint64_t pos = 0; pos < 18 * zone; pos += zero.size())
        {
            segment[1_MiB] = static_cast<std::uint8_t>(1 + pos / zero.size());
            if (!pos)
            {
                // Keep the first live 2 MiB deliberately fragmented.
                // Reverse logical order precludes an adjacent merge.
                fs.write(ino, 0, std::span(segment).first(1_MiB));
                for (auto p = 3_MiB; p > 1_MiB; p -= 4_KiB)
                {
                    fs.write(ino, p - 4_KiB, std::span(segment).subspan(p - 4_KiB, 4_KiB));
                }
                fs.write(ino, 3_MiB, std::span(segment).subspan(3_MiB));
            }
            else
            {
                fs.write(ino, pos, pos < zone ? segment : zero);
            }
        }
        for (unsigned i = 0; i < 8; ++i)
        {
            fs.write(ino, i * 8_MiB, std::span(zero).first(1_MiB));
        }
        for (unsigned i = 1; i <= 5; ++i)
        {
            fs.write(ino, i * zone, zero);
        }
        fs.sync();
        {
            // Leave exactly 19 MiB beyond the best sealed victim
            // (71 MiB available, 52 MiB live). A 16 MiB burst would
            // leave room for one worker drain but lose its pressure
            // margin. Start on the first busy turn while loans fit.
            auto tight = rig.fork(power_cut_policy::drop_all);
            auto array = tight.open();
            shora_fs near(*array, "files", mode::mount);
            near.write(ino, zone + 8_MiB, std::span(zero).first(4_MiB));
            near.write(ino, 6 * zone, std::span(zero).first(5_MiB));
            near.sync();
            const auto space = near.stats();
            check(space.capacity - space.written == 71_MiB, "wrong pressure margin");
            near.enable_append_batching(true);
            near.enable_staging(scratch());
            for (unsigned pos = 0; pos < 8_MiB; pos += 64_KiB)
            {
                near.write(ino, 7 * zone + pos, std::span(zero).first(64_KiB));
            }
            check(!near.work_counters().slices, "pressure preempted worker");
            check(near.writeback_step() && near.work_counters().slices == 1, "missing worker pressure margin");
        }
        // Exercise a 4 MiB busy queue using a delayed 512 KiB sample.
        // Interrupt the early move with 15.5 MiB beyond the 56 MiB
        // victim (between the old 12 and full 20 MiB leads). Also
        // complete a tighter move leaving 16 MiB beyond the next
        // victim. An unchanged queue must drain instead of moving it.
        for (bool interrupt : {false, true})
        {
            auto image = rig.fork(power_cut_policy::drop_all);
            std::atomic<bool> delay = false;
            array_options options;
            options.stripe_cache_bytes = 0;
            options.test_hook = [&](const char* point, std::uint64_t)
            {
                if (std::string_view(point) == "ticket.written" && delay.exchange(false))
                {
                    // One wait guarantees a 4 MiB watermark regardless of host speed.
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
                return false;
            };
            auto array = image.open(true, options);
            shora_fs slow(*array, "files", mode::mount);
            slow.write(ino, 6 * zone, zero);
            if (!interrupt)
            {
                slow.write(ino, 8 * zone, std::span(zero).first(7_MiB + 512_KiB));
            }
            slow.sync();
            slow.enable_append_batching(true);
            slow.enable_staging(scratch());
            for (unsigned p = 0; p < 1_MiB; p += 8_KiB)
            {
                slow.write(ino, 7 * zone + p, patch);
            }
            delay = true;
            slow.sync();
            const auto space = slow.stats();
            check(!delay && slow.staging_stats().threshold == 4_MiB, "slow packed sample missed");
            const auto room = interrupt ? 71_MiB + 512_KiB : zone;
            check(space.capacity - space.written == room, "wrong slow queue pressure");
            const byte_buffer fresh(64_KiB, 0xc5);
            for (unsigned p = 0; p < 4_MiB; p += fresh.size())
            {
                slow.write(ino, offset + p, fresh);
            }
            check(slow.writeback_step() && slow.work_counters().slices == 1, "slow drain cut the GC lead");
            auto& scheduler = *image.metadata.scheduler;
            if (interrupt)
            {
                scheduler.plan = fault_plan{scheduler.events, fault_kind::crash_after, 0};
            }
            bool cut = false;
            try
            {
                for (unsigned i = 0; i < 32 && !slow.collections(); ++i)
                {
                    const auto before = slow.work_counters();
                    check(slow.writeback_step(), "slow queue lost worker progress");
                    const auto after = slow.work_counters();
                    check(
                        after.slices == before.slices + 1 && after.relocated - before.relocated <= 8_MiB,
                        "slow queue exceeded one worker publication"
                    );
                }
                check(slow.collections() == 1 && slow.staging_stats().dirty == 4_MiB, "slow queue lost its lead");
                check(slow.writeback_step() && slow.staging_stats().dirty < 4_MiB, "unchanged queue repeated GC");
                slow.sync();
                check(!slow.stats().blocking_gc && !slow.staging_stats().dirty, "slow queue forced blocking GC");
            }
            catch (const power_cut_event&)
            {
                cut = true;
            }
            check(cut == interrupt, "slow queue GC interruption missed");
            auto durable = image.fork(power_cut_policy::drop_all);
            durable.restart({0});
            auto replica = durable.open(false);
            shora_fs cold(*replica, "files", mode::check);
            check(cold.read(ino, 1_MiB, 1) == byte_buffer{1}, "slow queue GC lost a relocated extent");
            check(cold.read(ino, 7 * zone, 4_KiB) == patch, "slow queue GC lost a synced patch");
            check(cold.read(ino, offset, 4_MiB) == byte_buffer(4_MiB, cut ? 0 : 0xc5), "slow queue recovery mismatch");
        }
        // The best sealed source costs 56 MiB and we still have 80 MiB.
        // A complete 8 MiB backlog and another window fit without GC.
        fs.enable_append_batching(true);
        fs.enable_staging(scratch());
        // A late trigger used to count the bytes already drained in
        // this burst as part of a fresh window at every worker turn.
        // Every 64 sparse pages deterministically yield one 256 KiB pack.
        for (unsigned page = 0; page < 4096; ++page)
        {
            const auto pos = (6 + page / 2048) * zone + page % 2048 * 8_KiB;
            fs.write(ino, pos, std::span(zero).first(4_KiB));
            if (fs.staging_stats().dirty == 8_MiB)
            {
                check(fs.writeback_step() && fs.staging_stats().dirty < 8_MiB, "late evacuation stole a funded drain");
            }
        }
        fs.sync();
        check(!fs.work_counters().slices, "dense GC started without pressure");
        const auto s = fs.stats();
        check(s.live == 18 * zone && s.capacity - s.written == zone, "wrong dense test headroom");
    }
    const auto stable = rig.fork(power_cut_policy::drop_all);
    const auto verify = [&](const v9_rig& live, bool ack)
    {
        auto cut = live.fork(power_cut_policy::drop_all);
        cut.restart({0});
        array_options options;
        options.stripe_cache_bytes = 0;
        auto a = cut.open(false, options);
        shora_fs fs(*a, "files", mode::check);
        for (unsigned i = 0; i < 8; ++i)
        {
            segment[1_MiB] = static_cast<std::uint8_t>(1 + i);
            check(fs.read(2, i * 8_MiB, segment.size()) == segment, "dense copy lost durable bytes");
        }
        const auto actual = fs.read(2, offset, 16_MiB);
        const byte_buffer old(4_KiB);
        for (std::size_t pos = 0; pos < actual.size(); pos += 4_KiB)
        {
            const auto page = std::span(actual).subspan(pos, 4_KiB);
            const bool changed = ack && pos % 8_KiB == 0;
            check(std::ranges::equal(page, changed ? patch : old), "dense staged write lost or exposed");
        }
    };
    const auto fill_stage = [&](shora_fs& fs)
    {
        fs.enable_append_batching(true);
        fs.enable_staging(scratch());
        check(!fs.maintain(), "idle scan reclaimed a high-density victim");
        for (unsigned pos = 0; pos < 16_MiB; pos += 8_KiB)
        {
            fs.write(2, offset + pos, patch);
        }
        check(!fs.work_counters().slices, "admission preempted the worker");
    };
    // Pressure on a speculative GC read must not permanently fail the
    // mount. Hard I/O errors still stop the operation with all pages dirty.
    for (auto code : {errc::resource, errc::no_space, errc::io})
    {
        v9_rig image(stable);
        bool armed = false;
        array_options options;
        options.stripe_cache_bytes = 0;
        options.test_hook = [&](const char* point, std::uint64_t)
        {
            if (armed && std::string_view(point) == "read.issued")
            {
                armed = false;
                throw error(code, "injected GC read refusal");
            }
            return false;
        };
        auto a = image.open(true, options);
        shora_fs fs(*a, "files", mode::mount);
        fill_stage(fs);
        armed = true;
        bool failed = false;
        try
        {
            check(fs.writeback_step(), "lost worker turn after GC pressure");
        }
        catch (const error& e)
        {
            check(e.code == code, "wrong GC error");
            failed = true;
        }
        check(!armed && failed == (code == errc::io), "incorrect GC pressure handling");
        check((fs.staging_stats().dirty == 8_MiB) == failed, "incorrect fallback drain");
        fs.sync();
        verify(image, true);
    }
    // Race several guard acquisitions with the first requested turn.
    // A transient refusal must yield a drain. A hard read fault must
    // reach callers returning from the handoff and remain sticky.
    for (auto code : std::array<std::optional<errc>, 4>{{{}, errc::resource, errc::no_space, errc::io}})
    {
        using namespace std::chrono_literals;
        v9_rig image(stable);
        bool armed = false;
        array_options options;
        options.stripe_cache_bytes = 0;
        options.test_hook = [&](const char* point, std::uint64_t)
        {
            if (armed && std::string_view(point) == "read.issued")
            {
                armed = false;
                throw error(*code, "worker GC read refusal");
            }
            return false;
        };
        auto a = image.open(true, options);
        shora_fs fs(*a, "files", mode::mount);
        fill_stage(fs);
        armed = code.has_value();
        bool drained = false;
        unsigned errors = 0;
        {
            fs_maintenance owner(fs);
            const auto until = std::chrono::steady_clock::now() + 120s;
            std::array<std::future<bool>, 3> waiters;
            for (auto& call : waiters)
            {
                call = std::async(
                    std::launch::async,
                    [&]
                    {
                        try
                        {
                            const auto guard = owner.acquire();
                            const auto work = fs.work_counters();
                            // A previously started worker may have won
                            // the guard before any of the requests.
                            return (work.handoff_requests || work.slices || fs.staging_stats().drained)
                                   && (work.handoff_turns || work.handoff_timeouts || !work.handoff_requests);
                        }
                        catch (const error& e)
                        {
                            return e.code == errc::io && code == errc::io;
                        }
                    }
                );
            }
            for (auto& call : waiters)
            {
                check(call.get(), "dense pressure skipped the worker or lost a waiting caller");
            }
            while (!drained && errors < 2 && std::chrono::steady_clock::now() < until)
            {
                std::this_thread::sleep_for(1ms);
                try
                {
                    const auto guard = owner.acquire();
                    if (errors)
                    {
                        break;
                    }
                    drained = !fs.staging_stats().dirty;
                }
                catch (const error& e)
                {
                    check(e.code == errc::io && code == errc::io, "unexpected worker error");
                    ++errors;
                }
            }
        }
        check(!armed && (code == errc::io ? errors == 2 : drained), "stalled worker or swallowed error");
        const auto requests = fs.work_counters().handoff_requests;
        check(requests <= 1 && fs.work_counters().handoff_turns == requests, "unchanged queue requested extra turns");
        if (!code)
        {
            const auto gc = fs.work_counters();
            check(
                gc.slices > 1 && gc.proactive_resets == 1 && gc.relocated == 56_MiB && !gc.blocking_gc,
                "repeated dense evacuation without any new writes"
            );
        }
        if (errors)
        {
            check(fs.staging_stats().dirty == 8_MiB, "dirty data lost on worker failure");
            verify(image, false);
        }
        fs.sync();
        verify(image, true);
    }
    // An unchanged queue must still drain. That publication takes live
    // sectors from a different sealed zone, replacing the prediction
    // before the next worker decision.
    {
        v9_rig image(stable);
        auto a = image.open();
        shora_fs fs(*a, "files", mode::mount);
        fs.enable_append_batching(true);
        fs.enable_staging(scratch());
        constexpr auto alternate = 2 * zone + 8_MiB;
        for (unsigned pos = 0; pos < 16_MiB; pos += 8_KiB)
        {
            fs.write(2, alternate + pos, patch);
        }
        for (unsigned i = 0; i < 32 && !fs.collections(); ++i)
        {
            check(fs.writeback_step(), "missed first worker move");
        }
        check(fs.collections() == 1 && fs.staging_stats().dirty == 8_MiB, "premature dense drain");
        check(fs.work_counters().gc_predictions == 1, "absent prediction before alternate drain");
        check(fs.writeback_step() && fs.staging_stats().dirty < 8_MiB, "prediction preempted unchanged queue");
        for (unsigned pos = 0; pos < 16_MiB && fs.staging_stats().dirty < 8_MiB; pos += 8_KiB)
        {
            fs.write(2, alternate + pos, patch);
        }
        const auto before = fs.tree_stats().nodes_read;
        check(fs.writeback_step() && fs.tree_stats().nodes_read >= before + 512, "selection followed stale guess");
        check(
            fs.work_counters().gc_prediction_misses == 1 && !fs.work_counters().gc_prediction_matches,
            "wrong prediction survived selection"
        );
        fs.sync();
        auto durable = image.fork(power_cut_policy::drop_all);
        durable.restart({0});
        auto replica = durable.open(false);
        shora_fs cold(*replica, "files", mode::check);
        check(cold.read(2, alternate, patch.size()) == patch, "lost intervening writeback after forecast miss");
    }
    for (bool interrupt : {false, true})
    {
        // Replacing a staged page does not change dirty bytes. It is
        // new activity and must restore the lead after a completed move.
        v9_rig image(stable);
        auto a = image.open();
        shora_fs fs(*a, "files", mode::mount);
        fill_stage(fs);
        for (unsigned i = 0; i < 32 && !fs.collections(); ++i)
        {
            check(fs.writeback_step(), "no dense progress");
        }
        const auto old = fs.work_counters();
        check(old.resets == 1 && fs.staging_stats().dirty == 8_MiB, "initial move missing");
        check(old.gc_predictions == 1 && !old.gc_prediction_matches, "unavailable predicted selection");
        // Even a transaction between victims must leave the worker able
        // to resolve a logical position without reusing any old slot.
        fs.rename("dense", "renamed");
        fs.write(2, offset, patch);
        if (interrupt)
        {
            auto& scheduler = *image.metadata.scheduler;
            scheduler.plan = fault_plan{scheduler.events, fault_kind::crash_after, 0};
        }
        bool cut = false;
        try
        {
            const auto nodes = fs.tree_stats().nodes_read;
            check(fs.staging_stats().dirty == 8_MiB && fs.writeback_step(), "replacement stalled");
            check(fs.work_counters().slices == old.slices + 1, "replacement lost writeback lead");
            check(fs.tree_stats().nodes_read - nodes < 64, "predicted source required another full walk");
            check(
                fs.work_counters().gc_prediction_matches == 1 && !fs.work_counters().gc_prediction_misses
                    && fs.work_counters().gc_full_plans == old.gc_full_plans,
                "missed or rescanned predicted source"
            );
            auto before = fs.tree_stats().nodes_read;
            for (unsigned i = 0; i < 32 && fs.collections() < 2; ++i)
            {
                before = fs.tree_stats().nodes_read;
                check(fs.writeback_step(), "predicted move stalled");
            }
            check(fs.collections() == 2 && fs.staging_stats().dirty == 8_MiB, "predicted move stole drain");
            check(fs.tree_stats().nodes_read >= before + 512, "predicted victim skipped final audit");
            fs.sync();
        }
        catch (const power_cut_event&)
        {
            cut = true;
        }
        check(cut == interrupt, "missed interruption after prediction");
        verify(image, !cut);
    }
    const auto exercise = [&](v9_rig& image, std::optional<std::size_t> site)
    {
        auto a = image.open();
        shora_fs fs(*a, "files", mode::mount);
        fill_stage(fs);
        auto& scheduler = *image.metadata.scheduler;
        const auto start = scheduler.events;
        if (site)
        {
            scheduler.plan = fault_plan{start + *site, fault_kind::crash_after, 0};
        }
        for (unsigned i = 0; i < 32 && !fs.collections(); ++i)
        {
            const auto old = fs.work_counters();
            check(fs.writeback_step(), "no drain progress");
            const auto next = fs.work_counters();
            check(next.slices - old.slices <= 1 && next.relocated - old.relocated <= 8_MiB, "unbounded worker turn");
            check(next.slices > old.slices, "worker missed dense source");
            check(i || next.gc_extents - old.gc_extents >= 512, "fragmented relief limited by extent count");
        }
        const auto count = scheduler.events - start;
        const auto gc = fs.work_counters();
        check(
            gc.proactive_resets == 1 && gc.slices > 1 && gc.relocated == 56_MiB && !gc.blocking_gc,
            "no bounded early move"
        );
        check(fs.staging_stats().dirty == 8_MiB, "stage drained before sync");
        fs.sync();
        check(!fs.staging_stats().dirty && !fs.stats().blocking_gc, "dense drain forced synchronous GC");
        verify(image, true);
        return count;
    };
    v9_rig control(stable);
    const auto events = exercise(control, {});
    check(events > 0, "expected persistence events");
    for (auto site : {std::size_t{0}, events / 2, events - 1})
    {
        v9_rig image(stable);
        bool interrupted = false;
        try
        {
            exercise(image, site);
        }
        catch (const power_cut_event&)
        {
            interrupted = true;
        }
        check(interrupted, "dense GC interruption missed");
        verify(image, false);
    }
}

void temperature()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 44);
    stripe_array array(rig.metadata.create(), rig.devices, 40, 4096);
    array.create_volume("files", 40);
    shora_fs fs(array, "files", mode::format);
    const auto zone = fs.stats().capacity / 40;
    check(fs.stats().reserve == 4 * zone, "roomy volume reserves four zones");
    auto f = fs.create("age").ino;
    const byte_buffer page(4096, 77);
    fs.write(f, 0, page);
    for (unsigned i = 1; i <= 129; ++i)
    {
        fs.write(f, i * 64_KiB, page);
    }
    fs.write(f, 0, page);
    check(fs.stats().cooled_bytes == page.size() && !fs.stats().hot_bytes, "isolated overwrite cools");
    fs.write(f, 0, page);
    check(fs.stats().hot_bytes == page.size(), "recent repeat reheats");
    fs.unlink("age");
    while (fs.collect_batch())
    {
    }
    auto fresh = fs.create("dense").ino;
    for (unsigned i = 0; i < 38; ++i)
    {
        fs.write(fresh, i * zone, byte_buffer(zone, 22));
    }
    check(fs.stats().reserve == zone, "high occupancy reduces reserve");
    // At 95% the two half-live sources still fit in one destination.
    auto prior = fs.stats();
    fs.write(fresh, 0, byte_buffer(zone / 2, 13));
    fs.write(fresh, zone, byte_buffer(zone / 2, 14));
    check(fs.maintain(), "proactive pressure at 95 percent");
    auto compacted = fs.stats();
    check(
        compacted.resets == prior.resets + 2 && compacted.batches == prior.batches + 1
            && compacted.live == compacted.written && compacted.live * 100 == compacted.capacity * 95,
        "two-victim batch at 95 percent"
    );
    byte_buffer expected(zone, 22);
    std::ranges::fill(std::span(expected).subspan(zone / 2), 14);
    check(fs.read(fresh, zone / 2, zone) == expected, "live boundary after batch");
    fs.write(fresh, 3 * zone, byte_buffer(zone, 33));
    fs.write(fresh, 4 * zone, byte_buffer(zone / 2, 44));
    auto before = fs.stats();
    check(before.loans && before.reserve == zone / 2, "lend only reclaimable tail");
    check(fs.maintain() && fs.stats().reserve == zone, "loan returned");
    fs.truncate_zero(fresh);
    while (fs.collect_batch())
    {
    }
    check(fs.stats().reserve == 4 * zone && !fs.stats().written, "reserve recovers with free space");
}

// A stalled first reset must neither hold up unrelated foreground work nor
// let a second allocation take its band. Four logical bands and two spares.
void deferred_pressure(bool full_queue, bool fail, bool paced)
{
    using namespace std::chrono_literals;
    native_rig rig({raid_layout::mirror, 2}, 4096, 6);
    for (auto& m : rig.media)
    {
        m->geometry.max_open = paced ? 128 : 0;
        m->geometry.max_active = 0;
    }
    rig.restart();
    std::promise<std::uint32_t> entered;
    std::promise<void> release;
    auto resume = release.get_future();
    array_options options;
    options.pace_resets = paced;
    options.deferred_reset_limit = full_queue ? 1 : 8;
    options.threads = 1;
    options.schedule_reclamation = true;
    options.test_hook = [&](std::string_view point, std::uint64_t band)
    {
        if (point == "reset.deferred" && resume.valid())
        {
            entered.set_value(static_cast<std::uint32_t>(band));
            require(resume.wait_for(10s) == std::future_status::ready && !fail, errc::io, "injected reset failure");
            resume.get();
        }
        return false;
    };
    const byte_buffer old(112_KiB, 1);
    const byte_buffer fresh(112_KiB, 2);
    {
        stripe_array array(rig.metadata.create(), rig.devices, 4, 4096, false, options);
        array.create_volume("v", 4);
        auto lease = array.acquire_volume("v");
        for (unsigned i = 0; i < 3; ++i)
        {
            array.append_volume("v", i, old, lease);
        }
        array.flush();
        array.reset_volume_zones("v", std::array{0U}, lease);
        auto first = entered.get_future();
        check(first.wait_for(5s) == std::future_status::ready, "worker received first release");
        auto held = first.get();
        const auto initial = array.concurrency_stats();
        if (full_queue)
        {
            check(
                initial.reset_urgent == static_cast<unsigned>(paced) && !initial.reset_graces
                    && !initial.reset_delay_ns,
                "full queue skips the foreground grace"
            );
        }
        else if (paced)
        {
            check(
                !initial.reset_urgent && initial.reset_graces <= 1
                    && (initial.reset_graces > 0) == (initial.reset_delay_ns > 0),
                "spare capacity permits only a bounded grace"
            );
        }
        check(
            array.gc_band_budget(4) == 1 && array.concurrency_stats().reserve_limits == 1,
            "outstanding retirement protects physical foreground headroom"
        );
        array.append_volume("v", 0, fresh, lease);
        array.flush();
        check(array.read_volume("v", 0, 28) == fresh, "new generation readable during physical reset");
        check(rig.devices[0]->report_zone(held).wp == old.size(), "unrelated reclaim skips quarantine");
        // Crash after the next generation was acknowledged but before
        // the first command for its predecessor. Recovery must discard the
        // queue, preserve the acknowledged band and clean the orphan.
        {
            auto image = [&]
            {
                const std::scoped_lock frozen(rig.metadata.scheduler->mutex);
                return rig.fork(power_cut_policy::drop_all);
            }();
            stripe_array recovered(checkpoint_store::assemble(image.metadata.devices), image.devices);
            auto view = recovered.acquire_volume("v");
            recovered.append_volume("v", 3, old, view);
            recovered.flush();
            check(
                recovered.read_volume("v", 0, 28) == fresh
                    && recovered.read_volume("v", recovered.report_volume_zone("v", 3).start, 28) == old,
                "power cut with a quarantined predecessor"
            );
        }
        auto next = std::async(
            std::launch::async,
            [&]
            {
                array.reset_volume_zones("v", std::array{1U}, lease);
                array.append_volume("v", 1, fresh, lease);
            }
        );
        auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!array.concurrency_stats().reset_waits && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(1ms);
        }
        auto waiting = array.concurrency_stats();
        release.set_value();
        check(
            waiting.reset_waits && !waiting.resets_done && waiting.resets_queued == (full_queue ? 1U : 2U),
            "queue limit or reserved-spare backpressure"
        );
        if (fail)
        {
            rejects([&] { next.get(); });
            rejects([&] { array.drain_resets(); });
            rejects([&] { array.close(); });
            auto stats = array.concurrency_stats();
            check(!array.writable() && stats.resets_failed == 1 && !stats.resets_done, "failed reset poisons array");
        }
        else
        {
            next.get();
            array.close();
            check(array.gc_band_budget(4) == 4, "soft physical reserve relaxes after drain");
            auto stats = array.concurrency_stats();
            check(
                stats.resets_done == 2 && stats.reset_peak == waiting.resets_queued && stats.reset_wait_ns
                    && stats.reset_service_ns && !stats.inline_resets,
                "clean close drains bounded FIFO"
            );
        }
    }
    rig.restart();
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
    auto lease = array.acquire_volume("v");
    check(array.read_volume("v", 0, 28) == fresh, "released worker cannot reset reused data");
    if (fail)
    {
        array.append_volume("v", 1, fresh, lease);
        array.flush();
    }
    check(array.read_volume("v", array.report_volume_zone("v", 1).start, 28) == fresh, "reclaimed after recovery");
}

void adjacent_barriers()
{
    temp_directory dir;
    auto path = (dir.path / "barrier").string();
    auto file = file_device::create(path, 64_KiB);
    const byte_buffer pattern(4096, 81);
    file->write(0, pattern);
    const auto initial = file->flush_count();
    std::vector<std::future<void>> callers;
    callers.reserve(8);
    for (unsigned i = 0; i < 8; ++i)
    {
        callers.push_back(std::async(std::launch::async, [&] { file->flush_adjacent(); }));
    }
    for (auto& caller : callers)
    {
        caller.get();
    }
    check(file->flush_count() == initial + 1 && file->merged_flushes() == 7, "one fsync covers adjacent callers");

    // Deliver an old completion *after* another write. Its issue mark
    // precedes that write, so another fsync remains mandatory.
    auto old = file->begin_flush();
    check(::fsync(file->descriptor()) == 0, "delayed flush fixture");
    file->write(4096, pattern);
    file->end_flush(old, true);
    file->flush_adjacent();
    check(file->flush_count() == initial + 3 && file->merged_flushes() == 7, "late completion cannot hide new data");
    file->write(8192, pattern);
    file->write_data_sync(12288, pattern);
    file->flush_adjacent();
    check(file->flush_count() == initial + 4, "range FUA cannot certify earlier writes");

    // Even a newer success cannot undo an injected writeback failure.
    file->write(16384, pattern);
    auto failed = file->begin_flush();
    file->flush();
    file->end_flush(failed, false);
    rejects([&] { file->flush_adjacent(); });
    rejects([&] { file->flush(); });
    file.reset();
    auto reopened = file_device::open(path, true);
    reopened->flush_adjacent();
    check(reopened->merged_flushes() == 0 && reopened->read(4096, 4096) == pattern, "reopen forgets coverage");
}

// Hold the first submission in the worker. While it is stalled we can
// deterministically fill the bounded queue and park two barrier callers.
void early_writeback(bool fail)
{
    using namespace std::chrono_literals;
    temp_directory dir;
    const auto path = (dir.path / "early").string();
    std::promise<void> entered;
    std::promise<void> release;
    auto resume = release.get_future();
    auto file = file_device::create(path, 2_MiB);
    file->start_writeback(
        [&]
        {
            if (resume.valid())
            {
                entered.set_value();
                require(resume.wait_for(10s) == std::future_status::ready, errc::io, "writeback timeout");
                resume.get();
                require(!fail, errc::io, "injected writeback submission failure");
            }
        }
    );
    rejects([&] { file->start_writeback(); });
    rejects([&] { file->hint_writeback(2_MiB, 4096); });
    const byte_buffer data(256_KiB, 0xdd);
    const byte_buffer page(4096, 0xee);
    auto mark = file->flush_mark();
    file->write(0, data);
    file->hint_writeback(0, data.size());
    check(entered.get_future().wait_for(10s) == std::future_status::ready, "payload starts before any barrier");
    for (unsigned i = 0; i < 33; ++i)
    {
        const auto offset = 1_MiB + i * 16_KiB;
        file->write(offset, page);
        file->hint_writeback(offset, page.size());
        if (i == 0)
        {
            file->write(offset + 4096, page);
            file->hint_writeback(offset + 4096, page.size());
        }
    }
    check(file->writeback_counters().dropped == 1, "adjacent hints coalesce before overflow");
    std::array<flush_sample, 2> samples{};
    auto submit = [&](unsigned slot)
    { return std::async(std::launch::async, [&, slot] { file->flush_data(true, true, &samples[slot]); }); };
    auto first = submit(0);
    auto second = submit(1);
    const auto blocked =
        first.wait_for(10ms) == std::future_status::timeout && second.wait_for(10ms) == std::future_status::timeout;
    const auto before = file->flush_mark();
    release.set_value();
    check(blocked && before == mark, "a pending hint cannot issue a persistence ticket");
    if (fail)
    {
        rejects([&] { first.get(); });
        rejects([&] { second.get(); });
        rejects([&] { file->flush(); });
        rejects([&] { file->write_data_sync(0, page); });
        rejects([&] { file->hint_writeback(0, page.size()); });
        check(file->flush_count() == 0 && !file->flushed_since(mark), "failed worker fences both callers");
        file.reset();
        auto fresh = file_device::open(path, true);
        fresh->flush_adjacent();
        check(fresh->flush_count() == 1, "new handle cannot reuse failed barrier");
        return;
    }
    first.get();
    second.get();
    const auto stats = file->writeback_counters();
    check(
        stats.calls == 33 && stats.bytes == data.size() + 33 * page.size() && stats.submit_ns,
        "accepted ranges drained once"
    );
    const auto& leader = samples[samples.front().merged ? 1 : 0];
    const auto& follower = samples[samples.front().merged ? 0 : 1];
    check(
        !leader.merged && leader.worker_ns && leader.prior_ns && leader.submit_ns && leader.wait_ns && leader.fsync_ns,
        "separate submission, writeback and fsync"
    );
    check(
        follower.merged && follower.lock_ns && !follower.worker_ns && !follower.prior_ns && !follower.submit_ns
            && !follower.wait_ns && !follower.fsync_ns,
        "follower only waits for coverage"
    );
    check(file->flush_count() == 1 && file->flushed_since(mark), "only fsync certifies hints");
    mark = file->flush_mark();
    file->write(0, page);
    file->hint_writeback(0, page.size());
    file->flush_data(false, false, &samples.front());
    const auto& plain = samples.front();
    check(
        !plain.merged && !plain.lock_ns && !plain.prior_ns && !plain.submit_ns && !plain.wait_ns && plain.fsync_ns
            && file->flushed_since(mark),
        "unmerged flush clears prior sample and skips probe"
    );
    file.reset();
    auto reader = file_device::open(path);
    rejects([&] { reader->start_writeback(); });
    check(
        reader->read(1_MiB + 32 * 16_KiB, page.size()) == page && reader->read(0, page.size()) == page,
        "overflow and later overwrite survive reopen"
    );
}

// Replace the disposable descriptor with a pipe. Linux refuses both
// sync_file_range and fsync. Restore the file and check the sticky error before close.
void failed_barrier(bool probe)
{
    temp_directory dir;
    auto file = file_device::create((dir.path / "probe").string(), 64_KiB);
    file->write(0, byte_buffer(4096, 1));
    const int fd = file->descriptor();
    const int saved = ::dup(fd);
    int ends[2]{};
    check(saved >= 0 && ::pipe(ends) == 0 && ::dup2(ends[1], fd) == fd, "probe failure fixture");
    ::close(ends[0]);
    ::close(ends[1]);
    flush_sample sample;
    rejects([&] { file->flush_data(true, probe, &sample); });
    check(::dup2(saved, fd) == fd, "restore descriptor");
    ::close(saved);
    check(
        !sample.fsync_ns && !file->flush_count() && !file->flushed_since(0),
        "failed probe or fsync cannot certify data"
    );
    rejects([&] { file->flush_adjacent(); });
    rejects([&] { file->flush(); });
}

void scheduled_devices()
{
    temp_directory scratch;
    const auto path = (scratch.path / "member").string();
    const physical_geometry g{4096, 32, 32, 0, 0};
    const byte_buffer pattern(4096, 76);
    {
        auto file = file_device::create((scratch.path / "journal").string(), 64_KiB);
        file->write(0, pattern);
        auto mark = file->flush_mark();
        file->write_data_sync(4096, pattern);
        check(
            file->flushed_since(mark) == (file->range_writes() == 0),
            "only the fallback fsync covers an unrelated write"
        );
        file->end_write(4096, false);
        rejects([&] { file->write_data_sync(8192, pattern); });
        rejects([&] { file->flush(); });
        check(!file->flushed_since(mark), "a failed publication invalidates earlier marks");
    }
    const std::array group{3U, 0U, 2U};
    {
        auto member = file_zoned_device::create(path, g, 4, 1_MiB);
        for (unsigned i = 0; i < 4; ++i)
        {
            member->write(i * 128_KiB, pattern);
        }
        member->flush();
    }
    // Two label pages and the conventional area precede two slots per
    // physical pointer. Preserve zone 0 as it was before the batch.
    const auto pointer = 8_KiB + 1_MiB;
    const auto prior = file_device::open(path)->read(pointer, 8_KiB);
    {
        auto member = file_zoned_device::open(path, true);
        auto count = member->flush_count();
        rejects([&] { member->reset_zones(std::array{0U, 4U}); });
        rejects([&] { member->reset_zones(std::array{0U, 0U}); });
        check(member->report_zone(0).wp == 4096 && member->flush_count() == count, "validate before pointer edits");
        member->reset_zones(group);
        check(member->flush_count() == count + 2, "three physical resets share both barriers");
    }
    {
        auto member = file_zoned_device::open(path, true, true);
        for (auto i : group)
        {
            check(member->report_zone(i).state == zone_state::empty, "durable group reset");
        }
        check(member->read(128_KiB, 4096) == pattern && member->report_zone(1).wp == 4096, "unrelated zone survives");
        auto meta = member->metadata();
        check(meta->flush_domain() == member->flush_domain(), "shared checkpoint flush domain");
        auto count = member->flush_count();
        meta->write_fua(0, pattern);
        check(member->range_writes() + member->flush_count() - count == 1, "one FUA or conservative fallback");
        rejects([&] { meta->write_fua(1_MiB, pattern); });
    }
    check(file_zoned_device::open(path)->metadata()->read(0, 4096) == pattern, "reopen range FUA");
    // Model a crash with only two of three new pointer records durable.
    file_device::open(path, true)->write_durable(pointer, prior);
    {
        rejects([&] { file_zoned_device::open(path, false, false, false, {.early = true}); });
        auto member = file_zoned_device::open(path, true, true, true, {.early = true, .probe = true});
        check(
            member->report_zone(0).wp == 4096 && !member->report_zone(3).wp && !member->report_zone(2).wp,
            "partial physical group after pointer loss"
        );
        auto count = member->flush_count();
        member->reset_zones(group);
        check(
            member->flush_count() == count + 1 && member->merged_flushes() == 1,
            "reopen covers pre-reset data but the new pointers still flush"
        );
        std::vector<file_zoned_device::write_sample> samples;
        member->observe_writes([&](auto sample) { samples.push_back(sample); });
        rejects([&] { member->write(4096, pattern); });
        member->write(0, byte_buffer(4096, 92));
        check(
            samples.size() == 1 && samples[0].begin <= samples[0].locked && samples[0].locked < samples[0].published
                && samples[0].published < samples[0].written,
            "sample one successful pointer publication and payload"
        );
        member->observe_writes({});
        flush_sample timed;
        member->measure_flush(timed);
        check(
            timed.fsync_ns && timed.submit_ns && member->writeback_counters().bytes == 4096,
            "only payload hinted on pointer retry"
        );
        member->measure_flush(timed);
        check(timed.merged && !timed.fsync_ns, "no probe after covering flush");
        check(
            member->flush_count() == count + 2 && member->merged_flushes() == 2,
            "new generation needs a fresh data barrier"
        );
    }
    auto recovered = file_zoned_device::open(path);
    check(
        recovered->read(0, 4096) == byte_buffer(4096, 92) && recovered->read(128_KiB, 4096) == pattern,
        "group retry permits reuse without disturbing a neighbor"
    );
}

// Four logical bands, two additional bands for reuse and two remap spares.
// Stall two successive groups to observe the change in physical GC budget.
void scheduled_reserve()
{
    using namespace std::chrono_literals;
    native_rig rig({raid_layout::mirror, 2}, 4096, 8);
    for (auto& m : rig.media)
    {
        m->geometry.max_open = m->geometry.max_active = 0;
    }
    rig.restart();
    std::array<std::promise<void>, 2> started;
    std::array<std::promise<void>, 2> release;
    unsigned calls = 0;
    array_options options;
    options.deferred_reset_limit = 3;
    options.schedule_reclamation = true;
    options.test_hook = [&](std::string_view point, std::uint64_t)
    {
        if (point == "reset.deferred")
        {
            auto i = calls++;
            started.at(i).set_value();
            require(
                release.at(i).get_future().wait_for(10s) == std::future_status::ready,
                errc::io,
                "retirement gate timed out"
            );
        }
        return false;
    };
    stripe_array array(rig.metadata.create(), rig.devices, 4, 4096, false, options);
    array.create_volume("v", 4);
    auto lease = array.acquire_volume("v");
    const byte_buffer data(112_KiB, 26);
    for (unsigned i = 0; i < 4; ++i)
    {
        array.append_volume("v", i, data, lease);
    }
    array.flush();
    const std::array group{0U, 1U, 2U};
    for (unsigned pass = 0; pass < 2; ++pass)
    {
        array.reset_volume_zones("v", group, lease);
        check(started[pass].get_future().wait_for(5s) == std::future_status::ready, "scheduled group started");
        check(array.gc_band_budget(4) == (pass ? 1U : 3U), "a stall grows the physical cushion");
        if (pass)
        {
            release[pass].set_value();
            break;
        }
        array.append_volume("v", 0, data, lease);
        array.append_volume("v", 1, data, lease);
        auto final = std::async(std::launch::async, [&] { array.append_volume("v", 2, data, lease); });
        auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!array.concurrency_stats().reset_waits && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(1ms);
        }
        auto waited = array.concurrency_stats().reset_waits;
        release[pass].set_value();
        final.get();
        check(waited, "new writes never consume reserved spares");
        array.flush();
    }
    array.drain_resets();
    const auto stats = array.concurrency_stats();
    check(
        stats.reset_groups == 2 && stats.resets_done == 6 && array.gc_band_budget(4) == 4,
        "group completion releases soft reserve"
    );
}

void limited_release()
{
    // A group containing even one partial band must free its physical
    // resources synchronously. Full bands alone can use the paced FIFO.
    native_rig rig({raid_layout::mirror, 2}, 4096, 8);
    array_options options;
    options.deferred_reset_limit = 4;
    options.schedule_reclamation = true;
    options.pace_resets = true;
    stripe_array array(rig.metadata.create(), rig.devices, 4, 4096, false, options);
    array.create_volume("v", 4);
    auto lease = array.acquire_volume("v");
    const byte_buffer full(112_KiB, 43);
    array.append_volume("v", 0, full, lease);
    array.append_volume("v", 1, byte_buffer(64_KiB, 71), lease);
    array.reset_volume_zones("v", std::array{0U, 1U}, lease);
    auto before = array.concurrency_stats();
    check(!before.resets_queued && before.inline_resets >= 2, "one partial band forces the whole group inline");
    array.append_volume("v", 0, full, lease);
    array.reset_volume_zones("v", std::array{0U}, lease);
    array.drain_resets();
    auto after = array.concurrency_stats();
    check(after.resets_done == 1 && after.resets_queued == 1, "limited full band can retire asynchronously");
    array.close();
}

void scheduled_backlog(bool fail)
{
    using namespace std::chrono_literals;
    native_rig rig({raid_layout::mirror, 2}, 4096, 8);
    for (auto& m : rig.media)
    {
        m->geometry.max_open = m->geometry.max_active = 0;
    }
    rig.restart();
    std::promise<void> started;
    std::promise<void> release;
    auto gate = release.get_future();
    bool near = false;
    array_options options;
    options.deferred_reset_limit = 4;
    options.schedule_reclamation = true;
    options.pace_resets = true;
    std::vector<array_options::reset_event> events;
    options.reset_observer = [&](auto event) { events.push_back(event); };
    options.test_hook = [&](std::string_view point, std::uint64_t)
    {
        if (point == "reset.deferred" && gate.valid())
        {
            started.set_value();
            require(gate.wait_for(10s) == std::future_status::ready, errc::io, "reset gate timed out");
            gate.get();
        }
        else if (point == "reset.deferred" && fail)
        {
            throw error(errc::io, "second retirement failed after priority handoff");
        }
        return point == "checkpoint.near" && near;
    };
    stripe_array array(rig.metadata.create(), rig.devices, 4, 4096, false, options);
    array.create_volume("v", 4);
    auto lease = array.acquire_volume("v");
    const byte_buffer data(112_KiB, 26);
    for (unsigned i = 0; i < 4; ++i)
    {
        array.append_volume("v", i, data, lease);
    }
    array.flush();
    array.reset_volume_zones("v", std::array{0U, 1U}, lease);
    check(started.get_future().wait_for(5s) == std::future_status::ready, "first reset group blocked");
    array.reset_volume_zones("v", std::array{2U, 3U}, lease);
    near = true;
    array.append_volume("v", 0, data, lease, true);
    auto waiting = array.concurrency_stats();
    auto drain = std::async(std::launch::async, [&] { array.drain_resets(); });
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!array.concurrency_stats().reset_waits && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(1ms);
    }
    const bool blocked = array.concurrency_stats().reset_waits > 0;
    release.set_value();
    if (fail)
    {
        rejects([&] { drain.get(); });
    }
    else
    {
        drain.get();
    }
    auto completed = array.concurrency_stats();
    check(blocked && completed.reset_urgent == 1, "waiting drain takes priority on second dispatch");
    check(
        events.size() == (fail ? 2U : 4U) && events[0].started != std::chrono::steady_clock::time_point{}
            && events[0].started == events[1].started,
        "one service interval per completed group"
    );
    if (fail)
    {
        check(
            !array.writable() && completed.resets_done == 2 && completed.resets_failed == 1,
            "failed second group stays quarantined"
        );
        rejects([&] { array.flush(); });
        return;
    }
    check(
        events[2].started >= events[0].started + std::chrono::nanoseconds(events[0].service_ns),
        "FIFO service times do not overlap"
    );
    check(waiting.resets_queued == 4 && !waiting.resets_done && !waiting.early_checkpoints, "backlog defers fold");
    array.append_volume("v", 1, data, lease, true);
    auto stats = array.concurrency_stats();
    check(stats.reset_groups == 2 && stats.early_checkpoints == 1, "fold resumes after distinct groups drain");
    array.close();
}

void scheduled_checkpoint()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 6);
    for (auto& m : rig.media)
    {
        m->geometry.capacity_blocks = 32;
    }
    rig.restart();
    array_options options;
    options.schedule_reclamation = true;
    options.journal_bytes = 4_MiB;
    std::array<std::uint64_t, 2> data_ns{};
    options.data_flush_observer = [&](std::size_t slot, std::uint64_t queued, std::uint64_t service)
    { data_ns.at(slot) += queued + service; };
    stripe_array array(rig.metadata.create(), rig.devices, 4, 64_KiB, false, options);
    array.create_volume("v", 4);
    auto lease = array.acquire_volume("v");
    // A full stripe exercises both data queues. The following partial
    // stripes fill the replicated tail journal.
    array.append_volume("v", 1, byte_buffer(64_KiB, 27), lease, true);
    for (unsigned i = 0; i < 48 && !array.concurrency_stats().early_checkpoints; ++i)
    {
        array.append_volume("v", 0, byte_buffer(60_KiB, 42), lease, true);
        array.reset_volume_zones("v", std::array{0U}, lease);
    }
    check(array.concurrency_stats().early_checkpoints == 1, "ordinary commit folded a near-full ring");
    check(data_ns[0] && data_ns[1], "data barrier traces both written members");
    array.close();
}

enum class scenario
{
    paced,
    scheduled,
    deferred,
    packs,
    sliced,
    assisted,
    partial,
    partial_pack,
    dense,
    pipeline,
    batch,
    loan
};

// Interrupt a multi-pack move, a shared two-victim publication, and
// evacuation with half of the last empty zone borrowed by the writer.
void gc_cuts(scenario which)
{
    const bool pipeline = which == scenario::pipeline;
    const bool sliced = which == scenario::sliced;
    const bool packed = which == scenario::partial_pack;
    const bool partial = which == scenario::partial || packed;
    const bool dense = which == scenario::dense;
    const bool assisted = which == scenario::assisted || partial || dense;
    const bool small = !pipeline && !sliced && which != scenario::packs;
    const bool paced = which == scenario::paced;
    const bool scheduled = paced || which == scenario::scheduled;
    const bool deferred = scheduled || which == scenario::deferred;
    const bool loan = which == scenario::loan;
    const unsigned count = loan || assisted ? 20 : 4;
    const unsigned sectors = dense ? 40 : partial ? 64 : small ? 32 : sliced ? 768 : 512;
    native_rig base({raid_layout::mirror, 2}, 4096, count + 3);
    for (auto& m : base.media)
    {
        m = std::make_shared<zoned_media_image>(
            m->data->identity,
            physical_geometry{
                4096,
                sliced  ? 1024U
                : dense ? 64U
                        : sectors,
                sectors,
                0,
                0
            },
            count + 3
        );
    }
    base.restart();
    const byte_buffer old(sliced ? 1536_KiB : 64_KiB, 0x31);
    const byte_buffer hot(old.size(), 0x55);
    byte_buffer cold(std::size_t{sectors} * 4096 - old.size(), 0xa7);
    if (dense)
    {
        std::fill_n(cold.begin(), 48_KiB, 0xa5);
    }
    byte_buffer filler(sliced ? 4_MiB : (std::size_t{count} - 3) * sectors * 4096, 0x7e);
    auto again = hot;
    std::fill_n(again.begin(), 64_KiB, 0x1f);
    if (packed)
    {
        std::fill_n(again.begin() + 32_KiB, 4_KiB, 0x55);
    }
    {
        stripe_array array(base.metadata.create(), base.devices, count, pipeline || dense ? 16_KiB : 64_KiB);
        array.create_volume("files", count);
        shora_fs fs(array, "files", mode::format);
        fs.write(fs.create("hot").ino, 0, old);
        const auto owner = fs.create("cold").ino;
        if (dense)
        {
            fs.write(owner, 48_KiB, std::span(cold).subspan(48_KiB));
            fs.write(owner, 0, std::span(cold).first(48_KiB));
        }
        else
        {
            fs.write(owner, 0, cold);
        }
        fs.write(fs.create("filler").ino, 0, filler);
        fs.write(2, 0, hot);
        if (partial)
        {
            // Leave a 32 KiB tail and 64 KiB live on a 256 KiB source.
            fs.write(2, 0, hot);
            fs.write(2, 0, hot);
            fs.write(2, 0, std::span(hot).first(32_KiB));
        }
        else if (dense)
        {
            for (auto offset : {0_KiB, 160_KiB})
            {
                fs.write(4, offset, std::span(hot).first(48_KiB));
                std::ranges::fill(std::span(filler).subspan(offset, 48_KiB), 0x55);
            }
        }
        else if (small)
        {
            fs.write(4, 0, hot);
            std::ranges::copy(hot, filler.begin());
        }
        if (loan)
        {
            fs.write(4, filler.size() - hot.size(), hot);
            std::ranges::copy(hot, filler.end() - hot.size());
            check(fs.stats().loans == 1 && fs.stats().reserve == 64_KiB, "cut base borrowed reserve");
        }
        fs.sync();
        array.close();
    }
    auto exercise = [&](native_rig& rig, unsigned& ack, std::optional<fault_plan> plan)
    {
        array_options options;
        options.deferred_reset_limit = paced ? 8 : deferred ? 2 : 0;
        options.pace_resets = paced;
        options.schedule_reclamation = scheduled;
        bool near = false;
        options.test_hook = [&](std::string_view point, std::uint64_t) { return point == "checkpoint.near" && near; };
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices, options);
        shora_fs fs(array, "files", mode::mount);
        cache_rig tier(8);
        fs.configure_cache(64_KiB, true, tier.cache);
        fs.cache_file(3, select::pin, 0, 64_KiB);
        tier.media->online = false;
        auto& scheduler = *rig.metadata.scheduler;
        auto start = scheduler.events;
        if (plan)
        {
            plan->event += start;
            scheduler.plan = plan;
        }
        if (assisted)
        {
            fs.enable_append_batching(true);
            if (partial || dense)
            {
                fs.enable_staging(
                    std::make_shared<memory_device>(
                        std::make_shared<media_image>("stage", dense ? 16_MiB : 1_MiB),
                        std::make_shared<simulation_scheduler>()
                    )
                );
            }
        }
        else if (small)
        {
            check(fs.maintain(), "proactive evacuation");
            if (deferred)
            {
                // Logical acknowledgement precedes both faultable member
                // resets. Drain before further I/O for repeatable event IDs.
                ack = 1;
                array.drain_resets();
                const auto stats = array.concurrency_stats();
                check(
                    stats.resets_done == 2 && stats.reset_groups == (scheduled ? 1U : 2U),
                    "both releases completed in the expected groups"
                );
            }
            check(fs.stats().proactive_resets == (loan ? 1U : 2U), "proactive reset count");
        }
        else if (sliced)
        {
            fs.enable_append_batching(true);
            check(fs.maintain() && fs.stats().yields == 1 && !fs.collections(), "yield before releasing source");
            fs.sync();
            check(fs.read(3, 0, cold.size()) == cold, "foreground read spans a published prefix and live source");
            check(fs.maintain() && fs.collections() == 1 && fs.stats().slices == 2, "resume from published mappings");
        }
        else
        {
            if (pipeline)
            {
                fs.enable_append_batching(true);
            }
            check(fs.collect() && fs.stats().packed_writes == (pipeline ? 1U : 2U), "evacuation publications");
            check(!pipeline || array.concurrency_stats().pipelined, "GC cut exercises overlapping tickets");
        }
        ack = 1;
        near = scheduled;
        if (packed)
        {
            fs.write(2, 0, std::span(again).first(32_KiB));
            fs.write(2, 36_KiB, std::span(again).subspan(36_KiB));
        }
        else
        {
            fs.write(2, 0, std::span(again).first(64_KiB));
        }
        check(!partial || fs.staging_stats().dirty == (packed ? 60_KiB : 64_KiB), "cut with a pending staged drain");
        fs.sync();
        ack = 2;
        check(
            !packed || (fs.staging_stats().packed_runs == 1 && !fs.staging_stats().filled),
            "packed publication after GC"
        );
        check(
            !dense || (fs.stats().gc_dense_turns == 1 && fs.stats().gc_reads == 1 && fs.stats().gc_extents == 2),
            "read both dense records in one turn before a staged drain"
        );
        check(!assisted || (fs.stats().assists == 1 && !fs.stats().blocking_gc), "assisted publication before write");
        check(
            !partial || (fs.stats().partial_slices == 1 && fs.stats().early_slices == 1 && fs.collections() == 1),
            "staged drain released a partial source"
        );
        check(!scheduled || array.concurrency_stats().early_checkpoints, "scheduled checkpoint covered new data");
        array.checkpoint();
        return scheduler.events - start;
    };
    native_rig control(base);
    unsigned ack = 0;
    auto events = exercise(control, ack, {});
    check(events && ack == 2, "GC cut control");
    unsigned cases = 0;
    unsigned degraded = 0;
    unsigned resumes = 0;
    unsigned repairs = 0;
    auto verify = [&](shora_fs& fs)
    {
        auto actual = fs.read(2, 0, hot.size());
        check((ack < 2 && actual == hot) || (ack >= 1 && actual == again), "GC preserves acknowledged hot version");
        check(
            fs.read(3, 0, cold.size()) == cold && fs.read(4, 0, filler.size()) == filler,
            "live files survive evacuation"
        );
    };
    for (auto fault : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
    {
        for (std::size_t point = 0; point < events; ++point)
        {
            native_rig live(base);
            ack = 0;
            bool fired = false;
            try
            {
                exercise(live, ack, fault_plan{point, fault, 1024});
            }
            catch (const power_cut_event&)
            {
                fired = true;
            }
            check(fired, "scheduled GC interruption fired");
            for (auto policy :
                 {power_cut_policy::drop_all,
                  power_cut_policy::persist_all,
                  power_cut_policy::prefix,
                  power_cut_policy::random_subset})
            {
                auto image = live.fork(policy, point + 13);
                {
                    stripe_array array(checkpoint_store::assemble(image.metadata.devices, false), image.devices);
                    shora_fs fs(array, "files", mode::check);
                    verify(fs);
                }
                ++cases;
                for (unsigned missing : {0U, 1U})
                {
                    image.restart({missing});
                    stripe_array array(checkpoint_store::assemble(image.metadata.devices, false), image.devices);
                    shora_fs fs(array, "files", mode::check);
                    verify(fs);
                    ++degraded;
                }
                if (policy == power_cut_policy::drop_all && (!ack || ((deferred || assisted) && ack == 1)))
                {
                    image.restart();
                    // A cut between checkpoint certificates leaves different
                    // epochs. Reconcile through the normal repair path before
                    // enabling writes, after both degraded reads were verified.
                    auto store = checkpoint_store::assemble(image.metadata.devices);
                    if (!store.healthy())
                    {
                        check(scheduled, "unexpected partial publication");
                        store.begin_repair();
                        complete_maintenance(store);
                        ++repairs;
                    }
                    stripe_array array(std::move(store), image.devices);
                    shora_fs fs(array, "files", mode::mount);
                    fs.collect();
                    fs.write(2, 0, std::span(again).first(64_KiB));
                    fs.sync();
                    check(fs.read(2, 0, again.size()) == again, "resumed GC can write and sync");
                    ++resumes;
                }
            }
        }
    }
    check(resumes > 0 && cases == events * 16, "GC replay coverage");
    check(!scheduled || repairs, "cut between early checkpoint certificates");
    std::cout << "  shoraFS GC "
              << (dense       ? "dense"
                  : packed    ? "partial-pack"
                  : partial   ? "partial"
                  : assisted  ? "assisted"
                  : sliced    ? "sliced"
                  : pipeline  ? "pipeline"
                  : paced     ? "paced"
                  : scheduled ? "scheduled"
                  : deferred  ? "deferred"
                  : loan      ? "loan"
                  : small     ? "batch"
                              : "packs")
              << " recovery cases=" << cases << " degraded=" << degraded << " resumes=" << resumes
              << " repairs=" << repairs << " sites=" << events << '\n';
}
} // namespace

void shorafs_tier_tests()
{
    if (!per_request_durability)
    {
        for (auto layout : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
        {
            steady(layout, true, true, true, true);
        }
        checked_gc_hints();
        split_gc_hints();
        staged_gc_fragments();
        staged_capacity(raid_layout::raid10);
        staged_capacity(raid_layout::raid5);
    }
    else
    {
        // In per-request mode the two volatile staging paths stay disabled.
        steady(raid_layout::raid10, true, true, false, true);
    }
}

void shorafs_gc_tests()
{
    cache_lifecycle();
    packing();
    batch_and_worker();
    temperature();
    for (bool full : {false, true})
    {
        for (bool paced : {false, true})
        {
            deferred_pressure(full, false, paced);
            deferred_pressure(full, true, paced);
        }
    }
    scheduled_reserve();
    adjacent_barriers();
    early_writeback(false);
    early_writeback(true);
    failed_barrier(true);
    failed_barrier(false);
    scheduled_devices();
    limited_release();
    scheduled_backlog(false);
    scheduled_backlog(true);
    scheduled_checkpoint();
    if (!per_request_durability)
    {
        funded_prefix();
        small_zone_writeback();
        late_pressure();
        dense_writeback();
        bounded_gc_hints();
        loan_boundary(false);
        loan_boundary(true);
        partial_reserve(false);
        partial_reserve(true);
        paced_evacuation(false);
        paced_evacuation(true);
        replan_after_yield();
        gc_cuts(scenario::dense);
        gc_cuts(scenario::partial_pack);
        gc_cuts(scenario::partial);
        gc_cuts(scenario::assisted);
        gc_cuts(scenario::sliced);
    }
    gc_cuts(scenario::paced);
    gc_cuts(scenario::scheduled);
    gc_cuts(scenario::deferred);
    gc_cuts(scenario::batch);
    gc_cuts(scenario::loan);
    gc_cuts(scenario::packs);
    if (!per_request_durability)
    {
        gc_cuts(scenario::pipeline);
        pipeline_pressure();
    }
    for (auto layout : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        steady(layout, true);
        steady(layout, false);
        steady(layout, true, true);
        if (!per_request_durability)
        {
            steady(layout, true, true, true);
        }
    }
}
} // namespace tau::shora::test
