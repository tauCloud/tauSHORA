#include <tau/shora/fs/maintenance.hpp>
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
namespace
{
using mode = shora_fs::mode;
constexpr auto page = 4_KiB;

struct staging_device
{
    std::shared_ptr<simulation_scheduler> scheduler = std::make_shared<simulation_scheduler>();
    std::shared_ptr<media_image> media = std::make_shared<media_image>("scratch", 2_MiB);
    std::shared_ptr<memory_device> device = std::make_shared<memory_device>(media, scheduler);
};

void verify(shora_fs& fs, std::uint64_t ino, std::uint64_t offset, const byte_buffer& expected, bool hit)
{
    const auto before = fs.tier_stats();
    const auto data = fs.read(ino, offset, expected.size());
    const auto after = fs.tier_stats();
    check(data == expected, "wrong recent data");
    check(
        after.hits - before.hits == static_cast<unsigned>(hit)
            && after.eligible_hits - before.eligible_hits == static_cast<unsigned>(hit),
        "wrong recent hit"
    );
}

void publication()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 18);
    cache_rig clean(127);
    staging_device scratch;
    {
        stripe_array array(rig.metadata.create(), rig.devices, 14, 4096);
        array.create_volume("v", 14);
        shora_fs fs(array, "v", mode::format, 0, 3);
        fs.enable_staging(scratch.device);
        fs.enable_append_batching(true);
        const auto a = fs.create("a").ino;
        const auto b = fs.create("b").ino;
        rejects([&] { fs.configure_cache(page, false, clean.cache, true); });
        rejects([&] { fs.configure_cache(page, true, {}, true); });
        fs.configure_cache(page, true, clean.cache);
        fs.write(a, 0, byte_buffer(192_KiB, 1));
        fs.truncate(b, 32_KiB);
        fs.write(a, 0, byte_buffer(page, 2));
        fs.sync();
        check(!fs.tier_stats().writes, "default unchanged");
        fs.configure_cache(page, true, clean.cache, true);
        fs.write(a, 0, byte_buffer(page, 3));
        fs.write(a, 2 * page, byte_buffer(page, 4));
        fs.write(a, 4 * page, byte_buffer(page, 5));
        verify(fs, a, 0, byte_buffer(page, 3), false);
        check(!fs.tier_stats().writes && !fs.tier_stats().eligible, "dirty page outside clean cache");
        fs.sync();
        check(fs.tier_stats().writes == 3 && fs.staging_stats().packed_runs, "packed recent publication");
        fs.write(a, 7 * page, byte_buffer(page, 6));
        fs.sync();
        verify(fs, a, 0, byte_buffer(page, 3), true);
        verify(fs, a, 2 * page, byte_buffer(page, 4), true);
        verify(fs, a, 4 * page, byte_buffer(page, 5), true);
        verify(fs, a, 7 * page, byte_buffer(page, 6), true);
        verify(fs, b, 0, byte_buffer(page), false);
        fs.write(a, 0, byte_buffer(page, 7));
        fs.write(a, 0, byte_buffer{8});
        fs.sync();
        byte_buffer expected(page, 7);
        expected[0] = 8;
        verify(fs, a, 0, expected, false);
        fs.truncate(a, 4 * page + 123);
        fs.truncate(a, 192_KiB);
        expected.assign(page, 0);
        std::fill_n(expected.begin(), 123, 5);
        verify(fs, a, 4 * page, expected, false);
        verify(fs, a, 7 * page, byte_buffer(page), false);
        auto before = fs.tier_stats().writes;
        fs.write(a, 0, byte_buffer(128_KiB, 10));
        fs.write(a, 128_KiB, byte_buffer(64_KiB, 11));
        fs.sync();
        check(fs.tier_stats().writes == before, "wide writes bypass");
        verify(fs, a, 2 * page, byte_buffer(page, 10), false);
        fs.write(a, 0, byte_buffer(page, 12));
        fs.write(a, page, byte_buffer(page, 13));
        fs.write(a, 2 * page, byte_buffer(page, 14));
        fs.sync();
        check(fs.tier_stats().writes == before + 1, "adjacent stream suppression");
        verify(fs, a, 0, byte_buffer(page, 12), true);
        fs.clear_cache();
        verify(fs, a, 0, byte_buffer(page, 12), false);
        fs.write(a, 0, byte_buffer(page, 15));
        fs.sync();
        clean.device->flush();
        fs.write(a, 0, byte_buffer(page, 16));
        scratch.media->online = false;
        rejects([&] { fs.read(a, 0, page); });
        rejects([&] { fs.sync(); });
        check(fs.staging_stats().dirty == page, "dirty loss masked by clean data");
    }
    rig.restart();
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "v", mode::check);
    fs.configure_cache(page, true, clean.cache, true);
    verify(fs, fs.lookup("a")->ino, 0, byte_buffer(page, 15), false);
    check(!fs.tier_stats().misses, "old attachment unreachable");
}

void fault()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 12);
    cache_rig clean;
    staging_device scratch;
    {
        stripe_array array(rig.metadata.create(), rig.devices, 9, 4096);
        array.create_volume("v", 9);
        shora_fs fs(array, "v", mode::format, 0, 3);
        fs.enable_staging(scratch.device);
        fs.configure_cache(page, true, clean.cache, true);
        const auto a = fs.create("a").ino;
        const auto b = fs.create("b").ino;
        fs.truncate(a, 16_KiB);
        fs.truncate(b, 16_KiB);
        fs.write(a, 0, byte_buffer(page, 21));
        fs.sync();
        clean.device->flush();
        const auto old = clean.media->bytes;
        fs.write(b, 0, byte_buffer(page, 22));
        fs.sync();
        clean.device->flush();
        verify(fs, a, 0, byte_buffer(page, 21), false);
        verify(fs, b, 0, byte_buffer(page, 22), true);
        clean.media->bytes = old;
        verify(fs, b, 0, byte_buffer(page, 22), false);
        check(fs.tier_stats().misses == 1, "valid header from another file rejected");
        fs.write(a, 0, byte_buffer(page, 23));
        fs.sync();
        clean.device->flush();
        clean.media->bytes[record_cache::header_size + page + 1] ^= 1;
        verify(fs, a, 0, byte_buffer(page, 23), false);
        check(fs.tier_stats().corrupt == 1, "torn payload");
        fs.write(a, 0, byte_buffer(page, 24));
        clean.scheduler->plan = fault_plan{clean.scheduler->events, fault_kind::io_error};
        fs.sync();
        check(
            !fs.tier_stats().enabled && fs.tier_stats().errors == 1 && !fs.staging_stats().dirty,
            "clean write failure isolated"
        );
        verify(fs, a, 0, byte_buffer(page, 24), false);
        cache_rig lost;
        fs.configure_cache(page, true, lost.cache, true);
        fs.write(a, 0, byte_buffer(page, 25));
        fs.sync();
        lost.media->online = false;
        verify(fs, a, 0, byte_buffer(page, 25), false);
        check(!fs.tier_stats().enabled && fs.tier_stats().errors == 1, "clean read failure isolated");
        fs.write(a, 0, byte_buffer(page, 26));
    }
    rig.restart();
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "v", mode::check);
    fs.configure_cache(0);
    check(fs.read(fs.lookup("a")->ino, 0, page) == byte_buffer(page, 25), "durable cut without cache");
}

void same_address()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 9);
    stripe_array array(rig.metadata.create(), rig.devices, 6, 4096);
    array.create_volume("v", 6);
    shora_fs fs(array, "v", mode::format, 0, 3);
    cache_rig clean(4);
    staging_device scratch;
    fs.configure_cache(page, true, clean.cache, true);
    fs.enable_staging(scratch.device);
    const auto ino = fs.create("same").ino;
    fs.truncate(ino, page);
    fs.write(ino, 0, byte_buffer(page, 31));
    fs.sync();
    const auto before = array.report_volume_zone("v", 0);
    check(before.wp == before.start + 1 && fs.tier_stats().writes == 1, "original destination");
    fs.truncate(ino, 0);
    check(fs.collect(), "reset empty source");
    fs.write(ino, 0, byte_buffer(page, 32));
    fs.sync();
    const auto after = array.report_volume_zone("v", 0);
    check(before.wp == after.wp && before.generation != after.generation, "same address new generation");
    verify(fs, ino, 0, byte_buffer(page, 32), false);
    check(!fs.tier_stats().misses && fs.tier_stats().writes == 1, "no stale-generation probe");
}

void cut_clean(fault_kind kind)
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 9);
    cache_rig clean;
    {
        stripe_array array(rig.metadata.create(), rig.devices, 6, 4096);
        array.create_volume("v", 6);
        shora_fs fs(array, "v", mode::format, 0, 3);
        const auto ino = fs.create("cut").ino;
        fs.write(ino, 0, byte_buffer(page, 31));
        fs.sync();
        array.checkpoint();
        staging_device scratch;
        fs.configure_cache(page, true, clean.cache, true);
        fs.enable_staging(scratch.device);
        fs.write(ino, 0, byte_buffer(page, 32));
        clean.scheduler->plan = fault_plan{clean.scheduler->events, kind, 4100};
        bool cut = false;
        try
        {
            fs.sync();
        }
        catch (const power_cut_event&)
        {
            cut = true;
        }
        check(cut, "clean copy cut reached");
    }
    rig.restart();
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "v", mode::check);
    fs.configure_cache(page, true, clean.cache, true);
    const auto recovered = fs.read(fs.lookup("cut")->ino, 0, page);
    check(
        (recovered == byte_buffer(page, 31) || recovered == byte_buffer(page, 32)) && !fs.tier_stats().hits
            && !fs.tier_stats().misses,
        "no torn cache replay"
    );
}

void relocate()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 9);
    stripe_array array(rig.metadata.create(), rig.devices, 6, 4096);
    array.create_volume("v", 6);
    shora_fs fs(array, "v", mode::format, 0, 3);
    cache_rig clean(127);
    staging_device scratch;
    fs.configure_cache(page, true, clean.cache, true);
    fs.enable_staging(scratch.device);
    const auto ino = fs.create("a").ino;
    fs.truncate(ino, 16_KiB);
    fs.write(ino, 0, byte_buffer(page, 1));
    fs.write(ino, 2 * page, byte_buffer(page, 2));
    fs.sync();
    fs.write(ino, 2 * page, byte_buffer(page, 3));
    fs.sync();
    check(fs.collect() && fs.stats().relocated, "GC relocation");
    verify(fs, ino, 0, byte_buffer(page, 1), false);
    check(!fs.tier_stats().misses, "GC moved proof not probed");
    fs_maintenance owner(fs);
    std::atomic<unsigned> published = 0;
    std::jthread writer(
        [&]
        {
            for (unsigned i = 1; i <= 24; ++i)
            {
                const auto guard = owner.acquire();
                fs.write(ino, 0, byte_buffer(page, static_cast<std::uint8_t>(i)));
                if (i % 3 == 0)
                {
                    fs.sync();
                }
                published = i;
            }
        }
    );
    do
    {
        const auto guard = owner.acquire();
        const auto value = std::max(1U, published.load());
        check(
            fs.read(ino, 0, page) == byte_buffer(page, static_cast<std::uint8_t>(value)),
            "serialized concurrent observer"
        );
    } while (published < 24);
    writer.join();
}
} // namespace

void shorafs_recent_write_tests()
{
    if (!per_request_durability)
    {
        publication();
        fault();
        relocate();
        same_address();
        for (auto kind : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
        {
            cut_clean(kind);
        }
    }
}
} // namespace tau::shora::test
