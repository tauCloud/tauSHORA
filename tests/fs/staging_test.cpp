#include <tau/shora/fs/maintenance.hpp>
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
namespace
{
using mode = shora_fs::mode;

struct scratch
{
    std::shared_ptr<simulation_scheduler> scheduler = std::make_shared<simulation_scheduler>();
    std::shared_ptr<media_image> media = std::make_shared<media_image>("scratch", 32_KiB);
    std::shared_ptr<memory_device> device = std::make_shared<memory_device>(media, scheduler);
};

void overlays()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 16);
    stripe_array array(rig.metadata.create(), rig.devices, 12, 4096);
    array.create_volume("files", 12);
    shora_fs fs(array, "files", mode::format);
    scratch t;
    rejects([&] { fs.enable_staging({}); });
    auto lease = t.device->try_acquire_writer();
    rejects([&] { fs.enable_staging(t.device); });
    lease.reset();
    if (per_request_durability)
    {
        rejects([&] { fs.enable_staging(t.device); });
        rejects([&] { fs.enable_append_batching(); });
        return;
    }
    fs.enable_staging(t.device);
    rejects([&] { fs.enable_staging(t.device); });
    auto n = fs.create("a").ino;
    auto b = fs.create("b").ino;
    auto expected = byte_buffer(96_KiB + 1, 1);
    fs.write(n, 0, expected);
    fs.truncate(b, 64_KiB);
    fs.sync();
    fs.cache_file(n, shora_fs::selection::pin);
    auto written = fs.stats().written;
    fs.write(n, 4095, byte_buffer{7, 8, 9});
    fs.write(n, 4096, byte_buffer{2});
    fs.write(n, 96_KiB, byte_buffer{3});
    expected[4095] = 7;
    expected[4096] = 2;
    expected[4097] = 9;
    expected.back() = 3;
    fs.rename("a", "moved");
    check(
        fs.read(n, 0, expected.size() + 5) == expected && fs.read(n, 4095, 3) == byte_buffer({7, 2, 9}),
        "mixed dirty, clean and EOF"
    );
    check(
        fs.stats().written == written && !fs.cache_stats().pinned_bytes && fs.staging_stats().replaced == 4096,
        "overwrites coalesce without HDD or stale pins"
    );
    fs.write(b, 0, byte_buffer(4096, 4));
    check(
        fs.writeback_step() && fs.staging_stats().dirty == 8192 && fs.staging_stats().runs == 1,
        "half-full adjacent proactive drain"
    );
    fs.cache_file(n, shora_fs::selection::prefetch);
    check(fs.staging_stats().dirty == 4096 && fs.stat(n)->size == expected.size(), "file-only drain preserves EOF");
    fs.write(n, 0, byte_buffer(4096, 6));
    fs.write(n, 0, byte_buffer(80_KiB, 5));
    std::fill_n(expected.begin(), 80_KiB, 5);
    check(
        fs.read(n, 0, expected.size()) == expected && fs.staging_stats().bypass == expected.size() + 80_KiB,
        "direct write orders earlier dirty pages"
    );
    fs.write(n, 0, byte_buffer(4096, 11));
    fs.truncate(n, 17);
    fs.truncate(n, 4096);
    auto clipped = byte_buffer(4096);
    std::fill_n(clipped.begin(), 17, 11);
    check(fs.read(n, 0, 4096) == clipped, "truncate does not resurrect dirty tail");
    fs.write(n, 0, byte_buffer(4096, 12));
    fs.rename("b", "moved");
    check(fs.staging_stats().dirty == 4096 && fs.read(b, 0, 4096) == byte_buffer(4096, 4), "rename drops victim only");
    fs.unlink("moved");
    check(!fs.staging_stats().dirty && !fs.writeback_step(), "delete drops last overlay");
    auto c = fs.create("fill").ino;
    fs.truncate(c, 128_KiB);
    for (unsigned i = 0; i < 12; ++i)
    {
        fs.write(c, i * 8_KiB, byte_buffer(4096, i + 1));
    }
    auto s = fs.staging_stats();
    check(
        s.pressure == 4 && s.peak == s.capacity && s.dirty == s.capacity,
        "bounded scratch and synchronous pressure drain"
    );
    fs.sync();
    check(!fs.staging_stats().dirty && !fs.writeback_step(), "sync empties queue");
    for (unsigned i = 0; i < 12; ++i)
    {
        check(fs.read(c, i * 8_KiB, 4096) == byte_buffer(4096, i + 1), "all pressure writes readable");
    }
}

void failures()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 10);
    stripe_array array(rig.metadata.create(), rig.devices, 7, 4096);
    array.create_volume("files", 7);
    shora_fs fs(array, "files", mode::format);
    auto n = fs.create("file").ino;
    fs.write(n, 0, byte_buffer(32_KiB, 1));
    fs.sync();
    scratch t;
    fs.enable_staging(t.device);
    auto old = byte_buffer(8192, 2);
    fs.write(n, 0, old);
    t.scheduler->plan = fault_plan{t.scheduler->events + 1, fault_kind::io_error};
    rejects([&] { fs.write(n, 0, byte_buffer(8192, 3)); });
    check(fs.read(n, 0, 8192) == old && fs.staging_stats().dirty == 8192, "second-page failure is atomic");
    t.device->flush();
    t.media->bytes[7] ^= 1;
    rejects([&] { fs.read(n, 0, 1); });
    rejects([&] { fs.sync(); });
    check(fs.staging_stats().dirty == 8192, "corrupt dirty data never silently falls back");
    t.media->bytes[7] ^= 1;
    t.media->online = false;
    rejects([&] { fs.sync(); });
    rejects([&] { fs.write(n, 8192, byte_buffer(4096, 4)); });
    check(fs.read(n, 8192, 4096) == byte_buffer(4096, 1), "unaffected read survives tier failure");
    t.media->online = true;
    fs.sync();
    check(fs.read(n, 0, 8192) == old && fs.staging_stats().failures == 5, "retry after recovery");
    fs.write(n, 0, byte_buffer(4096, 5));
    {
        fs_maintenance owner(fs);
        bool done = false;
        for (unsigned i = 0; i < 250 && !done; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            const auto guard = owner.acquire();
            done = fs.staging_stats().proactive != 0;
        }
        check(done, "age-based drain despite foreground activity");
    }
    fs.sync();
    fs.write(n, 0, byte_buffer(16_KiB, 6));
    t.media->online = false;
    {
        fs_maintenance owner(fs);
        bool caught = false;
        for (unsigned i = 0; i < 250 && !caught; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            try
            {
                auto guard = owner.acquire();
            }
            catch (const error&)
            {
                caught = true;
            }
        }
        check(caught, "background failure reaches the next foreground request");
    }
    rejects([&] { fs.sync(); });
}

void batching()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 8);
    for (auto& m : rig.media)
    {
        m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{4096, 512, 512, 0, 0}, 8);
    }
    rig.restart();
    byte_buffer expected;
    {
        array_options options;
        options.stripe_cache_bytes = 0;
        stripe_array array(rig.metadata.create(), rig.devices, 6, 64_KiB, false, options);
        array.create_volume("files", 6);
        shora_fs fs(array, "files", mode::format);
        fs.enable_append_batching();
        fs.configure_cache(4096, false);
        auto n = fs.create("test").ino;
        for (unsigned i = 0; i < 9; ++i)
        {
            auto chunk = byte_buffer(128_KiB, i + 1);
            fs.write(n, expected.size(), chunk);
            expected.insert(expected.end(), chunk.begin(), chunk.end());
            check(
                fs.stat(n)->allocated == expected.size() && fs.lookup("test")->size == expected.size()
                    && fs.list().front().size == expected.size(),
                "visible pending append"
            );
            check(
                fs.read(n, expected.size() - 1, 3) == byte_buffer{chunk.back()}
                    && fs.read(n, expected.size() + 1, 1).empty(),
                "pending EOF"
            );
        }
        check(
            fs.stats().append_batches == 1 && fs.stats().append_calls == 9 && fs.stats().append_bytes == 1_MiB,
            "one full batch, one pending tail"
        );
        check(fs.read(n, 1_MiB - 1, 2) == byte_buffer({8, 9}), "read across batch boundary");
        fs.rename("test", "new");
        check(fs.stats().append_batches == 2, "rename orders pending appends");
        fs.sync();
        auto reads = array.read_stats().member_reads;
        check(
            fs.read(n, 4096, 4096) == byte_buffer(4096, 1) && array.read_stats().member_reads == reads + 1,
            "one shard for a page within a verified MiB extent"
        );
        auto sched = std::make_shared<simulation_scheduler>();
        auto media = std::make_shared<media_image>("dense", 128_KiB);
        auto device = std::make_shared<memory_device>(media, sched);
        fs.enable_staging(device);
        for (std::size_t i = 0; i < 32; ++i)
        {
            if (i % 4 != 2)
            {
                fs.write(n, i * 4096, byte_buffer(4096, 31));
                std::fill_n(expected.begin() + i * 4096, 4096, 31);
            }
        }
        device->flush();
        media->bytes[23 * 4_KiB] ^= 1;
        rejects([&] { fs.writeback_step(); });
        check(fs.staging_stats().dirty == 96_KiB && !fs.staging_stats().drained, "late corrupt slot aborts batch");
        media->bytes[23 * 4_KiB] ^= 1;
        check(
            fs.writeback_step() && !fs.staging_stats().dirty && fs.staging_stats().filled == 32_KiB,
            "dense proactive drain preserves unmodified gaps"
        );
        fs.write(n, 256_KiB, byte_buffer(64_KiB, 52));
        std::fill_n(expected.begin() + 256_KiB, 64_KiB, 52);
        check(
            fs.staging_stats().bypass_overwrites == 64_KiB && fs.staging_stats().staged == 96_KiB,
            "avoid sixteen scratch writes on small tier"
        );
        fs.write(n, expected.size(), byte_buffer(128_KiB, 57));
        expected.insert(expected.end(), 257, 57);
        fs.truncate(n, expected.size());
        fs.sync();
        auto perf = fs.stats();
        check(
            perf.append_batches == 3 && perf.syncs >= 2 && perf.barrier_ns >= perf.max_barrier_ns
                && perf.drain_ns >= perf.max_drain_ns,
            "sync timing and truncate ordering"
        );
        check(fs.read(n, 0, expected.size()) == expected, "normalized suffix checksum and gap data");
        // A partial final batch must also drain when activity stops.
        auto other = fs.create("idle").ino;
        fs.write(other, 0, byte_buffer(128_KiB, 18));
        {
            fs_maintenance worker(fs);
            for (unsigned i = 0; i < 50; ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
                const auto guard = worker.acquire();
                if (fs.stats().append_batches == 4)
                {
                    break;
                }
            }
        }
        check(fs.stats().append_batches == 4 && fs.read(other, 3, 1) == byte_buffer{18}, "idle append publication");
        fs.truncate(other, 1_MiB);
        const auto fills = fs.staging_stats().filled;
        for (std::size_t i = 0; i < 8; ++i)
        {
            if (i != 2)
            {
                fs.write(other, 256_KiB + i * 4096, byte_buffer(4096, 31));
            }
        }
        fs.sync();
        check(
            fs.staging_stats().filled == fills && fs.read(other, 264_KiB, 4096) == byte_buffer(4096),
            "never fill a gap inside a sparse file"
        );
        array.checkpoint();
    }
    rig.restart();
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
    shora_fs fs(array, "files", mode::mount);
    check(
        fs.read(2, 0, expected.size()) == expected && fs.read(2, 128_KiB - 1, 2) == byte_buffer({31, 2}),
        "mount rebuilds page checks from verified data"
    );
}

void append_limit()
{
    // Nine 112 KiB zones, with one reserved. Seven appends fit exactly.
    native_rig rig({raid_layout::mirror, 2}, 4096, 12);
    stripe_array array(rig.metadata.create(), rig.devices, 9, 4096);
    array.create_volume("files", 9);
    shora_fs fs(array, "files", mode::format);
    fs.enable_append_batching();
    auto n = fs.create("full").ino;
    const auto chunk = byte_buffer(128_KiB, 13);
    for (unsigned i = 0; i < 7; ++i)
    {
        fs.write(n, i * chunk.size(), chunk);
    }
    rejects([&] { fs.write(n, 7 * chunk.size(), byte_buffer(128_KiB, 14)); });
    check(
        fs.stat(n)->size == 896_KiB && fs.read(n, 895_KiB, 4096) == byte_buffer(1_KiB, 13),
        "full batch failure rolls back only the rejected append"
    );
    fs.sync();
    check(
        fs.stats().append_calls == 7 && fs.stats().append_batches == 1
            && fs.read(n, 0, 1_MiB) == byte_buffer(896_KiB, 13),
        "acknowledged tail remains publishable across zones"
    );
}

void grouped_slots()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 10);
    for (auto& m : rig.media)
    {
        m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{4096, 1024, 1024, 0, 0}, 10);
    }
    rig.restart();
    byte_buffer expected(2_MiB, 1);
    {
        stripe_array array(rig.metadata.create(), rig.devices, 7, 64_KiB);
        array.create_volume("files", 7);
        shora_fs fs(array, "files", mode::format);
        fs.enable_append_batching(true);
        auto n = fs.create("recycle").ino;
        fs.write(n, 0, expected);
        fs.sync();
        auto scheduler = std::make_shared<simulation_scheduler>();
        auto media = std::make_shared<media_image>("slots", 1_MiB + 4_KiB);
        fs.enable_staging(std::make_shared<memory_device>(media, scheduler));
        auto update = [&](std::size_t offset, std::size_t bytes, std::uint8_t value)
        {
            fs.write(n, offset, byte_buffer(bytes, value));
            std::fill_n(expected.begin() + offset, bytes, value);
        };
        update(0, 4_KiB, 2);
        for (unsigned i = 0; i < 40; ++i)
        {
            scheduler->plan = fault_plan{scheduler->events, fault_kind::io_error};
            rejects([&] { fs.write(n, 0, byte_buffer(4_KiB, 11)); });
            check(fs.read(n, 0, 4_KiB) == byte_buffer(4_KiB, 2), "failed replacement keeps the old page");
            update(0, 4_KiB, 2);
        }
        check(
            fs.staging_stats().fast_replacements == 40 && fs.staging_stats().dirty == 4_KiB,
            "hot replacements preserve one dirty entry"
        );
        // An unaligned write needs seventeen pages. Fail after the first
        // sixteen, often enough to exhaust the arena if a group leaks.
        for (unsigned i = 0; i < 20; ++i)
        {
            scheduler->plan = fault_plan{scheduler->events + 1, fault_kind::io_error};
            rejects([&] { fs.write(n, 1, byte_buffer(64_KiB, 8)); });
            check(
                fs.staging_stats().dirty == 4_KiB && fs.read(n, 0, expected.size()) == expected,
                "split write failure rolls back all fresh slots"
            );
        }
        update(1, 64_KiB, 3);
        fs.sync();
        for (unsigned turn = 0; turn < 4; ++turn)
        {
            for (unsigned i = 0; i < 192; ++i)
            {
                update(((i * 47 + turn) % 192) * 4_KiB, 4_KiB, 4 + turn);
            }
            fs.sync();
            auto before = fs.staging_stats().slot_writes;
            for (unsigned i = 0; i < 16; ++i)
            {
                update(i * 64_KiB, 64_KiB, 12 + turn);
            }
            check(fs.staging_stats().slot_writes == before + 16, "coalesce shuffled slots back into whole groups");
            fs.sync();
            check(fs.read(n, 0, expected.size()) == expected, "group recycling preserves contents");
        }
        // Build over 256 old extents. The packed prefix must stop before
        // the record cap, preserving both the pending suffix and gaps.
        for (unsigned part = 0; part < 4; ++part)
        {
            for (unsigned i = 0; i < 64; ++i)
            {
                update((part * 128 + i * 2) * 4_KiB, 4_KiB, 31 + part);
            }
            fs.sync();
        }
        auto packs = fs.staging_stats().packed_runs;
        for (unsigned i = 0; i < 8; ++i)
        {
            update(i * 256_KiB, 4_KiB, 66);
        }
        fs.sync();
        check(
            fs.staging_stats().packed_runs >= packs + 2 && fs.read(n, 0, expected.size()) == expected,
            "pack verified prefixes of a fragmented file"
        );
        array.close();
    }
    rig.restart({0});
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "files", mode::check);
    check(fs.read(2, 0, expected.size()) == expected, "recycled group recovery without scratch and one mirror");
}

void paced_burst()
{
    native_rig rig({raid_layout::raid10, 4}, 4096, 8);
    for (auto& m : rig.media)
    {
        m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{4096, 1024, 1024, 0, 0}, 8);
    }
    rig.restart();
    stripe_array array(rig.metadata.create(), rig.devices, 5, 64_KiB);
    array.create_volume("files", 5);
    shora_fs fs(array, "files", mode::format);
    fs.enable_append_batching(true);
    auto n = fs.create("burst").ino;
    const byte_buffer initial(12_MiB, 1);
    fs.write(n, 0, initial);
    fs.sync();
    auto scheduler = std::make_shared<simulation_scheduler>();
    auto media = std::make_shared<media_image>("paced", 16_MiB);
    auto device = std::make_shared<memory_device>(media, scheduler);
    fs.enable_staging(device);
    check(fs.staging_stats().threshold == 8_MiB, "bounded initial work for sync");
    byte_buffer data(64_KiB, 17);
    for (std::size_t off = 0; off < 10_MiB; off += data.size())
    {
        fs.write(n, off, data);
    }
    media->online = false;
    rejects([&] { fs.write(n, 10_MiB, data); });
    media->online = true;
    check(
        fs.staging_stats().dirty == 10_MiB && !fs.staging_stats().drained,
        "failed pacing retains the original overlay"
    );
    scheduler->plan = fault_plan{scheduler->events, fault_kind::io_error};
    rejects([&] { fs.write(n, 10_MiB, data); });
    check(
        fs.staging_stats().dirty == 9_MiB && fs.staging_stats().drained == 1_MiB && fs.read(n, 0, 1) == byte_buffer{17}
            && fs.read(n, 10_MiB, 1) == byte_buffer{1},
        "failed slot write after pacing leaves the incoming write unaccepted"
    );
    for (std::size_t off = 10_MiB; off < initial.size(); off += data.size())
    {
        fs.write(n, off, data);
    }
    auto stats = fs.staging_stats();
    check(
        stats.paced && stats.peak == 10_MiB && stats.cost_ns_per_mib && stats.threshold >= 4_MiB
            && stats.threshold <= 8_MiB,
        "paced drain learns publication cost and bounds burst"
    );
    check(fs.writeback_step() && fs.staging_stats().proactive_bytes == 2_MiB, "worker drains one bounded burst group");
    fs.sync();
    check(
        !fs.staging_stats().dirty && fs.staging_stats().drained == initial.size()
            && fs.read(n, 0, initial.size()) == byte_buffer(initial.size(), 17),
        "burst retry and full drain"
    );
}

void small_publications()
{
    native_rig rig({raid_layout::raid10, 4}, 4096, 8);
    for (auto& member : rig.media)
    {
        member =
            std::make_shared<zoned_media_image>(member->data->identity, physical_geometry{4096, 1024, 1024, 0, 0}, 8);
    }
    rig.restart();
    stripe_array array(rig.metadata.create(), rig.devices, 5, 64_KiB);
    array.create_volume("files", 5);
    shora_fs fs(array, "files", mode::format, 1024, 3);
    fs.enable_append_batching(true);
    const auto ino = fs.create("samples").ino;
    byte_buffer expected(8_MiB, 0x29);
    fs.write(ino, 0, expected);
    fs.sync();
    auto media = std::make_shared<media_image>("paced", 16_MiB);
    fs.enable_staging(std::make_shared<memory_device>(media, std::make_shared<simulation_scheduler>()));
    const auto change = [&](unsigned page)
    {
        const auto offset = page * 8_KiB;
        const auto value = static_cast<std::uint8_t>(0x50 + page);
        fs.write(ino, offset, byte_buffer(4_KiB, value));
        std::fill_n(expected.begin() + offset, 4_KiB, value);
    };
    for (unsigned page = 0; page < 127; ++page)
    {
        change(page);
    }
    fs.sync();
    auto sample = fs.staging_stats();
    check(
        sample.drained == 508_KiB && sample.packed_runs >= 2 && sample.packed_ranges == 127 && !sample.cost_ns_per_mib
            && sample.threshold == 8_MiB,
        "do not extrapolate from less than one sample"
    );
    change(127);
    media->online = false;
    rejects([&] { fs.sync(); });
    sample = fs.staging_stats();
    check(
        !sample.cost_ns_per_mib && sample.dirty == 4_KiB && sample.drained == 508_KiB,
        "failed writeback cannot complete a sample"
    );
    media->online = true;
    fs.sync();
    sample = fs.staging_stats();
    check(
        sample.drained == 512_KiB && !sample.dirty && sample.cost_ns_per_mib >= 1'000'000
            && sample.cost_ns_per_mib <= 100'000'000,
        "small packed publications must teach the pacing controller"
    );
    const auto target = 100'000'000ULL * 1_MiB / sample.cost_ns_per_mib / 4_KiB * 4_KiB;
    check(sample.threshold == std::clamp<std::uint64_t>(target, 4_MiB, 8_MiB), "unaligned pacing threshold");
    change(128);
    fs.sync();
    check(fs.staging_stats().cost_ns_per_mib == sample.cost_ns_per_mib, "reused a completed sample");
    auto cut = rig.fork(power_cut_policy::drop_all);
    stripe_array recovered(checkpoint_store::assemble(cut.metadata.devices, false), cut.devices);
    shora_fs cold(recovered, "files", mode::check);
    check(cold.read(ino, 0, expected.size()) == expected, "small publications need no scratch for recovery");
}

void packed_tree_cache()
{
    // Split the initial 8 MiB extent, then reuse old slots at a second
    // set of boundaries. No split-proof cache is needed for correctness.
    native_rig rig({raid_layout::raid10, 4}, 4096, 8);
    for (auto& member : rig.media)
    {
        member =
            std::make_shared<zoned_media_image>(member->data->identity, physical_geometry{4096, 1024, 1024, 0, 0}, 8);
    }
    rig.restart();
    byte_buffer expected(8_MiB, 1);
    {
        stripe_array array(rig.metadata.create(), rig.devices, 5, 64_KiB);
        array.create_volume("files", 5);
        shora_fs fs(array, "files", mode::format, 1024, 3);
        fs.enable_append_batching(true);
        const auto ino = fs.create("service").ino;
        fs.write(ino, 0, expected);
        fs.sync();
        scratch t;
        rejects([&] { fs.enable_staging(t.device, true); });
        t.media = std::make_shared<media_image>("cached", 16_MiB);
        t.device = std::make_shared<memory_device>(t.media, t.scheduler);
        check(!fs.tree_stats().edit_hits && !fs.tree_stats().edit_misses, "no edit cache before staging");
        fs.enable_staging(t.device, true);
        check(fs.staging_stats().cache_edits && fs.staging_stats().threshold == 8_MiB, "original staging watermark");
        for (unsigned pass = 0; pass < 2; ++pass)
        {
            const auto before = fs.tree_stats();
            for (unsigned i = 0; i < 640; ++i)
            {
                const auto offset = i * 8_KiB + (pass && i % 2 ? 4_KiB : 0);
                const auto value = static_cast<std::uint8_t>(i % 123 + 2 + pass * 124);
                fs.write(ino, offset, byte_buffer(4_KiB, value));
                std::fill_n(expected.begin() + offset, 4_KiB, value);
            }
            const auto pending = fs.staging_stats().dirty;
            check(pending == 640 * 4_KiB, "small burst has no early publication");
            t.media->online = false;
            rejects([&] { fs.sync(); });
            check(fs.staging_stats().dirty == pending, "failed publication preserves dirty overlay");
            t.media->online = true;
            if (!pass)
            {
                t.device->flush();
                t.media->bytes[63 * 4_KiB] ^= 1;
                rejects([&] { fs.sync(); });
                check(
                    fs.staging_stats().dirty == pending && !fs.staging_stats().drained,
                    "late corrupt slot cannot publish a prefix"
                );
                t.media->bytes[63 * 4_KiB] ^= 1;
            }
            t.scheduler->plan = fault_plan{t.scheduler->events, fault_kind::io_error};
            rejects([&] { fs.write(ino, 6_MiB, byte_buffer(4_KiB, 3)); });
            check(fs.read(ino, 0, expected.size()) == expected, "failed incoming slot leaves acknowledged data");
            fs.sync();
            check(
                !fs.staging_stats().dirty && fs.tree_stats().edit_hits > before.edit_hits
                    && fs.tree_stats().edit_misses > before.edit_misses
                    && fs.tree_stats().unchanged_nodes > before.unchanged_nodes,
                "verified decoded paths and unchanged ancestors reused during packed writeback"
            );
            auto image = rig.fork(power_cut_policy::drop_all);
            stripe_array recovered(checkpoint_store::assemble(image.metadata.devices, false), image.devices);
            shora_fs cold(recovered, "files", mode::check);
            check(
                cold.read(ino, 0, expected.size()) == expected,
                "packed sync survives loss of scratch and volatile state"
            );
        }
    }
}

void pipeline_window(bool staging)
{
    native_rig rig({raid_layout::raid10, 4}, 4096, 5);
    for (auto& m : rig.media)
    {
        m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{4096, 1024, 1024, 0, 0}, 5);
    }
    rig.restart();
    auto expected = byte_buffer(8_MiB, 11);
    {
        array_options options;
        options.staging = staging;
        stripe_array array(rig.metadata.create(), rig.devices, 3, 64_KiB, false, options);
        array.create_volume("files", 3);
        shora_fs fs(array, "files", mode::format);
        fs.enable_append_batching(true);
        const auto n = fs.create("wide").ino;
        for (std::size_t i = 0; i < expected.size(); i += 128_KiB)
        {
            fs.write(n, i, std::span(expected).subspan(i, 128_KiB));
            if (!i)
            {
                rejects([&] { fs.enable_append_batching(); });
            }
        }
        fs.sync();
        check(
            fs.stats().append_batches == 1 && fs.extent_count(n) == 8 && array.concurrency_stats().pipelined,
            "one root publishes eight extents via overlapping member requests"
        );
        for (std::size_t i = 128_KiB; i < 2176_KiB; i += 128_KiB)
        {
            auto change = byte_buffer(128_KiB, static_cast<std::uint8_t>(i / 128_KiB));
            fs.write(n, i, change);
            std::ranges::copy(change, std::span(expected).subspan(i).begin());
        }
        check(
            fs.stat(n)->size == expected.size() && fs.read(n, 0, expected.size()) == expected,
            "visible overwrite spans both edges without extending EOF"
        );
        fs.sync();
        check(fs.stats().overwrite_batches == 1 && fs.stats().overwrite_bytes == 2_MiB, "one overwrite publication");
        check(
            fs.collect() && fs.stats().packed_writes == 1 && fs.stats().relocated == 6_MiB,
            "one pipelined evacuation of surviving ranges"
        );
        check(fs.read(n, 0, expected.size()) == expected, "evacuated edges remain readable");
        auto sched = std::make_shared<simulation_scheduler>();
        auto media = std::make_shared<media_image>("slots", 2_MiB);
        auto device = std::make_shared<memory_device>(media, sched);
        fs.enable_staging(device);
        for (std::size_t i = 0; i < 24; ++i)
        {
            fs.write(n, i * 64_KiB, byte_buffer(64_KiB, 12));
        }
        check(
            fs.staging_stats().slot_writes == 24 && fs.staging_stats().dirty == 1536_KiB,
            "one slot write for sixteen adjacent pages"
        );
        device->flush();
        media->bytes[64_KiB - 1] ^= 1;
        rejects([&] { fs.writeback_step(); });
        check(
            fs.staging_stats().dirty == 1536_KiB && fs.staging_stats().slot_reads == 1,
            "bad last page in a combined read retains the dirty range"
        );
        media->bytes[64_KiB - 1] ^= 1;
        check(fs.writeback_step() && fs.staging_stats().proactive_bytes == 1_MiB, "large tier proactive budget");
        sched->plan = fault_plan{sched->events, fault_kind::io_error};
        rejects([&] { fs.write(n, 1_MiB, byte_buffer(64_KiB, 13)); });
        check(fs.read(n, 1_MiB, 1) == byte_buffer{12}, "failed combined rewrite preserves prior slots");
        fs.sync();
        std::fill_n(expected.begin(), 1536_KiB, 12);
        check(fs.staging_stats().slot_reads == 26 && !fs.staging_stats().dirty, "combined reads and complete drain");
        for (std::size_t i = 0; i < 8; ++i)
        {
            const auto off = i * 1_MiB + 64_KiB;
            fs.write(n, off, byte_buffer(64_KiB, 15));
            std::fill_n(expected.begin() + off, 64_KiB, 15);
        }
        fs.sync();
        const auto packed = fs.staging_stats();
        check(
            packed.packed_runs == 1 && packed.packed_ranges == 8 && !packed.filled && packed.slot_writes < 48,
            "disjoint overwrites across old extents retain clean gaps and contiguous slots"
        );
        check(fs.read(n, 0, expected.size()) == expected, "packed readback across retained gaps");
        // Recycle the ring several times with overlapping small and wide writes.
        for (std::size_t pass = 0; pass < 4; ++pass)
        {
            for (std::size_t i = 0; i < 128; ++i)
            {
                auto off = ((i * 47 + pass * 13) % 512) * 4096;
                auto size = i % 4 ? 4_KiB : 64_KiB;
                auto change = byte_buffer(size, static_cast<std::uint8_t>(i + pass));
                fs.write(n, off, change);
                std::ranges::copy(change, std::span(expected).subspan(off).begin());
            }
            fs.sync();
            check(fs.read(n, 0, expected.size()) == expected, "disjoint splice oracle after slot reuse");
        }
        array.checkpoint();
    }
    rig.restart({1});
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "files", mode::check);
    check(fs.read(2, 0, expected.size()) == expected, "degraded pipelined reopen without T1");
}

void wide_splice()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 10);
    for (auto& m : rig.media)
    {
        m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{4096, 1024, 1024, 0, 0}, 10);
    }
    rig.restart();
    byte_buffer expected(18_MiB);
    for (std::size_t i = 0; i < expected.size(); ++i)
    {
        expected[i] = static_cast<std::uint8_t>((i / 4096) % 251);
    }
    {
        stripe_array array(rig.metadata.create(), rig.devices, 7, 64_KiB);
        array.create_volume("files", 7);
        shora_fs fs(array, "files", mode::format);
        fs.enable_append_batching(true);
        const auto ino = fs.create("wide").ino;
        for (std::size_t i = 0; i < expected.size(); i += 1_MiB)
        {
            fs.write(ino, i, std::span(expected).subspan(i, 1_MiB));
        }
        fs.sync();
        auto scheduler = std::make_shared<simulation_scheduler>();
        auto media = std::make_shared<media_image>("wide-splice", 16_MiB);
        fs.enable_staging(std::make_shared<memory_device>(media, scheduler));
        auto update = [&](std::size_t offset, std::size_t bytes, std::uint8_t value)
        {
            fs.write(ino, offset, byte_buffer(bytes, value));
            std::fill_n(expected.begin() + offset, bytes, value);
        };
        update(0, 4_KiB, 17);
        update(16_KiB, 4_KiB, 18);
        update(1_MiB - 32_KiB, 64_KiB, 19);
        update(8_MiB + 4_KiB, 4_KiB, 20);
        update(18_MiB - 4_KiB, 4_KiB, 21);
        fs.sync();
        check(fs.staging_stats().packed_runs == 1, "one publication spans distant logical islands");
        check(fs.read(ino, 0, expected.size()) == expected, "retained chains and split boundary");
        for (unsigned pass = 0; pass < 4; ++pass)
        {
            for (unsigned i = 0; i < 96; ++i)
            {
                auto offset = ((i * 139 + pass * 7) % 4560) * 4096;
                update(offset, i % 3 ? 4_KiB : 64_KiB, static_cast<std::uint8_t>(i + pass));
            }
            fs.sync();
            check(fs.read(ino, 0, expected.size()) == expected, "wide splice oracle after slot reuse");
        }
        array.checkpoint();
    }
    rig.restart({1});
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "files", mode::check);
    check(fs.read(2, 0, expected.size()) == expected, "wide splice survives missing mirror and scratch");
}

enum class publication
{
    staged,
    cached,
    packed,
    pipeline,
    overwrite,
    append,
    dense
};

void cuts(publication kind)
{
    const bool overwrite = kind == publication::overwrite;
    const bool pipeline = overwrite || kind == publication::pipeline;
    const bool append = !overwrite && (pipeline || kind == publication::append);
    const bool cached = kind == publication::cached;
    const bool packed = cached || kind == publication::packed;
    const bool dense = packed || kind == publication::dense;
    native_rig base({raid_layout::mirror, 2}, 4096, 9);
    const auto before = byte_buffer(overwrite ? 1152_KiB : dense ? 128_KiB : 16_KiB, 1);
    auto after = byte_buffer(before.size(), 2);
    if (pipeline || append || dense)
    {
        const auto sectors = overwrite ? 1024U : pipeline ? 512U : 128U;
        for (auto& m : base.media)
        {
            m = std::make_shared<zoned_media_image>(
                m->data->identity,
                physical_geometry{4096, sectors, sectors, 0, 0},
                9
            );
        }
        base.restart();
    }
    if (dense)
    {
        for (std::size_t i = 2; i < 32; i += 4)
        {
            std::fill_n(after.begin() + i * 4096, 4096, 1);
        }
    }
    if (append)
    {
        after = before;
        after.insert(after.end(), pipeline ? 1152_KiB : 256_KiB, 2);
    }
    {
        stripe_array array(
            base.metadata.create(),
            base.devices,
            6,
            pipeline          ? 16_KiB
            : append || dense ? 64_KiB
                              : 4096
        );
        array.create_volume("files", 6);
        shora_fs fs(array, "files", mode::format, 0, cached ? 3 : 2);
        const auto ino = fs.create("test").ino;
        if (packed)
        {
            // Leave untouched records between every pair of edits.
            for (std::size_t offset = before.size(); offset; offset -= 4096)
            {
                fs.write(ino, offset - 4096, byte_buffer(4096, 1));
            }
        }
        else
        {
            fs.write(ino, 0, before);
        }
        fs.sync();
        array.checkpoint();
    }
    base.restart();
    bool acknowledged = false;
    auto exercise = [&](native_rig& rig, std::optional<fault_plan> plan)
    {
        acknowledged = false;
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        shora_fs fs(array, "files", mode::mount);
        scratch t;
        if (dense)
        {
            if (packed)
            {
                fs.enable_append_batching(true);
            }
            t.media = std::make_shared<media_image>("dense", packed ? 16_MiB : 128_KiB);
            t.device = std::make_shared<memory_device>(t.media, t.scheduler);
        }
        fs.enable_staging(t.device, cached);
        auto& scheduler = *rig.metadata.scheduler;
        auto start = scheduler.events;
        if (plan)
        {
            plan->event += start;
            scheduler.plan = plan;
        }
        if (append || overwrite)
        {
            fs.enable_append_batching(pipeline);
            for (auto offset = overwrite ? 0 : before.size(); offset < after.size(); offset += 128_KiB)
            {
                fs.write(2, offset, byte_buffer(128_KiB, 2));
            }
        }
        else if (dense)
        {
            for (std::size_t i = 0; i < 32; ++i)
            {
                if (i % 4 != 2)
                {
                    if (packed)
                    {
                        fs.write(2, i * 4096, byte_buffer(4096, 7));
                    }
                    fs.write(2, i * 4096, byte_buffer(4096, 2));
                }
            }
            if (!packed)
            {
                check(fs.writeback_step() && fs.staging_stats().filled == 32_KiB, "single dense publication");
            }
        }
        else
        {
            fs.write(2, 0, after);
            fs.writeback_step();
        }
        fs.sync();
        if (packed)
        {
            check(
                fs.staging_stats().packed_runs == 1 && !fs.staging_stats().filled
                    && fs.staging_stats().fast_replacements == 24,
                "packed replacement cut control"
            );
        }
        if (pipeline)
        {
            check(array.concurrency_stats().pipelined, "cut control overlaps data and publication");
        }
        acknowledged = true;
        fs.write(2, 0, byte_buffer(4096, 3));
        t.media->online = false;
        array.checkpoint();
        return scheduler.events - start;
    };
    native_rig control(base);
    auto sites = exercise(control, {});
    check(sites && acknowledged, "staging cut control");
    unsigned count = 0;
    for (auto fault : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
    {
        for (std::size_t i = 0; i < sites; ++i)
        {
            native_rig live(base);
            bool cut = false;
            try
            {
                exercise(live, fault_plan{i, fault, 1024});
            }
            catch (const power_cut_event&)
            {
                cut = true;
            }
            check(cut, "staging persistence fault fired");
            for (auto policy :
                 {power_cut_policy::drop_all,
                  power_cut_policy::persist_all,
                  power_cut_policy::prefix,
                  power_cut_policy::random_subset})
            {
                auto image = live.fork(policy, i + 127);
                for (unsigned missing : {2U, 0U, 1U})
                {
                    if (missing < 2)
                    {
                        image.restart({missing});
                    }
                    stripe_array array(checkpoint_store::assemble(image.metadata.devices, false), image.devices);
                    shora_fs fs(array, "files", mode::check);
                    auto data = fs.read(2, 0, after.size());
                    check(
                        data == after || (!acknowledged && data == before),
                        "HDD alone preserves synced version across interrupted drain and checkpoint"
                    );
                    ++count;
                }
            }
        }
    }
    const auto* label = cached      ? "cached"
                        : overwrite ? "overwrite"
                        : packed    ? "packed"
                        : pipeline  ? "pipeline"
                        : dense     ? "dense"
                        : append    ? "append"
                                    : "staging";
    std::cout << "  " << label << " recovery checks=" << count << " sites=" << sites << '\n';
}
} // namespace

void shorafs_staging_tests()
{
    overlays();
    if (!per_request_durability)
    {
        failures();
        batching();
        append_limit();
        grouped_slots();
        wide_splice();
        small_publications();
        packed_tree_cache();
        paced_burst();
        pipeline_window(true);
        pipeline_window(false);
        cuts(publication::cached);
        cuts(publication::packed);
        cuts(publication::pipeline);
        cuts(publication::overwrite);
        cuts(publication::staged);
        cuts(publication::append);
        cuts(publication::dense);
    }
}
} // namespace tau::shora::test
