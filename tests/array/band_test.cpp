// RFC 0023 S1-7b: the band allocator (B1, pins, reserved spares), the logical zone limits of 3.3,
// monotonic tail versions (T1), in-place zone mutation and the B1 part of fault matrix F10.
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

#include <array>
#include <future>
#include <memory>

namespace tau::shora::test
{
namespace
{
struct zone_record
{
    std::uint64_t generation = 0, version = 0;
    std::uint32_t band = 0, stripes = 0;
};

// The zone records of a v8 native payload.
std::vector<zone_record> zone_records(std::span<const std::uint8_t> payload)
{
    decoder d{payload};
    check(d.string() == "tauSHORA-native" && d.u32() == 8, "a v8 native payload");
    d.pos += 4 + 4 + 8 + 8 + 4 + 4 + 4 + 4; // features, geometry, physical zones, stripe unit
    std::vector<zone_record> zones(d.u32());
    for (auto& z : zones)
    {
        z.generation = d.u64();
        d.pos += 1; // state
        z.band = d.u32();
        z.stripes = d.u32();
        z.version = d.u64();
        d.pos += 8; // tail length and CRC
    }
    return zones;
}

std::shared_ptr<zoned_media_image> zoned_image(std::uint32_t member, const physical_geometry& g, std::uint32_t zones)
{
    return std::make_shared<zoned_media_image>("disk-" + std::to_string(member), g, zones);
}

bool same(const stripe_zone_limits& a, const stripe_zone_limits& b)
{
    return a.max_open == b.max_open && a.max_active == b.max_active && a.reserved_spares == b.reserved_spares;
}

// One step of the F10 workload on `zone`: 0 append, 1 reset, 2 remap, 3 finish, 4 rebalance, 5 a
// rebalance interleaved with a foreground append to `zone` and a remap of the next zone.
void b1_step(stripe_array& array, std::uint32_t op, std::uint32_t zone, std::uint32_t blocks)
{
    const auto report = array.report_zones()[zone];
    switch (op)
    {
        case 0:
            if (report.state != zone_state::full)
            {
                const auto room = report.capacity - (report.wp - report.start);
                if (room <= blocks)
                {
                    array.manage(zone, zone_op::finish);
                    return;
                }
                array.append(zone, byte_buffer(blocks * 512ULL, static_cast<std::uint8_t>(report.wp + zone)));
                array.manage(zone, zone_op::close);
            }
            return;
        case 1:
            array.manage(zone, zone_op::reset);
            return;
        case 2:
            array.repair_zone(zone); // a remap when the zone has sealed stripes
            return;
        case 3:
            array.manage(zone, zone_op::finish);
            return;
        default:
            // A cut may have left a durable job behind: continue it.
            if (!array.maintenance_status())
            {
                array.begin_maintenance(stripe_maintenance_kind::rebalance);
            }
            if (op == 5)
            {
                for (int i = 0; i < 3 && array.maintenance_status(); ++i)
                {
                    array.step_maintenance(1024);
                }
                b1_step(array, 0, zone, blocks);
                array.repair_zone((zone + 1) % 3);
            }
            finish_native_maintenance(array);
            return;
    }
}

// Wraps the rig's data devices so every physical zone reset is checked against the durable state at
// that moment (B1): the durable checkpoint with the durable journal replayed, since band releases and
// acquisitions are journaled (S1-8a1). Reads past a write pointer return zeros, so data on a band
// reset too early is gone, not silently still readable.
std::vector<std::shared_ptr<zoned_device>> audited(const native_rig& rig, std::size_t& resets)
{
    auto counts = std::make_shared<native_io_counts>();
    counts->zero_past_wp = true;
    counts->before_manage = [&rig, &resets](std::uint32_t band, zone_op op)
    {
        if (op != zone_op::reset)
        {
            return;
        }
        ++resets;
        for (const auto owner : durable_bands(rig))
        {
            check(owner != band, "B1: a durably owned band is never reset");
        }
    };
    std::vector<std::shared_ptr<zoned_device>> devices;
    devices.reserve(rig.devices.size());
    for (const auto& d : rig.devices)
    {
        devices.push_back(std::make_shared<counted_zoned_device>(d, counts));
    }
    return devices;
}

template <class F>
void fails_with(errc code, F&& f, const char* message)
{
    bool matched = false;
    try
    {
        f();
    }
    catch (const error& e)
    {
        matched = e.code == code;
    }
    check(matched, message);
}

// The F10 workload: 12 steps of b1_step drawn from `seed`.
std::vector<std::array<std::uint32_t, 3>> b1_ops(std::uint64_t seed)
{
    std::mt19937_64 random(seed);
    std::vector<std::array<std::uint32_t, 3>> ops;
    for (int i = 0; i < 12; ++i)
    {
        const auto pick = static_cast<std::uint32_t>(random() % 20);
        const std::uint32_t op = pick < 7 ? 0 : pick < 9 ? 1 : pick < 13 ? 2 : pick < 14 ? 3 : pick < 16 ? 4 : 5;
        const auto zone = static_cast<std::uint32_t>(random() % 3);
        ops.push_back({op, zone, 1 + static_cast<std::uint32_t>(random() % 12)});
    }
    return ops;
}

std::vector<byte_buffer> logical_contents(const stripe_array& array)
{
    std::vector<byte_buffer> out;
    for (const auto& z : array.report_zones())
    {
        out.push_back(array.read(z.start, static_cast<std::uint32_t>(z.wp - z.start)));
    }
    return out;
}
} // namespace

void band_allocator_tests()
{
    band_allocator bands;
    bands.reset(5, 2);
    check(bands.free_bands() == 5, "a new allocator has every band free");
    auto first = bands.allocate(band_allocator::purpose::zone, 0);
    auto second = bands.allocate(band_allocator::purpose::zone, 1);
    auto third = bands.allocate(band_allocator::purpose::zone, 2);
    check(first && *first == 0 && second && *second == 1 && third && *third == 2, "lowest free band first");
    auto withheld = bands.allocate(band_allocator::purpose::zone, 3);
    check(!withheld && withheld.code() == errc::no_space, "a first band never takes a reserved spare");
    auto remap = bands.allocate(band_allocator::purpose::spare, 1);
    check(remap && *remap == 3 && bands.free_bands() == 1, "a remap may take a reserved spare");
    // Install the copy: band 1 leaves the live state but stays durably owned (B1).
    check(bands.transfer(1, 1, band_allocator::no_owner).has_value(), "release the old band");
    check(bands.durable_owner(1) == band_allocator::no_owner, "nothing durable yet");
    check(!bands.reclaimable(3) && !bands.reclaimable(0), "owned bands are never reclaimable");
    bands.durable();
    check(bands.durable_owner(3) == 1 && bands.durable_owner(1) == band_allocator::no_owner, "owners become durable");
    check(bands.reclaimable(1) && bands.free_bands() == 2, "a band free in both views is reclaimable");
    // A live release is not enough while the durable checkpoint still references the band.
    check(bands.transfer(0, 0, band_allocator::no_owner).has_value(), "release band 0");
    check(!bands.reclaimable(0) && bands.durable_owner(0) == 0, "durably owned bands wait for the checkpoint");
    auto busy = bands.allocate(band_allocator::purpose::spare, 4);
    check(busy && *busy == 1, "allocation skips durably owned bands");
    {
        const band_pin pin(bands, 4);
        check(!bands.reclaimable(4) && bands.free_bands() == 0, "pinned bands are neither free nor reclaimable");
        auto none = bands.allocate(band_allocator::purpose::spare, 4);
        check(!none && none.code() == errc::no_space, "no band is free");
        bands.durable();
        check(bands.reclaimable(0) && bands.free_bands() == 1, "the durable release frees band 0");
    }
    check(bands.reclaimable(4) && bands.free_bands() == 2, "unpinning frees the band");
    // S1-13 (5.4): foreground allocation never takes the last spare, and a spare a remap or scratch holds
    // counts as reserved, so it is not withheld twice.
    {
        band_allocator spares;
        spares.reset(6, 2);
        for (std::uint32_t zone = 0; zone < 3; ++zone)
        {
            check(spares.allocate(band_allocator::purpose::zone, zone).has_value(), "first bands");
        }
        auto copy = spares.allocate(band_allocator::purpose::spare, band_allocator::scratch_owner);
        check(copy && spares.free_bands() == 2, "a remap takes a spare");
        check(spares.allocate(band_allocator::purpose::zone, 3).has_value(), "a spare in use is not withheld twice");
        auto last = spares.allocate(band_allocator::purpose::zone, 4);
        check(!last && last.code() == errc::no_space, "a first band never takes the last spare");
        auto scratch = spares.allocate(band_allocator::purpose::spare, band_allocator::scratch_owner);
        check(scratch && spares.free_bands() == 0, "a second remap or scratch takes the last spare");
        check(spares.transfer(*scratch, band_allocator::scratch_owner, band_allocator::no_owner).has_value(), "drop");
        last = spares.allocate(band_allocator::purpose::zone, 4);
        check(!last && last.code() == errc::no_space && spares.free_bands() == 1, "the dropped spare is withheld");
    }
    check(!bands.transfer(3, 2, 0).has_value(), "a transfer from the wrong owner is refused");
    check(!bands.transfer(1, band_allocator::no_owner, 0).has_value(), "a live band cannot be taken");
    check(!bands.adopt(1, 0).has_value() && !bands.pin(9).has_value(), "conflicts and bounds are refused");
    // Maintenance scratch is owned by its own marker.
    auto scratch = bands.allocate(band_allocator::purpose::spare, band_allocator::scratch_owner);
    check(scratch && bands.transfer(*scratch, band_allocator::scratch_owner, 4).has_value(), "scratch installs");
    bands.set_reserved_spares(0);
    check(bands.allocate(band_allocator::purpose::zone, 5).has_value(), "growth may lower the reserve");
}

void native_zone_limits()
{
    // The default table of 3.3, scaled down for small geometries.
    auto limits = [](std::uint32_t open, std::uint32_t active, std::uint32_t physical, std::uint32_t logical)
    { return stripe_array::default_zone_limits(physical_geometry{512, 32, 28, open, active}, physical, logical); };
    check(same(limits(2, 4, 4, 2), {2, 3, 2}), "native_rig keeps two open and three active zones");
    check(same(limits(2, 4, 4, 3), {2, 3, 1}), "one spare band is reserved when only one exists");
    check(same(limits(0, 0, 6, 5), {128, 128, 1}), "unlimited devices get 128 and the tail geometry one spare");
    check(same(limits(128, 128, 1000, 900), {125, 125, 2}), "HC620 keeps three zones of headroom");
    check(same(limits(8, 8, 10, 8), {6, 6, 2}), "h(8) = 2");
    check(same(limits(1, 4, 4, 2), {1, 3, 2}), "h(1) = 0");
    check(same(limits(3, 3, 4, 2), {3, 2, 2}), "active keeps at least one zone of headroom");
    check(same(limits(12, 16, 64, 60), {9, 13, 2}), "h is capped at 3");
    // Admission enforces the logical caps, below the device's own {8, 8}.
    const raid_config config{raid_layout::mirror, 2};
    test_rig metadata(config, checkpoint_store::media_size + 12_MiB);
    std::vector<std::shared_ptr<zoned_device>> devices;
    devices.reserve(config.members);
    for (std::uint32_t i = 0; i < config.members; ++i)
    {
        devices.push_back(
            std::make_shared<memory_zoned_device>(zoned_image(i, {512, 32, 28, 8, 8}, 10), metadata.scheduler)
        );
    }
    stripe_array array(metadata.create(), devices, 8, 1024);
    check(array.zone_table_copies() == 1, "creation builds the zone table once");
    const auto layout = array.journal_layout();
    check(layout.logical_max_open == 6 && layout.logical_max_active == 6 && layout.reserved_spares == 2, "defaults");
    const byte_buffer block(512, 9);
    for (std::uint32_t zone = 0; zone < 6; ++zone)
    {
        array.append(zone, block);
    }
    bool refused = false;
    try
    {
        array.append(6, block);
    }
    catch (const error& e)
    {
        refused = e.code == errc::resource;
    }
    check(refused, "a seventh open zone exceeds logical_max_open");
    rejects([&] { array.manage(7, zone_op::open); });
    array.append(0, block); // an already open zone is not counted twice
    array.manage(0, zone_op::close);
    rejects([&] { array.append(6, block); }); // open fits, active does not
    array.manage(0, zone_op::finish);
    array.append(6, block);
    check(
        array.writable() && array.report_zones()[6].wp == array.report_zones()[6].start + 1,
        "refusals poison nothing"
    );
    // T1: a reset keeps the tail version, so the next tail never reuses the referenced slot's version.
    // Tails and their versions reach the payload and the slots only at checkpoints (S1-7d).
    auto rig_payload = [&]
    {
        array.checkpoint();
        return zone_records(checkpoint_store::assemble(metadata.devices, false).payload());
    };
    check(rig_payload()[6].version == 1, "the first tail has version 1");
    array.manage(6, zone_op::reset);
    auto after = rig_payload()[6];
    check(after.version == 1 && after.generation == 1, "reset changes the generation and keeps the version");
    array.append(6, block);
    check(rig_payload()[6].version == 2, "the next tail continues the version");
}

void native_replacement_checkpoint_budget()
{
    // The old replacement-only charge of 4 KiB stranded arrays at 921..940 zones. Include a
    // grown mirror, a maximally fragmented volume directory and a double replacement on RAID6.
    constexpr auto metadata_bytes = checkpoint_store::media_size + 16_MiB;
    constexpr physical_geometry geometry{512, 4, 4, 0, 0};
    for (auto layout : {raid_layout::mirror, raid_layout::raid5, raid_layout::raid6, raid_layout::raid10})
    {
        const bool mirror = layout == raid_layout::mirror;
        const raid_config config{layout, mirror ? 2U : 4U};
        native_rig rig(config);
        for (std::uint32_t i = 0; i < config.members; ++i)
        {
            rig.metadata.media[i]->bytes.resize(metadata_bytes);
            rig.media[i] = zoned_image(i, geometry, 950);
        }
        rig.restart();
        const auto count = layout == raid_layout::raid6 ? 940U : 921U;
        const auto name = [](unsigned i)
        {
            const auto suffix = std::to_string(i);
            return std::string(128 - suffix.size(), 'v') + suffix;
        };
        const byte_buffer data(1024, 57);
        {
            stripe_array array(rig.metadata.create(), rig.devices, mirror ? 920 : count, 1024);
            if (mirror)
            {
                array.grow_pool(1);
            }
            std::map<std::string, std::uint32_t> owners;
            for (unsigned i = 0; i < count; ++i)
            {
                owners.emplace(name(i), 1);
            }
            array.initialize_volumes(owners);
            array.append_volume(name(0), 0, data);
            if (layout == raid_layout::raid6)
            {
                fails_with(errc::no_space, [&] { array.grow_pool(1); }, "941 zones exceed the v8 budget");
                array.begin_maintenance(stripe_maintenance_kind::rebalance);
            }
            array.close();
        }
        native_replacement_rig replacement(rig);
        std::set<std::uint32_t> missing;
        for (auto& [slot, media] : replacement.replacement_metadata)
        {
            media->bytes.resize(metadata_bytes);
            missing.insert(slot);
        }
        replacement.restart();
        replacement.base.restart(missing);
        {
            stripe_array degraded(
                checkpoint_store::assemble(replacement.base.metadata.devices),
                replacement.base.devices
            );
            check(degraded.read_volume(name(0), 0, 2) == data, "degraded read before replacement");
            const auto budget = degraded.checkpoint_budget();
            check(
                budget.fits() && budget.replacement_bytes == checkpoint_store::max_payload_suffix,
                "a degraded preflight includes the complete replacement reserve"
            );
            degraded.begin_replacement(replacement.replacements);
            check(
                degraded.checkpoint_budget().required_bytes == budget.required_bytes,
                "enrollment spends the existing reserve only once"
            );
            const auto job = degraded.rebuild_status();
            check(job && job->done.size() == count, "every admitted zone can be rebuilt");
        }
        replacement.restart(
            layout == raid_layout::raid6 ? std::set<std::string>{"disk-0", "disk-1"} : std::set<std::string>{"disk-0"}
        );
        auto reopened = replacement.open();
        const auto job = reopened->rebuild_status();
        check(job && job->targets.size() == missing.size(), "enrollment survives restart");
        check(!reopened->maintenance_status(), "replacement supersedes the maintenance annotation");
        if (mirror)
        {
            for (unsigned step = 0; !reopened->step_rebuild(1_MiB); ++step)
            {
                check(step < 2000, "the large mirror rebuild makes progress");
            }
            reopened.reset();
            replacement.restart({"disk-0", "disk-1"});
            check(replacement.open()->read_volume(name(0), 0, 2) == data, "new member alone recovers the data");
        }
    }
}

void native_replacement_index_budget()
{
    const raid_config config{raid_layout::mirror, 2};
    native_rig rig(config);
    for (std::uint32_t i = 0; i < config.members; ++i)
    {
        rig.metadata.media[i]->bytes.resize(checkpoint_store::media_size + 16_MiB);
        rig.media[i] = zoned_image(i, {512, 4, 4, 0, 0}, 950);
    }
    rig.restart();
    fails_with(
        errc::no_space,
        [&] { stripe_array rejected(rig.metadata.create(), rig.devices, 941, 1024); },
        "creation includes the mandatory checksum root"
    );
    const byte_buffer context(9_KiB, 19);
    const byte_buffer original(1024, 72);
    stripe_journal_layout layout;
    {
        stripe_array array(rig.metadata.create(), rig.devices, 890, 1024);
        array.create_volume("v", 1);
        auto owner = array.acquire_volume("v");
        array.create_index("v", "a", 16, 16, owner);
        array.index_apply("v", "a", {}, context, owner);
        array.flush();
        const auto before = array.checkpoint_sequence();
        fails_with(errc::no_space, [&] { array.grow_pool(9); }, "growth accounts for a journaled large context");
        fails_with(errc::no_space, [&] { array.create_index("v", "b", 16, 16, owner); }, "one index too many");
        const stripe_array::index_update update{"a", {}, byte_buffer(16_KiB)};
        fails_with(
            errc::no_space,
            [&] { array.index_apply("v", "a", {}, update.context, owner); },
            "an oversized index-only change is refused before staging"
        );
        fails_with(
            errc::no_space,
            [&] { array.write_volume("v", 0, byte_buffer(1024), owner, &update); },
            "an oversized joined update is refused before member I/O"
        );
        check(
            array.writable() && array.checkpoint_sequence() == before && !array.has_index("b")
                && array.index_context("a") == context && array.report_volume("v")[0].wp == 0,
            "refused changes leave the journal, directory, index and data untouched"
        );
        array.grow_pool(2);
        array.append_volume("v", 0, original, owner);
        array.close();
        layout = array.journal_layout();
    }
    // Before S1.5 the journal could carry an enlarged context beyond the checkpoint budget.
    // Reproduce that durable v8 state directly, without disabling admission on the new writer.
    {
        native_replacement_rig legacy(rig);
        const byte_buffer oversized(16_KiB, 33);
        {
            auto store = checkpoint_store::assemble(legacy.base.metadata.devices);
            const journal_format::journal_descriptor descriptor{
                .incarnation = journal_incarnation(store.incarnation()),
                .epoch = layout.epoch,
                .next_lsn = layout.next_lsn,
                .membership = layout.membership,
                .region_bytes = layout.region_bytes,
                .group_max_bytes = layout.group_max_bytes,
                .replicas = journal_replicas(store.config()),
            };
            journal writer(descriptor, layout.region_offset);
            journal_transaction txn(layout.group_max_bytes, layout.region_bytes);
            const std::array patches{journal_format::context_patch{0, oversized}};
            txn.add(
                journal_format::index_delta{
                    .index_slot = 0, // "a" sorts before "native/checksums"
                    .changes = {},
                    .context_length_after = static_cast<std::uint32_t>(oversized.size()),
                    .context_crc_after = crc32c(oversized),
                    .patches = patches,
                }
            );
            writer.commit(store, txn, {});
        }
        legacy.base.restart({0});
        stripe_array degraded(checkpoint_store::assemble(legacy.base.metadata.devices), legacy.base.devices);
        check(
            degraded.index_context("a") == oversized && !degraded.checkpoint_budget().fits(),
            "read-only inspection flags the oversized legacy journal"
        );
        fails_with(
            errc::no_space,
            [&] { degraded.begin_replacement(legacy.replacements); },
            "enrollment cannot publish the oversized legacy context"
        );
        check(
            !degraded.rebuild_status() && degraded.read_volume("v", 0, 2) == original,
            "the survivor remains available for read-only migration"
        );
    }
    native_replacement_rig replacement(rig);
    replacement.replacement_metadata.at(0)->bytes.resize(checkpoint_store::media_size + 16_MiB);
    replacement.restart();
    stripe_array array(checkpoint_store::assemble(replacement.base.metadata.devices), replacement.base.devices);
    check(array.index_context("a") == context, "large index context persists");
    array.begin_replacement(replacement.replacements);
    check(array.rebuild_status().has_value(), "the additional index leaves space for replacement");
}

void native_replacement_index_concurrency()
{
    // Either index can grow to 16 KiB, but they cannot both do so. Stop a joined write after
    // member I/O and before its context is installed. An independent edit must see the reservation.
    native_rig rig({raid_layout::mirror, 2});
    for (std::uint32_t i = 0; i < rig.media.size(); ++i)
    {
        rig.metadata.media[i]->bytes.resize(checkpoint_store::media_size + 16_MiB);
        rig.media[i] = zoned_image(i, {512, 4, 4, 0, 0}, 810);
    }
    rig.restart();
    std::promise<void> written;
    std::promise<void> resume;
    auto gate = resume.get_future().share();
    array_options options;
    options.test_hook = [&](std::string_view point, std::uint64_t)
    {
        if (point == "ticket.written")
        {
            written.set_value();
            if (gate.wait_for(std::chrono::seconds(10)) != std::future_status::ready)
            {
                throw std::runtime_error("timed out waiting for the competing index edit");
            }
        }
        return false;
    };
    stripe_array array(rig.metadata.create(), rig.devices, 800, 1024, false, options);
    array.create_volume("v", 1);
    const auto owner = array.acquire_volume("v");
    array.create_index("v", "a", 16, 16, owner);
    array.create_index("v", "b", 16, 16, owner);
    const auto baseline = array.checkpoint_budget().required_bytes;
    const stripe_array::index_update update{"a", {}, byte_buffer(16_KiB, 9)};
    auto write = std::async(std::launch::async, [&] { array.write_volume("v", 0, byte_buffer(1024), owner, &update); });
    check(
        written.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready,
        "the joined update is in flight"
    );
    check(array.checkpoint_budget().required_bytes > baseline, "inspection sees an outstanding reservation");
    fails_with(
        errc::no_space,
        [&] { array.index_apply("v", "b", {}, update.context, owner); },
        "a concurrent edit cannot spend an in-flight reservation"
    );
    resume.set_value();
    write.get();
    check(
        array.index_context("a") == update.context && array.index_context("b").empty(),
        "only the admitted update installed"
    );
    array.index_apply("v", "a", {}, byte_buffer{}, owner);
    check(array.checkpoint_budget().required_bytes == baseline, "shrinking a context releases its excess budget");
    array.index_apply("v", "b", {}, update.context, owner);
    array.checkpoint();
    check(array.writable() && array.index_context("b") == update.context, "shrinking a root returns its budget");
}

void native_zone_runtime()
{
    // Requests, management, indexed writes, remaps and maintenance mutate the table in place.
    {
        native_rig rig({raid_layout::raid5, 3});
        stripe_array array(rig.metadata.create(), rig.devices, 3, 1024);
        array.create_volume("v", 1);
        auto lease = array.acquire_volume("v");
        array.create_index("v", "user", 16, 16, lease);
        const std::array<paged_index::index_change, 1> changes{{{3, paged_index::index_payload{}}}};
        const stripe_array::index_update update{"user", changes, byte_buffer(8, 1)};
        array.write_volume("v", 0, byte_buffer(6 * 512ULL, 4), lease, &update);
        check(array.index_get("user", 3).has_value(), "the indexed write commits its map change");
        array.manage_volume("v", 0, zone_op::close, lease);
        array.append(1, byte_buffer(8 * 512ULL, 5));
        array.manage(1, zone_op::close);
        array.repair_zone(1);
        array.manage(1, zone_op::reset);
        array.manage(2, zone_op::open);
        array.manage(2, zone_op::finish);
        array.begin_maintenance(stripe_maintenance_kind::rebalance);
        finish_native_maintenance(array);
        check(array.zone_table_copies() == 1, "no request or job copies the zone table");
        check(array.read_volume("v", 0, 6) == byte_buffer(6 * 512ULL, 4), "relocated data survives in place");
    }
    // A growth the checkpoint cannot hold is refused before rebuilding the table.
    {
        const raid_config config{raid_layout::mirror, 2};
        test_rig metadata(config, checkpoint_store::media_size + 16_MiB);
        std::vector<std::shared_ptr<zoned_device>> devices;
        devices.reserve(config.members);
        for (std::uint32_t i = 0; i < config.members; ++i)
        {
            devices.push_back(
                std::make_shared<memory_zoned_device>(zoned_image(i, {512, 4, 4, 0, 0}, 1000), metadata.scheduler)
            );
        }
        stripe_array array(metadata.create(), devices, 900, 1024);
        array.append(899, byte_buffer(512, 6));
        fails_with(errc::no_space, [&] { array.grow_pool(50); }, "950 zones exceed the mapping checkpoint");
        check(
            array.writable() && array.report_zones().size() == 900 && array.journal_layout().reserved_spares == 2
                && array.zone_table_copies() == 1,
            "a refused growth leaves the table and the reserve untouched"
        );
        array.grow_pool(10);
        array.append(909, byte_buffer(512, 7));
        check(array.report_zones().size() == 910 && array.zone_table_copies() == 2, "growth still works");
        metadata.restart();
        stripe_array reopened(checkpoint_store::assemble(metadata.devices), devices);
        check(
            reopened.report_zones().size() == 910
                && reopened.read(reopened.report_zones()[899].start, 1) == byte_buffer(512, 6),
            "the grown table reassembles"
        );
    }
    // A failed mutation poisons the array, and nothing it no longer committed is served (EIO).
    {
        native_rig rig({raid_layout::raid5, 3});
        {
            stripe_array array(rig.metadata.create(), rig.devices, 3, 1024);
            array.append(0, byte_buffer(6 * 512ULL, 7));
            array.flush();
            array.manage(0, zone_op::close);
            rig.metadata.scheduler->plan = fault_plan{rig.metadata.scheduler->events, fault_kind::io_error, 7};
            rejects([&] { array.manage(0, zone_op::reset); });
            rig.metadata.scheduler->plan.reset();
            check(!array.writable(), "the failed reset poisons the array");
            fails_with(errc::io, [&] { (void)array.report_zones(); }, "a poisoned array reports nothing");
            fails_with(errc::io, [&] { (void)array.read(0, 1); }, "a poisoned array reads nothing");
            fails_with(errc::io, [&] { array.scrub(); }, "a poisoned array scrubs nothing");
            fails_with(errc::io, [&] { array.flush(); }, "a poisoned array never flushes");
        }
        rig.restart();
        stripe_array recovered(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        const auto zone = recovered.report_zones()[0];
        check(
            zone.wp - zone.start == 6 && recovered.read(0, 6) == byte_buffer(6 * 512ULL, 7),
            "reassembly serves the committed zone"
        );
    }
    // An abandoned maintenance scratch band is free at once: it was never durably owned (B1).
    for (int remap = 0; remap < 2; ++remap)
    {
        native_rig rig({raid_layout::raid5, 3});
        stripe_array array(rig.metadata.create(), rig.devices, 3, 1024);
        array.append(0, byte_buffer(12 * 512ULL, 1));
        for (std::uint32_t zone = 0; zone < 3; ++zone)
        {
            if (zone)
            {
                array.append(zone, byte_buffer(4 * 512ULL, static_cast<std::uint8_t>(zone + 1)));
            }
            array.manage(zone, zone_op::close);
        }
        // Bands 0-2 belong to the zones; band 3, the only spare, becomes the scratch copy of zone 0.
        array.begin_maintenance(stripe_maintenance_kind::rebalance);
        for (int steps = 0; rig.devices[0]->report_zone(3).wp == 0; ++steps)
        {
            check(steps < 50, "the scratch copy starts");
            array.step_maintenance(1024);
        }
        if (remap)
        {
            // A commit while the scratch exists, then a foreground remap that drops it.
            array.append(1, byte_buffer(4 * 512ULL, 4));
            array.manage(1, zone_op::close);
            array.repair_zone(2);
        }
        else
        {
            // A foreground write invalidates the copy; the next attempt needs the same spare.
            array.append(0, byte_buffer(4 * 512ULL, 4));
            array.manage(0, zone_op::close);
        }
        finish_native_maintenance(array);
        check(array.writable() && array.read(0, 12) == byte_buffer(12 * 512ULL, 1), "the spare is reused");
    }
}

// F10, B1 part: random appends, resets, remaps, finishes and rebalances (some interleaved with
// foreground writes and remaps), with a cut at every event. An audit checks every physical reset
// against the durable state, checkpoint plus replayed journal, uncut and after recovery. The checkpoint that was
// durable at a cut must assemble with every zone's data, scrub with every shard intact, and take the next operation.
void native_band_b1_faults(unsigned layout)
{
    const std::array<raid_config, 3> configs{
        {{raid_layout::mirror, 2}, {raid_layout::raid5, 3}, {raid_layout::raid6, 4}}
    };
    const std::array<std::uint64_t, 3> seeds{235, 269, 318};
    native_rig base(configs.at(layout));
    const auto ops = b1_ops(seeds.at(layout));
    {
        stripe_array array(base.metadata.create(), base.devices, 3, 1024);
        check(array.journal_layout().reserved_spares == 1, "3 of 4 bands leave one reserved spare");
    }
    std::size_t resets = 0;
    {
        native_rig audit(base);
        stripe_array array(checkpoint_store::assemble(audit.metadata.devices), audited(audit, resets));
        for (const auto& [op, zone, blocks] : ops)
        {
            b1_step(array, op, zone, blocks);
        }
        check(resets > 0, "the workload reclaims bands");
    }
    std::size_t cuts = 0;
    std::size_t recovered_resets = 0;
    auto state = std::make_unique<native_rig>(base);
    for (std::size_t step = 0; step < ops.size(); ++step)
    {
        const auto [op, zone, blocks] = ops[step];
        const auto after = step + 1 < ops.size() ? ops[step + 1] : std::array<std::uint32_t, 3>{2, zone, 1};
        std::vector<byte_buffer> old_contents;
        std::vector<byte_buffer> new_contents;
        std::size_t first = 0;
        std::size_t last = 0;
        std::unique_ptr<native_rig> next;
        {
            native_rig control(*state);
            stripe_array array(checkpoint_store::assemble(control.metadata.devices), control.devices);
            old_contents = logical_contents(array);
            first = control.metadata.scheduler->events;
            b1_step(array, op, zone, blocks);
            last = control.metadata.scheduler->events;
            new_contents = logical_contents(array);
            next = std::make_unique<native_rig>(control);
        }
        for (auto point = first; point < last; ++point)
        {
            native_rig cut(*state);
            {
                stripe_array array(checkpoint_store::assemble(cut.metadata.devices), cut.devices);
                cut.metadata.scheduler->plan = fault_plan{point, fault_kind::crash_before, 511};
                try
                {
                    b1_step(array, op, zone, blocks);
                    check(false, "every cut point is reached");
                }
                catch (const power_cut_event&)
                {
                }
            }
            // Every fourth cut keeps the whole volatile cache instead of dropping it.
            std::unique_ptr<native_rig> kept;
            if (point % 4 == 3)
            {
                kept = std::make_unique<native_rig>(cut.fork(power_cut_policy::persist_all, point));
            }
            auto& image = kept ? *kept : cut;
            image.restart();
            auto store = checkpoint_store::assemble(image.metadata.devices);
            if (!store.healthy())
            {
                // A cut inside a commit leaves stale metadata members; repair them first.
                store.begin_repair();
                complete_maintenance(store);
            }
            stripe_array recovered(std::move(store), audited(image, recovered_resets));
            const auto contents = logical_contents(recovered);
            for (std::size_t z = 0; z < contents.size(); ++z)
            {
                check(
                    contents[z] == old_contents[z] || contents[z] == new_contents[z],
                    "the durable checkpoint at the cut still assembles with its data"
                );
            }
            // Recovery reclaims orphans and allocates again under the audit; scrub then reads every
            // shard without reconstruction.
            b1_step(recovered, after[0], after[1], after[2]);
            recovered.scrub();
            ++cuts;
        }
        state = std::move(next);
    }
    check(recovered_resets > 0, "recovered arrays reclaim bands under the audit");
    std::cout << "  " << cuts << " band reclaim cut points\n";
}

// RFC 0023 7.2 (S1-9): the F10 workload with the journal barrier, the FUA writes and reclaim resets on
// the simulated backend, under 16 reorder seeds. A reset may be submitted only after the FUA writes of
// the transaction that released its band have completed on every replica, never merely been submitted:
// no FUA write may be in flight when a reset is submitted, and the B1 audit checks the durable state,
// checkpoint plus replayed journal, at every physical reset.
void native_band_reorder(unsigned layout)
{
    const std::array<raid_config, 2> configs{{{raid_layout::raid5, 3}, {raid_layout::raid6, 4}}};
    const std::array<std::uint64_t, 2> workloads{269, 318};
    const auto ops = b1_ops(workloads.at(layout));
    std::size_t reordered = 0;
    for (std::uint64_t seed = 0; seed < 16; ++seed)
    {
        native_rig rig(configs.at(layout));
        auto engine = std::make_shared<io::engine>(io::backend::simulated, seed);
        array_options options;
        options.io = engine;
        std::size_t resets = 0;
        {
            stripe_array array(rig.metadata.create(), audited(rig, resets), 3, 1024, false, options);
            for (const auto& [op, zone, blocks] : ops)
            {
                b1_step(array, op, zone, blocks);
            }
            array.close();
        }
        check(resets > 0, "the reordered workload reclaims bands");
        std::size_t fua_in_flight = 0;
        std::size_t queued_resets = 0;
        std::vector<std::pair<const storage_device*, std::uint64_t>> submitted;
        std::vector<std::pair<const storage_device*, std::uint64_t>> completed;
        for (const auto& e : engine->trace())
        {
            if (e.op == io::opcode::write && e.fua)
            {
                (e.completion ? completed : submitted).emplace_back(e.device, e.offset);
                fua_in_flight = e.completion ? fua_in_flight - 1 : fua_in_flight + 1;
            }
            else if (e.op == io::opcode::zone_reset && !e.completion)
            {
                check(fua_in_flight == 0, "a reclaim reset waits for every FUA write of the release (7.2)");
                ++queued_resets;
            }
        }
        check(queued_resets == resets, "every physical reset went through the queues");
        reordered += submitted != completed ? 1 : 0;
        // The durable state reassembles with the reordered history.
        rig.restart();
        stripe_array reopened(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        reopened.scrub();
    }
    check(reordered > 0, "reorder seeds change the completion order of FUA writes");
}
} // namespace tau::shora::test
