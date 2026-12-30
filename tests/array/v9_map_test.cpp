#include "../support/cases.hpp"
#include "../support/v9.hpp"

namespace tau::shora::test
{
namespace
{
struct page_entry
{
    std::uint64_t generation;
    std::uint32_t slot, crc;
    bool operator==(const page_entry&) const = default;
};

std::vector<page_entry> map_root(const v9_rig& rig, std::uint64_t offset)
{
    const auto store = checkpoint_store::assemble(rig.metadata.devices, false);
    decoder d{store.payload()};
    check(
        d.string() == "tauSHORA-native" && d.u32() == 9 && d.u32() == 1 && d.u32() == rig.media.front()->zones.size()
            && d.u64() == offset && d.u64() == store.membership_epoch(),
        "v9 root and arena identity"
    );
    const auto length = d.u32();
    const auto count = d.u32();
    check(count == (length + 3999) / 4000 && store.payload().size() == 55 + count * 16, "v9 compact directory");
    std::vector<page_entry> directory;
    directory.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i)
    {
        page_entry ref{d.u64(), d.u32(), d.u32()};
        directory.push_back(ref);
        check(ref.slot / 2 == i && ref.generation <= store.sequence(), "v9 slot pair and generation");
        const auto bytes = store.read_auxiliary(0, offset + ref.slot * 4_KiB, 4_KiB);
        decoder page{bytes};
        check(
            crc32c(bytes) == ref.crc && page.string() == "tauSHORA-native-page" && page.u32() == 1
                && page.string() == store.incarnation() && page.u64() == ref.generation && page.u64() == offset
                && page.u32() == i && page.u32() == ref.slot && page.u32() == std::min(4000U, length - 4000 * i)
                && page.pos == 96,
            "certified v9 map page and path"
        );
    }
    d.end();
    return directory;
}

void patch32(byte_buffer& bytes, std::size_t at, std::uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
    {
        bytes.at(at + i) = static_cast<std::uint8_t>(value >> (8 * i));
    }
}

// Populate one leaf per write in the checksum tree and each of two
// identically shaped user trees. Recovery gets exactly one selected ID.
void index_recovery_cache()
{
    v9_rig rig({raid_layout::mirror, 2}, 90, 128_MiB, {4096, 128, 128, 0, 0});
    array_options options;
    options.index_cache_id = "fs/data";
    options.index_cache_pages = paged_index::max_array_cache_pages;
    std::uint64_t first{};
    {
        auto array = rig.create(80, 4_KiB, options);
        array->create_volume("v", 80);
        auto lease = array->acquire_volume("v");
        std::vector<paged_index::index_change> changes;
        for (unsigned i = 0; i < 80; ++i)
        {
            changes.push_back({i * 64ULL, paged_index::index_payload{}});
            array->append_volume("v", i, byte_buffer(4_KiB, 0x17), lease);
        }
        first = array->metadata_bytes();
        for (const auto* id : {"fs/data", "fs/data2"})
        {
            array->create_index("v", id, 8192, 256, lease);
            array->index_apply("v", id, changes, {}, lease);
        }
        array->checkpoint();
        check(
            array->index_stats("fs/data").cached_pages > 64 && array->checksum_stats()->cached_pages > 64,
            "creation retains certified pages for the selected trees"
        );
        check(array->index_stats("fs/data2").cached_pages == 64, "another index retains its default budget");
        array->close();
    }
    rig.restart();
    {
        auto defaults = rig.open(false);
        check(
            defaults->index_stats("fs/data").cached_pages == 64 && defaults->checksum_stats()->cached_pages == 64,
            "cache budgets are volatile"
        );
    }
    for (auto limit : {std::size_t{1}, std::size_t{4096}, paged_index::max_array_cache_pages})
    {
        options.index_cache_pages = limit;
        auto a = rig.open(false, options);
        const auto f = a->index_stats("fs/data");
        const auto c = *a->checksum_stats();
        check(
            f.cached_pages == std::min<std::size_t>(f.used_pages, limit)
                && c.cached_pages == std::min<std::size_t>(c.used_pages, limit)
                && a->index_stats("fs/data2").cached_pages == 64,
            "assembly retains checked pages only for the exact selected trees"
        );
        for (unsigned i = 0; i < 80; ++i)
        {
            check(a->index_get("fs/data", i * 64ULL).has_value(), "cached index lookup");
            check(a->read_volume("v", i * 128ULL, 1) == byte_buffer(4_KiB, 0x17), "checked sparse stripe");
        }
        check(
            (a->index_stats("fs/data").reads == f.reads) == (limit > 1)
                && (a->checksum_stats()->reads == c.reads) == (limit > 1),
            "no second metadata pass when both trees fit"
        );
    }
    for (auto limit : {std::size_t{0}, paged_index::max_array_cache_pages + 1})
    {
        options.index_cache_pages = limit;
        rejects([&] { rig.open(false, options); });
    }
    // A strict scrub must still inspect every replica, even after the
    // assembler cached a checked copy of every reachable page.
    options.index_cache_pages = 4096;
    auto warm = rig.open(false, options);
    rig.metadata.media.front()->corrupt(first + 128);
    rejects([&] { warm->scrub(); });
}

void map_budget()
{
    v9_rig rig({raid_layout::mirror, 2}, 6, 16_MiB, {4096, 32, 28, 0, 0});
    const byte_buffer large(paged_index::max_context, 0x6a);
    {
        auto array = rig.create(4, 4096);
        array->create_volume("v", 2);
        const auto lease = array->acquire_volume("v");
        for (unsigned i = 0; i < 8; ++i)
        {
            array->create_index("v", std::to_string(i), 64, 24, lease);
        }
        for (unsigned i = 0; i < 7; ++i)
        {
            array->index_apply("v", std::to_string(i), {}, large, lease);
        }
        array->checkpoint();
        const auto budget = array->checkpoint_budget();
        check(
            budget.fits() && budget.map_required_bytes > checkpoint_store::max_payload
                && budget.required_bytes < checkpoint_store::max_payload,
            "v9 embedded roots can span more than the v8 payload limit"
        );
        const auto before = rig.metadata.scheduler->events;
        rejects([&] { array->index_apply("v", "7", {}, large, lease); });
        check(
            rig.metadata.scheduler->events == before && array->index_context("7").empty(),
            "a full v9 map rejects a larger context before mutation"
        );
        array->index_apply("v", "0", {}, byte_buffer{}, lease);
        array->index_apply("v", "7", {}, large, lease);
        array->close();
    }
    rig.restart();
    auto array = rig.open(false);
    check(
        array->index_context("0").empty() && array->index_context("1") == large && array->index_context("7") == large,
        "released directory space is reusable and recoverable"
    );
}

// Recompute the native page checksum and recertify the root. Reassembly
// must also validate the page's own identity and canonical representation.
void malformed(const v9_rig& base, std::uint64_t offset, std::size_t field, bool page)
{
    v9_rig broken(base);
    {
        auto store = checkpoint_store::assemble(broken.metadata.devices);
        auto root = store.payload();
        if (page)
        {
            const auto last = root.size() - 16;
            decoder ref{std::span(root).subspan(last)};
            ref.u64();
            auto address = offset + ref.u32() * 4_KiB;
            auto bytes = store.read_auxiliary(0, address, 4_KiB);
            bytes.at(field) ^= 1;
            store.write_auxiliary(address, bytes);
            patch32(root, last + 12, crc32c(bytes));
        }
        else
        {
            root.at(field) ^= 1;
        }
        store.commit(root);
    }
    broken.restart();
    rejects([&] { broken.open(false); });
}

// Re-encode the same graph in reverse physical order. Two good copies
// of one page must never disguise a duplicate slot in the directory.
void pooled_map(const v9_rig& base, std::uint64_t offset)
{
    v9_rig rig(base);
    const auto entries = map_root(rig, offset);
    const auto count = static_cast<std::uint32_t>(entries.size());
    {
        auto store = checkpoint_store::assemble(rig.metadata.devices);
        auto root = store.payload();
        patch32(root, 23, 2);
        for (unsigned i = 0; i < count; ++i)
        {
            auto bytes = store.read_auxiliary(0, offset + entries[i].slot * 4_KiB, 4_KiB);
            const auto slot = 3 * count - i;
            patch32(bytes, 88, slot);
            store.write_auxiliary(offset + slot * 4_KiB, bytes);
            patch32(root, 55 + i * 16 + 8, slot);
            patch32(root, 55 + i * 16 + 12, crc32c(bytes));
        }
        store.commit(root);
    }
    rig.restart();
    unsigned batches = 0;
    const auto first = checkpoint_store::media_size + offset + (2 * count + 1) * 4_KiB;
    rig.metadata.media.front()->corrupt(first + 117);
    rig.metadata.simulated.front()->observe_read = [&](auto at, auto bytes)
    { batches += at == first && bytes.size() == count * 4_KiB; };
    check(rig.open(false)->has_index("user") && batches == 1, "pooled map lost batched recovery or replica retry");
    rig.restart();
    {
        auto store = checkpoint_store::assemble(rig.metadata.devices);
        auto root = store.payload();
        patch32(root, 55 + 16 + 8, 3 * count);
        store.commit(root);
    }
    rig.restart();
    try
    {
        rig.open(false);
        check(false, "accepted a shared native slot");
    }
    catch (const error& e)
    {
        check(e.code == errc::corrupt, "duplicate reached page I/O");
    }
}

// Cover the highest legal member bit, a stale unowned open zone and
// a failed physical FINISH after its logical journal commit.
void reclaim_inventory()
{
    constexpr std::uint32_t members = 10;
    v9_rig rig({raid_layout::stripe, members}, 9, 32_MiB, {4096, 32, 28, 0, 0});
    const byte_buffer original(members * 4_KiB, 0x53);
    const byte_buffer fresh(members * 4_KiB, 0x67);
    std::uint32_t band = UINT32_MAX;
    {
        auto a = rig.create(5, 4096);
        a->append(0, original, true);
        band = a->zone_bands()[0];
    }
    // Member nine alone has stale resource state after a restart.
    constexpr auto spare = 8U;
    rig.devices.back()->manage_zone(spare, zone_op::open);
    rig.devices.back()->manage_zone(band, zone_op::open);
    rig.restart();
    {
        array_options options;
        bool armed = false;
        options.test_hook = [&](std::string_view point, std::uint64_t value)
        {
            if (point == "reclaim.finishing" && value == band && !armed)
            {
                auto& scheduler = *rig.metadata.scheduler;
                const std::scoped_lock lock(scheduler.mutex);
                scheduler.plan = fault_plan{scheduler.events, fault_kind::io_error, 0};
                armed = true;
            }
            return false;
        };
        auto a = rig.open(true, options);
        a->manage(1, zone_op::close);
        check(rig.devices.back()->report_zone(spare).state == zone_state::empty, "stale last-member band not reset");
        check(rig.devices.back()->report_zone(band).state == zone_state::closed, "open last member not closed");
        rejects([&] { a->manage(0, zone_op::finish); });
        check(armed && a->poisoned(), "failed physical finish was not fenced");
    }
    auto cold = rig.fork(power_cut_policy::drop_all);
    {
        unsigned finishes = 0;
        array_options options;
        options.test_hook = [&](std::string_view point, std::uint64_t value)
        {
            if (point == "reclaim.finishing" && value == band)
            {
                ++finishes;
            }
            return false;
        };
        auto a = cold.open(true, options);
        check(a->report_zones().front().state == zone_state::full, "logical finish not durable");
        a->manage(1, zone_op::close);
        for (const auto& d : cold.devices)
        {
            check(d->report_zone(band).state == zone_state::full, "interrupted finish not completed");
        }
        check(a->read(0, members) == original, "recovery changed the finished stripe");
        a->manage(1, zone_op::close);
        check(finishes == 1, "reclaim repinned a confirmed band");
        a->manage(0, zone_op::reset);
        a->append(0, fresh, true);
        check(a->zone_bands()[0] == band, "fixture failed to reuse the band");
        a->manage(0, zone_op::finish);
        check(finishes == 2, "band reuse skipped the new generation");
        for (const auto& d : cold.devices)
        {
            check(d->report_zone(band).state == zone_state::full, "old generation suppressed the new finish");
        }
    }
    cold.restart();
    auto after = cold.open(false);
    check(after->read(0, members) == fresh, "reused band lost its committed stripe");
}
} // namespace

void native_v9_map_tests()
{
    reclaim_inventory();
    map_budget();
    index_recovery_cache();
    constexpr unsigned physical = 241;
    v9_rig rig({raid_layout::mirror, 2}, physical, 32_MiB, {4096, 32, 28, 0, 0});
    std::uint64_t offset = 0;
    {
        auto a = rig.create(physical - 2, 4096);
        a->create_volume("v", 128);
        auto lease = a->acquire_volume("v");
        a->create_index("v", "user", 24, 24, lease);
        const auto journal = a->journal_layout();
        offset = journal.region_offset + journal.region_bytes;
        const auto before = map_root(rig, offset);
        check(before.size() >= 3, "v9 test spans at least three map pages");
        a->write_volume("v", 0, byte_buffer(4096, 0x5a), lease);
        a->checkpoint();
        const auto after = map_root(rig, offset);
        check(
            before.size() == after.size() && (before.front().slot ^ after.front().slot) == 1
                && before.front().generation < after.front().generation,
            "changed v9 page uses the inactive slot"
        );
        check(before[1] == after[1], "unchanged v9 page keeps its original slot and generation");
        const auto budget = a->checkpoint_budget();
        check(
            budget.fits() && budget.map_required_bytes >= 239ULL * 200
                && budget.map_limit_bytes == stripe_array::map_region_size(physical) / 8192 * 4000,
            "v9 reports both root and map budgets"
        );
        // User indexes sit strictly past the entire dual-slot reservation.
        encoder marker;
        marker.string("user");
        marker.string("v");
        auto last =
            rig.metadata.media.front()->read(checkpoint_store::media_size + offset + after.back().slot * 4_KiB, 4_KiB);
        auto it = std::search(last.begin(), last.end(), marker.bytes.begin(), marker.bytes.end());
        check(it != last.end(), "v9 index entry is present");
        decoder arena{std::span(last).subspan(static_cast<std::size_t>(it - last.begin()) + marker.bytes.size())};
        check(arena.u64() == offset + stripe_array::map_region_size(physical), "indexes follow map reserve");
        a->close();
    }
    rig.restart();
    {
        v9_rig dirty({raid_layout::mirror, 2}, physical, 32_MiB, {4096, 32, 28, 0, 0});
        dirty.metadata.media.back()->corrupt(
            checkpoint_store::media_size + offset + stripe_array::map_region_size(physical) - 1
        );
        const auto before = dirty.metadata.scheduler->events;
        rejects([&] { dirty.create(physical - 2, 4096); });
        check(before == dirty.metadata.scheduler->events, "v9 refuses a nonzero arena before publication");
    }
    {
        auto a = rig.open(false);
        check(
            a->has_index("user") && a->read_volume("v", 0, 1) == byte_buffer(4096, 0x5a),
            "v9 data and index recover"
        );
    }
    pooled_map(rig, offset);
    for (auto at : {23U, 27U, 31U, 39U, 47U, 51U, 55U, 63U, 64U, 67U})
    {
        malformed(rig, offset, at, false);
    }
    for (auto at : {4U, 24U, 32U, 68U, 76U, 84U, 88U, 92U, 4095U})
    {
        malformed(rig, offset, at, true);
    }
    const auto entries = map_root(rig, offset);
    rig.metadata.media.front()->corrupt(checkpoint_store::media_size + offset + entries[1].slot * 4_KiB + 128);
    auto healthy = rig.open(false);
    check(healthy->read_volume("v", 0, 1) == byte_buffer(4096, 0x5a), "v9 assembly retries another member");
    rejects([&] { healthy->scrub(); });
}
} // namespace tau::shora::test
