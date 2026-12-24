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

enum class publication
{
    staged,
    append,
    dense
};

void cuts(publication kind)
{
    const bool append = kind == publication::append;
    const bool dense = kind == publication::dense;
    native_rig base({raid_layout::mirror, 2}, 4096, 9);
    const auto before = byte_buffer(dense ? 128_KiB : 16_KiB, 1);
    auto after = byte_buffer(before.size(), 2);
    if (append || dense)
    {
        for (auto& m : base.media)
        {
            m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{4096, 128, 128, 0, 0}, 9);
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
        after.insert(after.end(), 256_KiB, 2);
    }
    {
        stripe_array array(base.metadata.create(), base.devices, 6, append || dense ? 64_KiB : 4096);
        array.create_volume("files", 6);
        shora_fs fs(array, "files", mode::format);
        fs.write(fs.create("test").ino, 0, before);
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
            t.media = std::make_shared<media_image>("dense", 128_KiB);
            t.device = std::make_shared<memory_device>(t.media, t.scheduler);
        }
        fs.enable_staging(t.device);
        auto& scheduler = *rig.metadata.scheduler;
        auto start = scheduler.events;
        if (plan)
        {
            plan->event += start;
            scheduler.plan = plan;
        }
        if (append)
        {
            fs.enable_append_batching();
            fs.write(2, before.size(), byte_buffer(128_KiB, 2));
            fs.write(2, before.size() + 128_KiB, byte_buffer(128_KiB, 2));
        }
        else if (dense)
        {
            for (std::size_t i = 0; i < 32; ++i)
            {
                if (i % 4 != 2)
                {
                    fs.write(2, i * 4096, byte_buffer(4096, 2));
                }
            }
            check(fs.writeback_step() && fs.staging_stats().filled == 32_KiB, "single dense publication");
        }
        else
        {
            fs.write(2, 0, after);
            fs.writeback_step();
        }
        fs.sync();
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
    const auto* label = dense ? "dense" : append ? "append" : "staging";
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
        cuts(publication::staged);
        cuts(publication::append);
        cuts(publication::dense);
    }
}
} // namespace tau::shora::test
