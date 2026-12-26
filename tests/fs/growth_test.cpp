#include <tau/shora/fs/jobs.hpp>
#include <tau/shora/fs/maintenance.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

namespace tau::shora::test
{
namespace
{
using access = shora_fs::mode;
constexpr physical_geometry geometry{4096, 32, 28, 0, 0};

std::shared_ptr<memory_device> scratch()
{
    return std::make_shared<memory_device>(
        std::make_shared<media_image>("scratch", 128_KiB),
        std::make_shared<simulation_scheduler>()
    );
}

void mounted_growth(raid_layout layout, bool legacy)
{
    const raid_config raid{layout, 4};
    v9_rig rig(raid, 12, 64_MiB, geometry);
    const auto unit = geometry.capacity_blocks * geometry.block_size * raid.data_members();
    const auto version = legacy ? 2U : 3U;
    const byte_buffer pinned(4_KiB, 0x53);
    byte_buffer staged(4_KiB, 0xb5);
    const byte_buffer dense(3 * unit, 0x71);
    std::uint64_t raw = 0;
    {
        array_options config;
        config.format_version = legacy ? 8 : 9;
        stripe_array a(rig.metadata.create(), rig.devices, 6, 4096, false, config);
        a.create_volume("files", 3);
        a.create_volume("neighbor", 1);
        a.append_volume("neighbor", 0, byte_buffer(4_KiB, 0x12));
        raw = a.append(4, byte_buffer(4_KiB, 0xa3), true);
        shora_fs fs(a, "files", access::format, 32, version);
        if (!per_request_durability)
        {
            fs.enable_staging(scratch());
            fs.enable_append_batching();
        }
        {
            fs_maintenance worker(fs);
            const auto hold = worker.acquire();
            const auto fixed = fs.create("pin").ino;
            fs.write(fixed, 0, pinned);
            fs.cache_file(fixed, shora_fs::selection::pin);
            const auto changing = fs.create("dirty").ino;
            fs.write(changing, 0, staged);
            fs.sync();
            fs.write(changing, 39, byte_buffer{0x33});
            staged[39] = 0x33;
            const auto before = rig.metadata.scheduler->events;
            const auto plan = fs.plan_growth(7, 128);
            check(
                plan.changed() && plan.pool_zones == 6 && plan.target_pool_zones == 9 && plan.volume_zones == 3
                    && plan.target_volume_zones == 7 && plan.metadata_pages == 32 && plan.target_metadata_pages == 128
                    && plan.capacity_bytes == 3 * unit && plan.target_capacity_bytes == 7 * unit,
                "growth plan counts only unowned empty zones and reports usable bytes"
            );
            check(rig.metadata.scheduler->events == before, "planning performed a write");
            check(per_request_durability || fs.staging_stats().dirty, "planning must not drain staging");
            check(fs.grow(7, 128) == plan, "mounted plan and apply differ");
            check(
                fs.stats().capacity == 7 * unit && fs.stats().live == 8_KiB,
                "new geometry lost existing GC accounting"
            );
            check(
                fs.cache_stats().pinned_bytes == 4_KiB && !fs.staging_stats().dirty,
                "preserve pins and drain staging"
            );
            check(
                fs.read(fixed, 0, 4_KiB) == pinned && fs.read(changing, 0, 4_KiB) == staged,
                "mounted file data lost"
            );
            check(a.report_zones().size() == 9 && a.index_limit("fs/files") == 128ULL * 48, "incorrect mounted limits");
            rejects([&] { a.acquire_volume("files"); });
            rejects([&] { a.grow_volume("files", 1); });
            rejects([&] { a.append_volume("files", 6, pinned); });
            const auto after = rig.metadata.scheduler->events;
            check(!fs.grow(7, 128).changed() && !fs.grow(0, 0).changed(), "repeat growth must be a no-op");
            check(rig.metadata.scheduler->events == after, "repeat growth published another checkpoint");
            fs.write(fs.create("wide").ino, 0, dense);
            fs.sync();
            check(a.report_volume_zone("files", 3).state != zone_state::empty, "new data zones were not used");
            fs.write(changing, 0, staged);
            fs.sync();
            check(fs.collect(), "GC failed after volume growth");
            fs.sync();
            check(fs.grow(8, 0).target_metadata_pages == 128, "data-only growth changed arena size");
            check(fs.grow(0, 160).target_volume_zones == 8, "metadata-only growth changed data geometry");
        }
        a.close();
    }
    rig.restart();
    {
        auto a = rig.open(false);
        shora_fs fs(*a, "files", access::check);
        const auto events = rig.metadata.scheduler->events;
        check(fs.plan_growth(9, 192).target_pool_zones == 11, "read-only plan after remount");
        rejects([&] { fs.grow(9, 192); });
        check(rig.metadata.scheduler->events == events, "read-only call wrote to members");
        check(fs.format_version() == version && fs.stats().capacity == 8 * unit, "remount changed format or capacity");
        check(fs.read(2, 0, 4_KiB) == pinned && fs.read(3, 0, 4_KiB) == staged, "loss after detached scratch");
        check(fs.read(4, 0, dense.size()) == dense, "file spanning old and new zones");
        check(a->read_volume("neighbor", 0, 1) == byte_buffer(4_KiB, 0x12), "neighbor changed");
        check(a->read(raw, 1) == byte_buffer(4_KiB, 0xa3), "unowned raw data overwritten");
    }
    if (raid.parity())
    {
        rig.restart({0});
        auto a = rig.open(false);
        shora_fs fs(*a, "files", access::check);
        rejects([&] { fs.plan_growth(9, 192); });
        rejects([&] { fs.grow(9, 192); });
        check(fs.read(4, 0, dense.size()) == dense, "degraded recovery lost expanded extents");
    }
}

void pending_append()
{
    v9_rig rig({raid_layout::raid10, 4}, 12, 64_MiB, geometry);
    const byte_buffer bytes(128_KiB, 0x6e);
    {
        auto a = rig.create(5, 4096);
        a->create_volume("files", 4);
        shora_fs fs(*a, "files", access::format, 32, 3);
        fs.enable_append_batching(true);
        const auto ino = fs.create("batched").ino;
        fs.write(ino, 0, bytes);
        check(fs.plan_growth(6, 128).changed() && !fs.work_counters().append_batches, "planning drained an append");
        check(fs.grow(6, 128).changed() && fs.work_counters().append_bytes == bytes.size(), "pending append lost");
        check(fs.stats().live == bytes.size(), "growth omitted data drained by sync");
    }
    rig.restart();
    auto a = rig.open(false);
    shora_fs fs(*a, "files", access::check);
    check(fs.read(2, 0, bytes.size()) == bytes, "growth acknowledged a volatile append");
}

void failed_growth()
{
    v9_rig rig({raid_layout::raid10, 4}, 12, 64_MiB, geometry);
    array_options options;
    options.index_cache_id = "fs/files";
    options.index_cache_pages = 8192;
    const byte_buffer durable(4_KiB, 0x12);
    auto a = rig.create(5, 4096, options);
    a->create_volume("files", 4);
    shora_fs fs(*a, "files", access::format, 32, 3);
    fs.enable_staging(scratch());
    fs.enable_append_batching(true);
    const auto ino = fs.create("payload").ino;
    fs.write(ino, 0, durable);
    fs.sync();
    fs.cache_file(ino, shora_fs::selection::pin);
    const auto fails_io = [](auto action)
    {
        try
        {
            action();
        }
        catch (const error& e)
        {
            check(e.code == errc::io, "expected a native I/O error");
            return;
        }
        check(false, "request accepted after failed growth publication");
    };
    {
        fs_maintenance worker(fs);
        auto hold = worker.acquire();
        fs_jobs jobs(fs);
        auto& scheduler = *rig.metadata.scheduler;
        scheduler.plan = fault_plan{scheduler.events, fault_kind::io_error, 0};
        fails_io([&] { fs.grow(6, 128); });
        check(a->poisoned() && jobs.status().failed && !jobs.status().writable, "growth failure was not fenced");
        fails_io([&] { jobs.wait_writable(hold); });
        fails_io([&] { fs.require_live(); });
        fails_io([&] { fs.read(ino, 0, durable.size()); });
        fails_io([&] { fs.cache_file(ino, shora_fs::selection::prefetch); });
        fails_io([&] { fs.write(ino, 0, byte_buffer(4_KiB, 0x88)); });
        fails_io([&] { fs.write(ino, durable.size(), byte_buffer(128_KiB, 0x88)); });
        fails_io([&] { fs.sync(); });
        check(!fs.staging_stats().dirty && fs.stat(ino)->size == durable.size(), "volatile state advanced");
    }
    auto cold = rig.fork(power_cut_policy::drop_all);
    auto recovered = cold.open(false, options);
    shora_fs after(*recovered, "files", access::check);
    check(after.read(ino, 0, 256_KiB) == durable, "failed growth changed the synced prefix or exposed a later write");
}

void rejected()
{
    v9_rig rig({raid_layout::raid10, 4}, 8, 32_MiB, geometry);
    auto a = rig.create(5, 4096);
    a->create_volume("files", 3);
    a->create_volume("neighbor", 2);
    shora_fs fs(*a, "files", access::format, 32, 3);
    const auto offset = a->metadata_bytes();
    const auto before = rig.metadata.scheduler->events;
    for (const auto count : {2U, 6U, UINT32_MAX})
    {
        rejects([&] { fs.grow(count, 128); });
    }
    for (const auto pages : {1U, paged_index::max_pages, UINT32_MAX})
    {
        rejects([&] { fs.grow(4, pages); });
    }
    rig.metadata.media.back()->corrupt(offset + 17);
    rejects([&] { fs.plan_growth(4, 64); });
    rejects([&] { fs.grow(4, 64); });
    rig.metadata.media.back()->corrupt(offset + 17);
    check(rig.metadata.scheduler->events == before, "invalid growth issued member writes");
    shora_fs other(*a, "neighbor", access::format, 32, 3);
    const auto occupied = rig.metadata.scheduler->events;
    rejects([&] { fs.grow(4, 128); });
    check(rig.metadata.scheduler->events == occupied, "trailing arena did not block a combined change");
    check(fs.grow(4, 0).target_pool_zones == 6, "trailing arena blocked data-only growth");
    a->begin_maintenance(stripe_maintenance_kind::scrub);
    rejects([&] { fs.grow(5, 0); });
    a->cancel_maintenance();
    check(other.grow(0, 96).target_metadata_pages == 96, "last arena remained blocked");
}

void full_scale()
{
    v9_rig rig({raid_layout::raid6, 4});
    const byte_buffer payload(4_KiB, 0x12);
    {
        auto a = rig.create(3);
        a->create_volume("files", 3);
        shora_fs fs(*a, "files", access::format, 32, 3);
        fs.write(fs.create("data").ino, 0, payload);
        const auto plan = fs.grow(hc620_logical, 512);
        check(plan.target_pool_zones == hc620_logical, "v9 growth left unused pool capacity");
        check(plan.target_capacity_bytes == 512_MiB * hc620_logical, "HC620 usable bytes overflowed");
        check(a->journal_layout().reserved_spares == 4, "v9 physical reserve consumed");
        rejects([&] { fs.grow(hc620_logical + 1, 512); });
        a->close();
    }
    rig.restart();
    auto a = rig.open(false);
    shora_fs fs(*a, "files", access::check);
    check(!fs.plan_growth(hc620_logical, 512).changed() && fs.read(2, 0, 4_KiB) == payload, "HC620 growth replay");
}

void legacy_budget()
{
    const raid_config raid{raid_layout::raid10, 4};
    v9_rig rig(raid, 1000, 256_MiB, geometry);
    stripe_array a(rig.metadata.create(), rig.devices, 4, 4096);
    a.create_volume("files", 3);
    shora_fs fs(a, "files", access::format, 32);
    const auto before = rig.metadata.scheduler->events;
    check(a.logical_zone_limit() >= 950, "legacy fixture must reach the checkpoint budget");
    rejects([&] { fs.grow(950, 128); });
    check(
        rig.metadata.scheduler->events == before && !fs.plan_growth(3, 32).changed(),
        "legacy checkpoint refusal changed geometry"
    );
}

// The public target is a single intent. At any cut its on-disk witness
// consists of all three dimensions, the old payload and the inode metadata.
void interrupted_growth()
{
    v9_rig base({raid_layout::raid6, 4}, 10, 64_MiB, geometry);
    const byte_buffer data(20_KiB, 0xD3);
    shora_fs::attributes attrs;
    {
        auto a = base.create(4, 4096);
        a->create_volume("files", 3);
        shora_fs fs(*a, "files", access::format, 32, 3);
        const auto ino = fs.create("payload", 1, shora_fs::attributes{31, 52, 0640}).ino;
        fs.write(ino, 0, data);
        attrs = fs.stat(ino)->attrs;
        fs.sync();
        a->close();
    }

    const auto exercise = [](v9_rig& live, bool& ack, std::optional<fault_plan> plan)
    {
        auto a = live.open();
        shora_fs fs(*a, "files", access::mount);
        auto& scheduler = *live.metadata.scheduler;
        const auto start = scheduler.events;
        if (plan)
        {
            plan->event += start;
            scheduler.plan = plan;
        }
        const auto change = fs.grow(7, 128);
        ack = true;
        check(change.changed(), "growth witness unexpectedly a no-op");
        a->checkpoint();
        return scheduler.events - start;
    };
    const auto verify = [&](v9_rig& cold, bool ack)
    {
        auto a = cold.open(false);
        shora_fs fs(*a, "files", access::check);
        const auto zones = a->report_zones().size();
        const auto volume = a->report_volume("files").size();
        const auto pages = a->index_stats("fs/files").total_pages;
        const auto expanded = zones == 7 && volume == 7 && pages == 128;
        check(
            expanded || (!ack && zones == 4 && volume == 3 && pages == 32),
            "partial pool, volume or index publication"
        );
        check(
            a->index_limit("fs/files") == 48ULL * pages && fs.lookup("payload").value().attrs == attrs
                && fs.read(2, 0, data.size()) == data,
            "growth changed the old root, inode or file contents"
        );
        return expanded;
    };
    constexpr std::array policies{
        power_cut_policy::drop_all,
        power_cut_policy::persist_all,
        power_cut_policy::prefix,
        power_cut_policy::random_subset
    };
    v9_rig control(base);
    bool ack = false;
    const auto events = exercise(control, ack, {});
    check(events && ack && verify(control, true), "growth control did not commit");
    std::size_t cases = 0;
    std::size_t old = 0;
    std::size_t acknowledged = 0;
    for (auto fault :
         {fault_kind::crash_before,
          fault_kind::crash_after,
          fault_kind::torn,
          fault_kind::dropped,
          fault_kind::io_error})
    {
        for (std::size_t point = 0; point < events; ++point)
        {
            v9_rig live(base);
            bool interrupted = false;
            ack = false;
            try
            {
                exercise(live, ack, fault_plan{point, fault, 511});
            }
            catch (const power_cut_event&)
            {
                interrupted = true;
            }
            catch (const error& e)
            {
                if (fault != fault_kind::io_error || e.code != errc::io)
                {
                    throw;
                }
                interrupted = true;
            }
            check(interrupted, "growth injection did not fire");
            auto cold = live.fork(policies[cases % policies.size()], 113 + cases);
            const bool expanded = verify(cold, ack);
            old += !expanded;
            acknowledged += ack;
            cold.restart({0, 2});
            verify(cold, ack);
            cold.restart();
            auto store = checkpoint_store::assemble(cold.metadata.devices);
            if (!store.healthy())
            {
                store.begin_repair();
                complete_maintenance(store, 64_KiB);
            }
            {
                stripe_array a(std::move(store), cold.devices);
                shora_fs fs(a, "files", access::mount);
                check(fs.grow(7, 128).changed() == !expanded, "growth retry replayed an acknowledged resize");
                check(!fs.grow(7, 128).changed(), "repeated growth consumed more capacity");
                fs.write(2, 0, data);
                fs.sync();
                a.close();
            }
            cold.restart();
            auto a = cold.open(false);
            shora_fs fs(*a, "files", access::check);
            check(!fs.plan_growth(7, 128).changed() && fs.read(2, 0, data.size()) == data, "retry did not persist");
            ++cases;
        }
    }
    check(old && old < cases && acknowledged, "growth cuts did not cover both sides of certification");
    std::cout << "  growth recovery sites=" << events << " cases=" << cases << " old=" << old
              << " expanded=" << cases - old << " after acknowledgment=" << acknowledged << '\n';
}
} // namespace

void shorafs_growth_tests()
{
    for (const auto layout : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        mounted_growth(layout, false);
    }
    mounted_growth(raid_layout::raid10, true);
    if (!per_request_durability)
    {
        pending_append();
        failed_growth();
    }
    rejected();
    legacy_budget();
    full_scale();
    interrupted_growth();
}
} // namespace tau::shora::test
