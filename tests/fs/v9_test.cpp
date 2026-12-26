#include <tau/shora/fs/shora_fs.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

namespace tau::shora::test
{
namespace
{
using mode = shora_fs::mode;

array_options cold()
{
    array_options options;
    options.stripe_cache_bytes = 0;
    return options;
}

std::shared_ptr<storage_device> scratch(const char* id)
{
    return std::make_shared<memory_device>(
        std::make_shared<media_image>(id, 1_MiB),
        std::make_shared<simulation_scheduler>()
    );
}

// Make the final logical zone the only appendable non-empty tail. This
// models a persisted, unreferenced prefix after an interrupted append.
// The ordinary filesystem allocator should reuse it before any empty zone.
// No address is patched into an extent, and no filesystem lease is held.
stripe_zone_report prepare(stripe_array& array, std::uint32_t logical)
{
    array.create_volume("files", logical);
    {
        shora_fs fs(array, "files", mode::format, 0, 3);
        check(array.format_version() == 9 && fs.format_version() == 3, "native v9 with format 3");
    }
    auto last = array.report_volume_zone("files", logical - 1);
    array.write_volume("files", last.start, byte_buffer(array.stripe_bytes(), 0xa5));
    array.flush();
    return array.report_volume_zone("files", logical - 1);
}

// Redirect the sparse extent to identical bytes already owned by the
// dense file. Both the payload and the recomputed slot CRC are valid.
// The overlap is wholly outside the first 256 GiB validation window.
void reject_alias(const v9_rig& healthy, std::uint64_t sparse, std::uint64_t lba)
{
    v9_rig damaged(healthy);
    auto array = damaged.open(true, cold());
    const auto slots = array->index_stats("fs/files").entries / 2;
    for (std::uint32_t slot = 0; slot < slots; ++slot)
    {
        std::array<paged_index::index_change, 2> edit{};
        encoder raw;
        for (unsigned i = 0; i < 2; ++i)
        {
            const auto key = slot * 2ULL + i;
            const auto half = array->index_get("fs/files", key).value();
            edit[i] = {key, half};
            raw.bytes.insert(raw.bytes.end(), half.begin(), half.end());
        }
        decoder d{raw.bytes};
        if (d.u8() != 5 || d.u64() != sparse)
        {
            continue;
        }
        encoder address;
        address.u64(lba);
        std::ranges::copy(address.bytes, raw.bytes.begin() + 25);
        raw.bytes.resize(60);
        raw.u32(slot);
        const auto crc = crc32c(raw.bytes);
        raw.bytes.resize(60);
        raw.u32(crc);
        for (unsigned i = 0; i < 2; ++i)
        {
            std::ranges::copy(std::span(raw.bytes).subspan(i * 32ULL, 32), edit[i].value->begin());
        }
        array->index_apply("files", "fs/files", edit, {}, array->acquire_volume("files"));
        for (auto access : {mode::mount, mode::check})
        {
            bool rejected = false;
            try
            {
                shora_fs fs(*array, "files", access);
            }
            catch (const error& e)
            {
                rejected = e.code == errc::corrupt && std::string_view(e.what()) == "overlapping physical tree extents";
            }
            check(rejected, "must detect overlap beyond first validation window");
        }
        return;
    }
    throw std::runtime_error("missing high-LBA mapping for alias test");
}

// Exercise a populated filesystem through native expansion independently
// of the fresh full-size format and the interrupted append below.
void grown_volume(raid_config config)
{
    v9_rig rig(config);
    constexpr unsigned initial = 940;
    const auto bytes_per_zone = config.data_members() * 256_MiB;
    const auto pages = static_cast<std::uint32_t>(hc620_logical * bytes_per_zone / 8_MiB);
    const byte_buffer data(64_KiB, 23);
    std::uint64_t ino = 0;
    {
        auto array = rig.create(initial, 64_KiB, cold());
        array->create_volume("files", initial);
        {
            shora_fs fs(*array, "files", mode::format, 0, 3);
            ino = fs.create("old").ino;
            fs.write(ino, 0, data);
            fs.sync();
            check(fs.stats().capacity == initial * bytes_per_zone, "pre-growth filesystem capacity");
        }
        array->grow_pool(hc620_logical - initial);
        array->grow_volume("files", hc620_logical - initial);
        shora_fs fs(*array, "files", mode::mount);
        check(fs.read(ino, 0, data.size()) == data, "growth preserves initial file");
        fs.grow_metadata(pages);
        fs.write(ino, data.size(), data);
        fs.sync();
    }
    rig.restart();
    auto array = rig.open(false, cold());
    shora_fs fs(*array, "files", mode::check);
    check(array->index_stats("fs/files").total_pages == pages, "grown high-capacity metadata arena");
    check(fs.stats().capacity == hc620_logical * bytes_per_zone, "grown filesystem capacity");
    check(fs.read(ino, 0, data.size() * 2) == byte_buffer(128_KiB, 23), "old and new bytes after cold assembly");
}

void full_geometry(raid_config config)
{
    v9_rig rig(config);
    constexpr auto last = hc620_logical - 1;
    constexpr std::uint64_t far = (1ULL << 48) + 4093;
    constexpr auto allocation = 8_MiB + 8_KiB;
    const auto capacity = hc620_logical * 256_MiB * config.data_members();
    byte_buffer dense(8_MiB);
    for (std::size_t i = 0; i < dense.size(); ++i)
    {
        dense[i] = static_cast<std::uint8_t>((i / 4096 + i % 4096 * 31) % 251);
    }
    const byte_buffer marker{1, 2, 3, 4, 5};
    std::fill_n(dense.begin(), 8_KiB, 0);
    std::ranges::copy(marker, dense.begin() + 4093);
    std::uint64_t sparse_ino = 0;
    stripe_zone_report prefix;
    shora_fs::attributes owner;
    shora_fs::attributes directory;
    {
        auto options = cold();
        if (!per_request_durability)
        {
            options.stripe_stage = scratch("stripe-stage");
        }
        auto array = rig.create(hc620_logical, 64_KiB, options);
        prefix = prepare(*array, hc620_logical);
        check(prefix.start > UINT32_MAX && prefix.wp == prefix.start + array->stripe_bytes() / 4096, "high tail LBA");
        shora_fs fs(*array, "files", mode::mount);
        check(fs.stats().capacity == capacity, "full logical capacity");
        if (!per_request_durability)
        {
            fs.enable_append_batching(true);
        }
        const auto dir = fs.mkdir("dir").ino;
        const auto file = fs.create("dense", dir).ino;
        sparse_ino = fs.create("sparse", dir).ino;
        for (std::size_t offset = 0; offset < dense.size(); offset += 1_MiB)
        {
            fs.write(file, offset, std::span(dense).subspan(offset, 1_MiB));
        }
        fs.write(sparse_ino, far, marker);
        const auto placement = fs.work_counters();
        check(placement.placement_scans == 1 && placement.tail_hits == 8, "one full report for nine high-LBA writes");
        fs.set_attributes(file, {1001, 1002, 0640, -11, -22});
        fs.set_attributes(dir, {2001, 2002, 0750, 33, 44});
        owner = fs.stat(file)->attrs;
        directory = fs.stat(dir)->attrs;
        check(fs.extent_count(file) == 1 && fs.stat(sparse_ino)->allocated == 8_KiB, "large extent and sparse file");
        fs.sync();
        const auto tail = array->report_volume_zone("files", last);
        check(
            tail.wp == prefix.wp + allocation / 4096 && array->zone_bands()[last] != UINT32_MAX,
            "format 3 appended to the final logical zone"
        );
        check(
            array->report_volume_zone("files", last % 1024).state == zone_state::empty,
            "high zone did not alias a low index"
        );
        check(
            array->read_volume("files", prefix.wp, 1) == byte_buffer(dense.begin(), dense.begin() + 4096),
            "payload at the expected high array LBA"
        );
        if (!per_request_durability)
        {
            check(array->concurrency_stats().stripe_stage_writes > 0, "high tail used RAID staging");
        }
        // Leave the latest successful sync in the journal. No close or checkpoint.
    }
    auto verify = [&](shora_fs& fs)
    {
        const auto dir = fs.lookup("dir").value();
        const auto file = fs.lookup("dense", dir.ino).value();
        const auto sparse = fs.lookup("sparse", dir.ino).value();
        check(dir.attrs == directory && file.attrs == owner, "directory and file attributes survived");
        check(fs.stats().capacity == capacity && fs.stats().live == allocation, "allocation after replay");
        check(fs.read(file.ino, 0, dense.size()) == dense, "dense high-volume data");
        check(
            sparse.size == far + marker.size() && fs.read(sparse.ino, far, 8_KiB) == marker
                && fs.read(sparse.ino, far - 8_KiB, 8_KiB) == byte_buffer(8_KiB),
            "sparse hole and clipped EOF"
        );
        return file.ino;
    };
    rig.restart();
    {
        auto array = rig.open(true, cold());
        shora_fs fs(*array, "files", mode::mount);
        fs.configure_cache(0);
        check(
            !fs.tree_stats().payload_read && fs.tree_stats().overlap_bitmap_bytes == 8_MiB,
            "metadata-only mount with bounded overlap validation"
        );
        const auto file = verify(fs);
        const auto before = fs.tree_stats();
        check(fs.read(file, 7_MiB, 1) == byte_buffer{dense[7_MiB]}, "cached proof preserves content");
        const auto after = fs.tree_stats();
        check(
            after.slot_hits > before.slot_hits && after.slot_loads == before.slot_loads
                && after.payload_read == before.payload_read + 64_KiB,
            "reuse verified metadata but verify the payload"
        );
        array->checkpoint();
    }
    reject_alias(rig, sparse_ino, prefix.wp);
    rig.restart();
    {
        auto array = rig.open(false, cold());
        shora_fs fs(*array, "files", mode::check);
        check(!fs.cache_stats().capacity_bytes && !fs.staging_stats().capacity, "read-only without caches");
        verify(fs);
        check(rig.metadata.scheduler->events == 0, "read-only mount issued no writes");
    }
    rig.restart();
    {
        auto array = rig.open(true, cold());
        shora_fs fs(*array, "files", mode::mount);
        auto file = verify(fs);
        if (!per_request_durability)
        {
            fs.enable_staging(scratch("file-stage"));
        }
        fs.write(file, 4_MiB, byte_buffer(4_KiB, 79));
        std::fill_n(dense.begin() + 4_MiB, 4_KiB, 79);
        if (!per_request_durability)
        {
            check(fs.staging_stats().dirty == 4_KiB, "random overwrite used file staging");
        }
        fs.sync();
        owner = fs.stat(file)->attrs;
        check(
            fs.collect() && fs.stats().relocated == allocation && fs.stats().resets == 1,
            "GC moved all live high-LBA extents"
        );
        auto reclaimed = array->report_volume_zone("files", last);
        check(
            reclaimed.state == zone_state::empty && reclaimed.generation > prefix.generation,
            "GC reset the final logical zone"
        );
        verify(fs);
        fs.sync();
    }
    rig.restart();
    auto array = rig.open(false, cold());
    shora_fs fs(*array, "files", mode::check);
    verify(fs);
    std::cout << "  format 3 on v9 " << config.name() << " zones=" << hc620_logical << " bytes=" << capacity
              << " first-extent-lba=" << prefix.wp << " moved=" << allocation
              << " overlap-window=" << fs.tree_stats().overlap_bitmap_bytes << '\n';
}

// Cut the sync operation, or the FUA write itself on a D8 build. The
// mutation seals one stripe and leaves a partial tail in the same edit.
void sync_faults(raid_config config)
{
    constexpr unsigned logical = 1025;
    v9_rig base(config, logical + 4, 1_GiB, {4096, 256, 256, 0, 0});
    const auto stripe = config.data_members() * 64_KiB;
    const byte_buffer before(2 * stripe, 0x19);
    const byte_buffer patch(stripe + 4_KiB, 0x87);
    auto after = before;
    std::ranges::copy(patch, after.begin() + 60_KiB);
    shora_fs::attributes prior;
    {
        auto array = base.create(logical);
        prepare(*array, logical);
        shora_fs fs(*array, "files", mode::mount);
        auto ino = fs.create("file").ino;
        fs.write(ino, 0, before);
        fs.set_attributes(ino, {71, 72, 0640, -12, -13});
        prior = fs.stat(ino)->attrs;
        fs.sync();
        array->checkpoint();
    }
    std::optional<shora_fs::attributes> current;
    auto overwrite = [&](v9_rig& rig, std::optional<fault_plan> fault)
    {
        auto options = cold();
        if (!per_request_durability)
        {
            options.stripe_stage = scratch("partial-tail");
        }
        auto array = rig.open(true, options);
        shora_fs fs(*array, "files", mode::mount);
        // Prime an append hint and the old tree before the failure. The
        // acknowledged neighbor must never be overwritten by a stale hint.
        const auto guard = fs.create("guard").ino;
        fs.write(guard, 0, byte_buffer(stripe, 0x53));
        fs.sync();
        check(fs.read(2, 0, before.size()) == before, "prime prior extent and proofs");
        current.reset();
        auto write = [&]
        {
            fs.write(2, 60_KiB, patch);
            current = fs.stat(2)->attrs;
            check(fs.work_counters().tail_hits == 1, "sync fault must exercise an active tail");
            check(fs.read(2, 0, after.size()) == after, "publication invalidates stale tree and proof slots");
        };
        if (!per_request_durability)
        {
            write();
        }
        auto& scheduler = *rig.metadata.scheduler;
        const auto first = scheduler.events;
        if (fault)
        {
            fault->event += first;
            scheduler.plan = fault;
        }
        if (per_request_durability)
        {
            write();
        }
        else
        {
            fs.sync();
        }
        return scheduler.events - first;
    };
    auto recover = [&](v9_rig& rig, bool acknowledged)
    {
        auto array = rig.open(false, cold());
        shora_fs fs(*array, "files", mode::check);
        check(
            fs.read(fs.lookup("guard").value().ino, 0, stripe) == byte_buffer(stripe, 0x53),
            "failed update preserves adjacent durable stripe"
        );
        auto actual = fs.read(2, 0, after.size());
        const auto attrs = fs.stat(2)->attrs;
        // FUA may have committed without returning the generated timestamp.
        auto expected = prior;
        expected.ctime_ns = expected.mtime_ns = attrs.ctime_ns;
        const bool valid = current ? attrs == *current : attrs == expected && attrs.mtime_ns > 0;
        check(
            (actual == after && valid) || (!acknowledged && actual == before && attrs == prior),
            "sync recovery must preserve the complete previous or newly published transaction"
        );
    };
    v9_rig control(base);
    const auto events = overwrite(control, {});
    check(events > 0, "v9 sync fault points");
    control.restart();
    recover(control, true);
    unsigned cases = 0;
    for (auto kind :
         {fault_kind::io_error,
          fault_kind::crash_before,
          fault_kind::crash_after,
          fault_kind::torn,
          fault_kind::dropped})
    {
        for (std::size_t i = 0; i < events; ++i)
        {
            v9_rig live(base);
            bool failed = false;
            try
            {
                overwrite(live, fault_plan{i, kind, 512});
            }
            catch (const power_cut_event&)
            {
                failed = true;
            }
            catch (const error& e)
            {
                check(kind == fault_kind::io_error && e.code == errc::io, "sync must propagate device failure");
                failed = true;
            }
            check(failed, "sync fault did not reach its target");
            for (auto policy :
                 {power_cut_policy::drop_all,
                  power_cut_policy::persist_all,
                  power_cut_policy::prefix,
                  power_cut_policy::random_subset})
            {
                auto image = live.fork(policy, i + 27);
                recover(image, false);
                ++cases;
            }
        }
    }
    std::cout << "  format 3 on v9 " << config.name() << (per_request_durability ? " FUA" : " sync")
              << " recovery checks=" << cases << " sites=" << events << '\n';
}
} // namespace

void shorafs_v9_tests()
{
    for (auto layout : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        sync_faults({layout, 4});
        grown_volume({layout, 4});
        full_geometry({layout, 4});
    }
}
} // namespace tau::shora::test
