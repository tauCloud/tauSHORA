#include <tau/shora/fs/shora_fs.hpp>
#include <tau/shora/io/engine.hpp>
#include "../../apps/shorafs/band_close.hpp"
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <future>
#include <sstream>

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

// Redirect an extent to identical bytes already owned by a different
// file. Both the payload and the recomputed slot CRC are valid.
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
            check(rejected, "must detect physical overlap across files");
        }
        bool rejected = false;
        try
        {
            shora_fs::bounded_reader reader(*array, "files");
        }
        catch (const error& e)
        {
            rejected = e.code == errc::corrupt && std::string_view(e.what()) == "overlapping physical tree extents";
        }
        check(rejected, "bounded reader detects physical overlap across files");
        return;
    }
    throw std::runtime_error("missing high-LBA mapping for alias test");
}

// The highest inode is visited first, so the initial bitmap covers
// window 1. Window 0 gets either ascending or shuffled physical claims
// from three different inodes. A later ascending claim must not undo a
// reversal. Windows 2 and 3 each have one high, non-overlapping run.
void overlap_windows(bool shuffled)
{
    constexpr unsigned logical = 1540;
    v9_rig rig({raid_layout::raid10, 4}, logical + 4, 4_GiB);
    const byte_buffer data(4_KiB, 0x75);
    std::uint64_t a = 0;
    std::uint64_t b = 0;
    std::uint64_t last = 0;
    std::uint64_t anchor = 0;
    std::uint64_t high = 0;
    std::uint64_t target = 0;
    {
        auto array = rig.create(logical, 64_KiB, cold());
        array->create_volume("files", logical);
        {
            shora_fs fs(*array, "files", mode::format, 4096, 3);
            last = fs.create("last").ino;
            b = fs.create("b").ino;
            a = fs.create("a").ino;
            high = fs.create("high").ino;
            anchor = fs.create("anchor").ino;
            fs.sync();
        }
        const auto stripe = array->stripe_bytes();
        for (auto z : {3U, 513U, 1027U, 1539U})
        {
            const auto start = array->report_volume_zone("files", z).start;
            array->write_volume("files", start, byte_buffer(stripe, 0x61));
            array->flush();
            {
                shora_fs fs(*array, "files", mode::mount);
                if (z == 3)
                {
                    fs.write(shuffled ? b : a, 0, data);
                    fs.write(shuffled ? a : b, 0, data);
                    fs.write(last, 0, data);
                    target = start + stripe / 4096 + (shuffled ? 0 : 1);
                }
                else if (z == 513)
                {
                    fs.write(anchor, 0, data);
                }
                else
                {
                    fs.write(high, z == 1027 ? 0 : 8_KiB, data);
                }
                fs.sync();
            }
            const auto written = stripe / 4096 + (z == 3 ? 3 : 1);
            check(array->report_volume_zone("files", z).wp == start + written, "expected physical window");
            array->manage_volume("files", z, zone_op::finish);
        }
        array->flush();
        array->checkpoint();
    }
    rig.restart();
    {
        auto array = rig.open(true, cold());
        for (auto access : {mode::mount, mode::check, mode::bounded_check})
        {
            shora_fs fs(*array, "files", access);
            const auto stats = fs.tree_stats();
            check(stats.nodes_read == (shuffled ? 12U : 6U), "one extra traversal only for an unordered window");
            check(stats.overlap_bitmap_bytes == 8_MiB, "reuse a single overlap bitmap");
            check(fs.read(a, 0, data.size()) == data && fs.read(high, 8_KiB, data.size()) == data, "high window data");
        }
    }
    reject_alias(rig, a, target);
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
        shora_fs::bounded_reader reader(*array, "files");
        const auto dir = reader.lookup("dir").value();
        const auto file = reader.lookup("dense", dir.ino).value();
        check(
            reader.read(file.ino, 0, dense.size()) == dense && reader.read(sparse_ino, far, 8_KiB) == marker,
            "bounded high-LBA data"
        );
        check(!rig.metadata.scheduler->events, "bounded reader issued writes");
    }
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
void sync_faults(raid_config config, bool early)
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
            options.checkpoint_page_target = early ? 1 : 0;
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
            const auto checkpoints = array->concurrency_stats().full_checkpoints;
            fs.sync();
            if (early)
            {
                const auto stats = array->concurrency_stats();
                check(
                    stats.full_checkpoints == checkpoints + 1 && stats.last_commit.page_bytes,
                    "page target did not checkpoint the overwrite"
                );
            }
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
    std::cout << "  format 3 on v9 " << config.name()
              << (per_request_durability ? " FUA"
                  : early                ? " early"
                                         : " sync")
              << " recovery checks=" << cases << " sites=" << events << '\n';
}

// A single open slot, charged to the logical zone. No stream can
// bypass max_open, max_active, a lease check or a durability barrier.
void retained_band()
{
    const byte_buffer bytes(1_MiB, 0xd3);
    auto opened = [](const v9_rig& rig, std::size_t expected)
    {
        for (const auto& image : rig.media)
        {
            const auto n = std::ranges::count_if(
                image->zones,
                [](const auto& zone)
                { return zone.state == zone_state::implicit_open || zone.state == zone_state::explicit_open; }
            );
            check(std::cmp_equal(n, expected), "wrong physical band retention");
        }
    };
    for (std::uint32_t limit : {2, 4})
    {
        v9_rig rig({raid_layout::raid10, 4}, 12, 256_MiB, {4096, 512, 512, limit, 5});
        auto array = rig.create(8);
        array->create_volume("v", 6);
        array->create_volume("other", 2);
        auto lease = array->acquire_volume("v");
        array->create_index("v", "user", 16, 16, lease);
        stripe_array::index_update edit{"user", {}, byte_buffer(8, 1), true, true};
        const auto write = [&](unsigned index, bool fua = false)
        {
            auto z = array->report_volume_zone("v", index);
            array->write_volume("v", z.wp, bytes, lease, &edit, default_stripe_verification, fua);
        };
        const auto exhausted = [&](unsigned index)
        {
            try
            {
                write(index);
            }
            catch (const error& e)
            {
                return e.code == errc::resource && !array->poisoned();
            }
            return false;
        };
        write(0);
        opened(rig, limit == 4);
        rejects([&] { array->write_volume("v", 0, bytes, {}, &edit); });
        rejects([&] { array->write_volume("v", 0, bytes, lease, &edit); });
        opened(rig, limit == 4);
        write(0);
        opened(rig, limit == 4);
        write(1);
        opened(rig, limit == 4);
        if (limit == 2)
        {
            check(exhausted(2), "no physical headroom still charges logical opens");
            array->flush();
            continue;
        }
        write(2);
        check(exhausted(3), "logical open budget exhausted");
        array->manage_volume("v", 0, zone_op::close, lease);
        write(3);
        opened(rig, 1);
        array->manage_volume("v", 3, zone_op::close, lease);
        opened(rig, 0);
        check(exhausted(4), "closed zones still charge the active budget");
        write(3);
        array->manage_volume("v", 3, zone_op::reset, lease);
        opened(rig, 0);
        write(4);
        opened(rig, 1);
        write(4, true);
        opened(rig, 0);
        write(4);
        opened(rig, 1);
        write(4);
        opened(rig, 0);
        write(2);
        opened(rig, 1);
        {
            auto other = array->acquire_volume("other");
            opened(rig, 0);
            write(2);
            opened(rig, 0);
        }
        write(1);
        opened(rig, 1);
        array->checkpoint();
        opened(rig, 0);
        write(1);
        array->begin_maintenance(stripe_maintenance_kind::rebalance);
        opened(rig, 0);
        write(1);
        array->close();
        opened(rig, 0);
    }
}

// Interleave FLUSH with the next physical completion before that
// ticket installs. The barrier owes the caller only the earlier edit.
void retained_overlap(io::backend backend)
{
    v9_rig rig({raid_layout::raid10, 4}, 12, 256_MiB, {4096, 1024, 1024, 4, 5});
    array_options opts;
    opts.io = std::make_shared<io::engine>(backend, 4217);
    opts.threads = 1;
    opts.commit_interval = std::chrono::hours(1);
    std::unique_ptr<stripe_array> array;
    unsigned seen = 0;
    opts.test_hook = [&](const char* point, std::uint64_t)
    {
        if (std::string_view(point) == "ticket.written" && ++seen == 2)
        {
            std::async(std::launch::async, [&] { array->flush(); }).get();
        }
        return false;
    };
    array = rig.create(8, 64_KiB, opts);
    array->create_volume("v", 6);
    auto lease = array->acquire_volume("v");
    array->create_index("v", "user", 16, 16, lease);
    const stripe_array::index_update edit{"user", {}, byte_buffer(8, 1), true, true};
    const byte_buffer data(1_MiB, 0xda);
    for (unsigned i = 0; i < 3; ++i)
    {
        array->write_volume("v", i * data.size() / 4096, data, lease, &edit);
    }
    check(seen == 3, "overlapping write completed");
    check(
        rig.media.front()->zones.at(array->zone_bands().front()).state == zone_state::implicit_open,
        "stream reopened after flush"
    );
    array->close();
    auto cut = rig.fork(power_cut_policy::drop_all);
    check(
        std::ranges::none_of(
            cut.media.front()->zones,
            [](const auto& z) { return z.state == zone_state::implicit_open; }
        ),
        "clean shutdown closed stream"
    );
    auto restart = cut.open(false);
    for (unsigned i = 0; i < 3; ++i)
    {
        check(
            restart->read_volume("v", i * data.size() / 4096, data.size() / 4096) == data,
            "shutdown persisted every ticket"
        );
    }
}

// Three simultaneous zones compete for a single physical CLOSE slot.
// A timed commit and an explicit flush can drain the slot between any
// two writes. Discard every volatile device buffer after clean shutdown.
void retained_streams(io::backend backend)
{
    v9_rig rig({raid_layout::raid5, 4}, 10, 256_MiB, {4096, 4096, 4096, 7, 8});
    array_options opts;
    opts.io = std::make_shared<io::engine>(backend, 17);
    opts.threads = 1;
    opts.commit_interval = std::chrono::milliseconds(3);
    auto array = rig.create(6, 64_KiB, opts);
    array->create_volume("v", 6);
    auto lease = array->acquire_volume("v");
    array->create_index("v", "user", 16, 16, lease);
    const stripe_array::index_update edit{"user", {}, byte_buffer(8, 1), true, true};
    constexpr std::uint64_t stride = 1_MiB / 4096;
    auto data = [](unsigned zone, unsigned block) { return byte_buffer(1_MiB, zone * 8 + block + 1); };
    auto write = [&](unsigned zone)
    {
        const auto start = array->report_volume_zone("v", zone).start;
        for (unsigned i = 0; i < 8; ++i)
        {
            array->write_volume("v", start + i * stride, data(zone, i), lease, &edit);
            if (i % 4 == 3)
            {
                array->flush();
            }
        }
    };
    auto a = std::async(std::launch::async, write, 0);
    auto b = std::async(std::launch::async, write, 1);
    write(2);
    a.get();
    b.get();
    array->close();
    auto cut = rig.fork(power_cut_policy::drop_all);
    auto restart = cut.open(false);
    for (unsigned zone = 0; zone < 3; ++zone)
    {
        const auto start = restart->report_volume_zone("v", zone).start;
        for (unsigned i = 0; i < 8; ++i)
        {
            check(restart->read_volume("v", start + i * stride, stride) == data(zone, i), "lost concurrent stream");
        }
    }
}

// The counted adapter accepts a single queued run but faults each
// 2 MiB piece independently. The second piece can fail after advancing
// a physical write pointer, before any part of the new edit is visible.
void grouped_append_runs()
{
    const auto data = [](unsigned i) { return byte_buffer(1_MiB, static_cast<std::uint8_t>(i + 1)); };
    enum class limit
    {
        none,
        queue,
        bytes
    };
    const auto run = [&](unsigned bad, bool mixed, limit budget)
    {
        const bool limited = budget != limit::none;
        v9_rig rig({raid_layout::raid10, 4}, 12, 256_MiB, {4096, 4096, 4096, 4, 8});
        std::array<std::shared_ptr<native_io_counts>, 4> counts;
        for (unsigned i = 0; i < 4; ++i)
        {
            counts[i] = std::make_shared<native_io_counts>();
            counts[i]->queued_write_bytes = mixed && i == 2 ? 2_MiB : 4_MiB;
            rig.devices[i] = std::make_shared<counted_zoned_device>(rig.devices[i], counts[i]);
        }
        array_options opts;
        opts.io = std::make_shared<io::engine>(io::backend::simulated, 42);
        if (budget == limit::queue)
        {
            opts.queue_depth = 1;
        }
        if (budget == limit::bytes)
        {
            // The four member runs fit exactly, but the possible carry does not.
            opts.writeback_bytes = 16_MiB;
        }
        auto array = rig.create(8, 64_KiB, opts);
        array->create_volume("v", 8);
        shora_fs fs(*array, "v", mode::format, 8192, 3);
        fs.enable_append_batching(true, 8_MiB, true);
        const auto ino = fs.create("group").ino;
        const auto append = [&](unsigned first)
        {
            for (unsigned i = first; i < first + 8; ++i)
            {
                fs.write(ino, i * 1_MiB, data(i));
            }
        };
        const auto before = array->concurrency_stats().admissions;
        append(0);
        const auto admissions = array->concurrency_stats().admissions - before;
        check(limited ? admissions > 1 : admissions == 1, "single append respects queue budget");
        for (const auto& c : counts)
        {
            check(c->large_runs == (mixed || limited ? 0U : 1U), "respect smallest member limit");
            check(c->written == 4_MiB, "write every grouped shard exactly once");
        }
        fs.sync();
        if (bad < 4)
        {
            unsigned pieces = 0;
            counts[bad]->before_write = [&]
            {
                if (++pieces == 2)
                {
                    throw error(errc::io, "partial grouped run");
                }
            };
            rejects([&] { append(8); });
            counts[bad]->before_write = {};
            check(array->poisoned() && pieces == 2, "failed append poisoned without retry");
            rejects([&] { fs.sync(); });
        }
        else
        {
            append(8);
            append(16);
            fs.sync();
            if (!limited)
            {
                for (const auto& c : counts)
                {
                    check(c->commands == 2, "only close on sync");
                }
            }
        }
        for (auto policy : {power_cut_policy::drop_all, power_cut_policy::persist_all})
        {
            auto cut = rig.fork(policy);
            auto restart = cut.open(false, cold());
            shora_fs recovered(*restart, "v", mode::check);
            const unsigned count = bad < 4 ? 8 : 24;
            check(recovered.stat(ino)->size == count * 1_MiB, "append publishes only complete groups");
            for (unsigned i = 0; i < count; ++i)
            {
                check(recovered.read(ino, i * 1_MiB, 1_MiB) == data(i), "cold grouped content");
            }
        }
    };
    for (unsigned slot = 0; slot <= 4; ++slot)
    {
        run(slot, false, limit::none);
    }
    run(4, true, limit::none);
    run(4, false, limit::queue);
    run(4, false, limit::bytes);
}

byte_buffer stage_pages(shora_fs& fs, std::uint64_t ino, byte_buffer expected, unsigned pages, bool scattered)
{
    for (unsigned i = 0; i < pages; ++i)
    {
        const auto offset = i * (scattered ? 8_KiB : 4_KiB);
        auto data = std::span(expected).subspan(offset, 4_KiB);
        std::ranges::fill(data, static_cast<std::uint8_t>(i + 1));
        fs.write(ino, offset, data);
    }
    return expected;
}

// No RESET, OPEN or FINISH commands in these small, partially filled bands.
std::size_t member_closes(const v9_rig& rig, std::size_t first)
{
    return std::ranges::count_if(
        std::span(rig.metadata.scheduler->trace).subspan(first),
        [](const auto& s) { return s.ends_with(":zone-management"); }
    );
}

void mount_band_close()
{
    using cli::band_close_mode;
    using cli::band_close_policy;
    const auto fallback = [](bool pipeline, unsigned format, unsigned native)
    {
        band_close_policy policy;
        policy.resolve(true, pipeline, format, native);
        check(!policy.deferred, "ineligible Linux mount kept immediate CLOSE");
        policy.requested = band_close_mode::deferred;
        rejects([&] { policy.resolve(true, pipeline, format, native); });
    };
    fallback(false, 3, 9);
    fallback(true, 2, 9);
    fallback(true, 3, 8);
    if (per_request_durability)
    {
        fallback(true, 3, 9);
        return;
    }

    // Three full-stripe appends fit in one band. With no other writer
    // or timer, only sync can end the deferred stream.
    byte_buffer data(3_MiB);
    for (unsigned i = 0; i < 3; ++i)
    {
        std::ranges::fill(std::span(data).subspan(i * 1_MiB, 1_MiB), static_cast<std::uint8_t>(i + 1));
    }
    auto run = [&](bool physical, band_close_mode request, bool defer)
    {
        v9_rig rig({raid_layout::raid10, 4}, 12, 256_MiB, {4096, 1024, 1024, 4, 8});
        auto array = rig.create(8);
        array->create_volume("v", 8);
        shora_fs fs(*array, "v", mode::format, 0, 3);
        band_close_policy policy{request};
        policy.resolve(physical, true, fs.format_version(), array->format_version());
        std::ostringstream report;
        policy.append(report);
        const std::string field = defer ? R"(,"defer_band_close":1)" : R"(,"immediate_band_close":1)";
        check(
            report.str() == field + R"(,"band_close_auto":)" + (request == band_close_mode::automatic ? "1" : "0"),
            "wrong mount CLOSE policy"
        );
        fs.enable_append_batching(true, 0, policy.deferred);
        const auto ino = fs.create("probe").ino;
        fs.sync();
        const auto& trace = rig.metadata.scheduler->trace;
        const auto first = trace.size();
        for (std::size_t offset = 0; offset < data.size(); offset += 1_MiB)
        {
            fs.write(ino, offset, std::span(data).subspan(offset, 1_MiB));
        }
        check(member_closes(rig, first) == (defer ? 0U : 12U), "CLOSE during appends");
        const auto sync = trace.size();
        fs.sync();
        check(member_closes(rig, first) == (defer ? 4U : 12U), "CLOSE after sync");
        const auto flush = sync + (defer ? 4 : 0);
        for (unsigned i = 0; i < 4; ++i)
        {
            check(!defer || trace.at(sync + i).ends_with(":zone-management"), "CLOSE before data flush");
            check(trace.at(flush + i).ends_with(":flush"), "flush every member");
            check(
                std::ranges::count(rig.media[i]->zones, zone_state::closed, &physical_zone::state) == 1,
                "sync closed the partial band on each member"
            );
        }
        check(trace.at(flush + 4).find(":fua:") != std::string::npos, "journal FUA follows data flush");
        auto cut = rig.fork(power_cut_policy::drop_all);
        auto restart = cut.open(false, cold());
        shora_fs recovered(*restart, "v", mode::check);
        check(recovered.read(ino, 0, data.size()) == data, "cold pipeline contents");
    };
    run(true, band_close_mode::automatic, true);
    run(true, band_close_mode::immediate, false);
    run(true, band_close_mode::deferred, true);
    run(false, band_close_mode::automatic, false);
    run(false, band_close_mode::deferred, true);
}

// One worker turn followed by a sync drain. Drop both staging devices
// at the return from sync, without closing the array or checkpointing.
void packed_band()
{
    const byte_buffer seed(1536_KiB, 0xf0);
    auto run = [&](raid_layout layout, bool defer, bool scattered, unsigned pages, std::size_t closes)
    {
        const raid_config config{layout, 4};
        v9_rig rig(config, 12, 256_MiB, {4096, 1024, 1024, 4, 8});
        array_options options;
        options.stripe_stage = scratch("stripe");
        auto array = rig.create(8, 64_KiB, options);
        array->create_volume("v", 8);
        shora_fs fs(*array, "v", mode::format, 8192, 3);
        fs.enable_append_batching(true, 0, defer);
        fs.enable_staging(scratch("file"), true);
        const auto ino = fs.create("probe").ino;
        fs.write(ino, 0, seed);
        fs.sync();
        array->checkpoint();

        const auto first = rig.metadata.scheduler->events;
        const auto expected = stage_pages(fs, ino, seed, pages, scattered);
        if (pages == 192)
        {
            check(fs.writeback_step(), "first proactive drain");
            check(fs.staging_stats().packed_runs == (scattered ? 1U : 0U), "only scattered ranges are packed");
            check(member_closes(rig, first) == (scattered && defer ? 0U : 4U), "worker CLOSE policy");
        }
        fs.sync();
        auto cut = rig.fork(power_cut_policy::drop_all);
        check(member_closes(rig, first) == 4 * closes, "CLOSE count after drain");
        const auto stats = fs.staging_stats();
        check(!stats.dirty && stats.packed_ranges == (scattered ? pages : 0), "complete packed drain");
        for (const auto& missing : checksum_losses(config))
        {
            if (!missing.empty() && layout == raid_layout::stripe)
            {
                continue;
            }
            cut.restart(missing);
            auto restart = cut.open(false, cold());
            shora_fs recovered(*restart, "v", mode::check);
            check(recovered.read(ino, 0, expected.size()) == expected, "packed data after staging and member loss");
        }
    };
    for (auto layout : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        run(layout, false, true, 192, 3);
        run(layout, true, true, 192, 1);
    }
    run(raid_layout::raid10, true, false, 192, 1);
    // 256 + 256 + 64 KiB. A 128 KiB RAID5 carry rounds the last short
    // pack up to a stripe, but the pack itself must not retain the slot.
    run(raid_layout::raid5, true, true, 144, 2);
}

// Each successive RAID5 pack leaves 64, 128 and 0 KiB staged. Cut
// either remaining pack or the sync after the first worker turn.
void packed_cuts()
{
    v9_rig base({raid_layout::raid5, 4}, 12, 256_MiB, {4096, 1024, 1024, 4, 8});
    const byte_buffer seed(1536_KiB, 0xf0);
    byte_buffer expected;
    std::uint64_t ino = 0;
    {
        auto array = base.create(8);
        array->create_volume("v", 8);
        shora_fs fs(*array, "v", mode::format, 8192, 3);
        ino = fs.create("probe").ino;
        fs.write(ino, 0, seed);
        fs.sync();
        array->checkpoint();
    }
    const auto exercise = [&](v9_rig& rig, std::optional<fault_plan> fault)
    {
        array_options options;
        options.stripe_stage = scratch("stripe");
        auto array = rig.open(true, options);
        shora_fs fs(*array, "v", mode::mount);
        fs.enable_append_batching(true, 0, true);
        fs.enable_staging(scratch("file"), true);
        expected = stage_pages(fs, ino, seed, 192, true);
        check(fs.writeback_step() && fs.staging_stats().dirty == 512_KiB, "first pack handed off");
        auto& scheduler = *rig.metadata.scheduler;
        const auto first = scheduler.events;
        if (fault)
        {
            fault->event += first;
            scheduler.plan = fault;
        }
        try
        {
            fs.sync();
        }
        catch (const error& e)
        {
            check(fault && fault->fault == fault_kind::io_error && e.code == errc::io, "packed sync device error");
            if (scheduler.trace.at(fault->event).ends_with(":zone-management"))
            {
                check(array->poisoned() && !fs.staging_stats().dirty, "deferred CLOSE poisons after drain");
                rejects([&] { array->flush(); });
            }
            return std::size_t{};
        }
        catch (const power_cut_event&)
        {
            check(fault && fault->fault != fault_kind::io_error, "unexpected cut");
            return std::size_t{};
        }
        check(!fault, "packed fault did not fire");
        check(member_closes(rig, first) == 4, "one deferred CLOSE per drive");
        return scheduler.events - first;
    };
    v9_rig control(base);
    const auto sites = exercise(control, {});
    check(sites > 4, "missing packed fault sites");
    const auto trace = std::span(control.metadata.scheduler->trace).last(sites);
    for (auto kind :
         {fault_kind::io_error,
          fault_kind::crash_before,
          fault_kind::crash_after,
          fault_kind::torn,
          fault_kind::dropped})
    {
        for (std::size_t i = 0; i < sites; ++i)
        {
            v9_rig rig(base);
            check(!exercise(rig, fault_plan{i, kind, 512}), "failed packed sync");
            for (auto policy :
                 {power_cut_policy::drop_all,
                  power_cut_policy::persist_all,
                  power_cut_policy::prefix,
                  power_cut_policy::random_subset})
            {
                auto cut = rig.fork(policy, i + 17);
                auto restart = cut.open(false, cold());
                shora_fs recovered(*restart, "v", mode::check);
                const auto actual = recovered.read(ino, 0, seed.size());
                const auto closing = trace[i].ends_with(":zone-management");
                check(actual == seed || (!closing && actual == expected), "packed cut exposed partial data");
            }
        }
    }
    std::cout << "  RAID5 packed sync fault sites=" << sites << '\n';
}

void retained_cuts()
{
    constexpr auto config = raid_config{raid_layout::raid5, 4};
    const byte_buffer prefix(1_MiB, 0x28);
    const byte_buffer suffix(1_MiB, 0xf6);
    v9_rig base(config, 16, 512_MiB, {4096, 4096, 4096, 4, 8});
    std::uint64_t ino = 0;
    {
        auto array = base.create(12);
        array->create_volume("files", 12);
        shora_fs fs(*array, "files", mode::format, 0, 3);
        rejects([&] { fs.enable_append_batching(false, 0, true); });
        fs.enable_append_batching(true, 0, true);
        ino = fs.create("probe").ino;
        fs.write(ino, 0, prefix);
        fs.sync();
        array->checkpoint();
    }
    for (int fault = -1; fault < 6; ++fault)
    {
        v9_rig live(base);
        auto array = live.open(true);
        shora_fs fs(*array, "files", mode::mount);
        fs.enable_append_batching(true, 0, true);
        fs.write(ino, 1_MiB, suffix);
        auto& scheduler = *live.metadata.scheduler;
        const auto first = scheduler.events;
        if (fault < 0)
        {
            auto cut = live.fork(power_cut_policy::persist_all);
            auto restart = cut.open(true);
            shora_fs writer(*restart, "files", mode::mount);
            writer.enable_append_batching(true, 0, true);
            check(writer.stat(ino)->size == 1_MiB, "uncommitted stream stayed hidden");
            writer.write(ino, 1_MiB, suffix);
            writer.sync();
            check(writer.read(ino, 1_MiB, 1_MiB) == suffix, "restart reconciled physical drift");
            fs.sync();
        }
        else
        {
            scheduler.plan = fault_plan{first + static_cast<unsigned>(fault) % 4, fault_kind::io_error, 0};
            if (fault == 4)
            {
                rejects([&] { array->close(); });
            }
            else if (fault == 5)
            {
                // A smaller ticket must end the stream before issuing new data.
                rejects([&] { fs.write(ino, 2_MiB, byte_buffer(64_KiB, 0x8a)); });
            }
            else
            {
                rejects([&] { fs.sync(); });
            }
            check(array->poisoned(), "failed deferred close poisons array");
            rejects([&] { array->flush(); });
        }
        check(scheduler.trace.at(first).ends_with(":zone-management"), "deferred close precedes flush");
        auto cut = live.fork(power_cut_policy::drop_all);
        auto restart = cut.open(false);
        shora_fs recovered(*restart, "files", mode::check);
        check(recovered.read(ino, 0, 1_MiB) == prefix, "old extent survives failed CLOSE");
        check(recovered.stat(ino)->size == (fault < 0 ? 2_MiB : 1_MiB), "only durable stream published");
        if (fault < 0)
        {
            check(recovered.read(ino, 1_MiB, 1_MiB) == suffix, "completed deferred stream survives cut");
        }
    }
}
} // namespace

void shorafs_v9_tests()
{
    mount_band_close();
    overlap_windows(false);
    overlap_windows(true);
    if (!per_request_durability)
    {
        retained_band();
        retained_overlap(io::backend::simulated);
        retained_overlap(io::backend::threads);
        retained_streams(io::backend::simulated);
        retained_streams(io::backend::threads);
        retained_cuts();
        packed_band();
        packed_cuts();
        grouped_append_runs();
    }
    for (auto layout : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        sync_faults({layout, 4}, false);
        if (!per_request_durability)
        {
            sync_faults({layout, 4}, true);
        }
        grown_volume({layout, 4});
        full_geometry({layout, 4});
    }
}
} // namespace tau::shora::test
