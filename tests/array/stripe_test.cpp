#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
void native_stripe_stream_tests()
{
    native_rig rig({raid_layout::stripe, 4});
    auto counts = std::make_shared<native_io_counts>();
    for (auto& d : rig.devices)
    {
        d = std::make_shared<counted_zoned_device>(d, counts);
    }
    const std::size_t stripe = 4096;
    byte_buffer expected(6 * stripe + 512);
    for (std::size_t i = 0; i < expected.size(); ++i)
    {
        expected[i] = (i / 512 * 43 + i % 251) % 256;
    }
    {
        stripe_array array(rig.metadata.create(), rig.devices, 2, 1024);
        while (!array.prepare_index_step())
        {
        }
        array.create_volume("data", 2);
        auto lease = array.acquire_volume("data");
        // Array staging (RFC 0023 S1-12b) replaced the lab's write buffer: full stripes stay in RAM until a
        // FLUSH or FUA, coalesced across requests into one batch per zone.
        // The D8 build commits every write (2.5).
        constexpr std::uint64_t each = per_request_durability ? 1 : 0;
        array.write_volume("data", 0, std::span(expected).first(stripe), lease);
        array.flush();
        const auto first = array.checkpoint_sequence();
        check(
            array.append_volume("data", 0, std::span(expected).subspan(stripe, stripe), lease) == 8
                && array.append_volume("data", 0, std::span(expected).subspan(2 * stripe, stripe), lease) == 16,
            "volatile append LBAs"
        );
        rejects([&] { array.write_volume("data", 8, byte_buffer(512), lease); });
        check(array.checkpoint_sequence() == first + 2 * each, "ordinary sequential appends commit nothing");
        // Only the admitted prefix is on disk before a barrier.
        native_rig crashed(rig);
        stripe_array old(checkpoint_store::assemble(crashed.metadata.devices), crashed.devices);
        const std::uint64_t durable = per_request_durability ? 24 : 8;
        check(
            old.report_volume("data")[0].wp == durable
                && old.read_volume("data", 0, static_cast<std::uint32_t>(durable))
                       == byte_buffer(expected.begin(), expected.begin() + static_cast<std::ptrdiff_t>(durable * 512)),
            "lost volatile writes recover at the previous durable pointer"
        );
        array.write_volume(
            "data",
            24,
            std::span(expected).subspan(3 * stripe, stripe),
            lease,
            nullptr,
            default_stripe_verification,
            true
        );
        check(
            array.checkpoint_sequence() == first + 2 * each + 1,
            "FUA joins stripes, checksums and write pointer in one root"
        );
        check(
            per_request_durability || array.concurrency_stats().batches == 2,
            "the two appends' stripes coalesce into one batch, written when the FUA write closes it"
        );
        {
            native_rig committed(rig);
            stripe_array restored(checkpoint_store::assemble(committed.metadata.devices), committed.devices);
            check(
                restored.report_volume("data")[0].wp == 32
                    && restored.read_volume("data", 0, 32)
                           == byte_buffer(expected.begin(), expected.begin() + 4 * stripe),
                "FUA survives a volatile cache loss"
            );
        }
        array.write_volume("data", 32, std::span(expected).subspan(4 * stripe), lease);
        array.flush();
        check(
            array.checkpoint_sequence() == first + 2 + 2 * each,
            "explicit flush joins a partial tail with the sealed stripe checksums"
        );
        counts->read = counts->reads = 0;
        check(
            array.read_volume("data", 0, expected.size() / 512) == expected,
            "full-stripe scatter followed by replicated tail"
        );
        check(
            counts->reads == 4 && counts->read == 6 * stripe,
            "six full stripes require one contiguous read per disk"
        );
        auto slice = array.read_volume("data", 3, 27);
        check(
            slice == byte_buffer(expected.begin() + 1536, expected.begin() + 15360),
            "unaligned logical endpoints across full stripes"
        );
        counts->bad_shard = true;
        rejects([&] { array.read_volume("data", 0, 32); });
        counts->bad_shard = false;
        // A batch written with readback fails its verification: the FLUSH fails, and every later one. In the
        // D8 build the write itself commits, so it fails.
        if constexpr (per_request_durability)
        {
            counts->bad_shard = true;
            rejects([&] { array.write_volume("data", 49, byte_buffer(stripe, 91), lease); });
        }
        else
        {
            array.write_volume("data", 49, byte_buffer(stripe, 91), lease, nullptr, stripe_verification::on_commit);
            counts->bad_shard = true;
        }
        rejects([&] { array.flush(); });
        rejects([&] { array.flush(); });
    }
    rig.restart();
    stripe_array after(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
    check(
        after.report_volume("data")[0].wp == expected.size() / 512
            && after.read_volume("data", 0, expected.size() / 512) == expected,
        "failed data verification poisons the array and preserves the last flushed root"
    );
}

void physical_report_hot_paths()
{
    pool_rig rig({layouts[0], layouts[0]}, 240, 4096);
    auto counts = std::make_shared<native_io_counts>();
    for (auto& group : rig.groups)
    {
        for (auto& device : group.zd)
        {
            device = std::make_shared<counted_zoned_device>(device, counts);
        }
    }
    std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0), "report-budget");
    pool->create_volume("move", 1);
    pool->create_volume("steady", 4);
    block_volume volume(pool, "steady", 64);
    pool->add_group(rig.create(1));
    *counts = {};
    byte_buffer batch(128_KiB, 83);
    unsigned reclaimed = 0;
    for (unsigned i = 0; i < 10; ++i)
    {
        while (!volume.try_write((static_cast<std::uint64_t>(i % 2)) * 32, batch))
        {
            reclaimed += volume.step_gc().reclaimed;
        }
    }
    check(reclaimed > 0, "overwrite workload crosses a GC boundary");
    volume.flush();
    check(
        volume.read(0, 32) == batch && !counts->full_reports,
        "batched checkpointed overwrites including GC must not request a full physical report"
    );
    pool->append("move", 0, byte_buffer(8192, 67));
    check(pool->begin_balance(pool->sequence()), "populated extents start a balance campaign");
    unsigned steps = 0;
    while (pool->balance_status())
    {
        pool->step_balance(4096);
        check(++steps < 100 && !counts->full_reports, "balance quanta must not enumerate physical zones");
    }
    check(pool->read("move", 0, 2) == byte_buffer(8192, 67), "balance data oracle");
}

void native_tests()
{
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            native_rig rig(config, sector);
            auto stripe = 2 * sector * config.data_members();
            {
                stripe_array array(rig.metadata.create(), rig.devices, 2, 2 * sector);
                check(array.append(0, byte_buffer(sector, 61)) == 0, "native small append");
                for (const auto& d : rig.devices)
                {
                    check(d->report_zones()[0].wp == 0, "partial native tail needs no physical stripe");
                }
                check(array.read(0, 1) == byte_buffer(sector, 61), "checkpoint-protected tail read");
                array.append(0, byte_buffer(stripe * 2 - sector, 63));
                array.append(0, byte_buffer(sector, 65));
                auto report = array.report_zones();
                check(report[0].wp == stripe * 2 / sector + 1, "sealed stripe and partial tail pointer");
                byte_buffer expected(stripe * 2 + sector, 63);
                std::fill_n(expected.begin(), sector, 61);
                std::fill(expected.end() - sector, expected.end(), 65);
                check(
                    array.read(0, static_cast<std::uint32_t>(expected.size() / sector)) == expected,
                    "native stripes and tail form one range"
                );
                array.append(1, byte_buffer(sector, 71));
                array.manage(0, zone_op::finish);
                report = array.report_zones();
                check(report[0].wp == report[0].capacity, "native finish pointer");
                auto whole = array.read(0, static_cast<std::uint32_t>(report[0].length));
                expected.resize(whole.size());
                check(whole == expected, "native finish and capacity holes read zero");
                rejects([&] { array.append(0, byte_buffer(sector)); });
                array.flush();
                array.scrub();
                array.manage(0, zone_op::reset);
                array.append(0, byte_buffer(sector, 73));
                check(
                    array.read(0, 2) ==
                        [&]
                        {
                            byte_buffer b(std::size_t{2} * sector);
                            std::fill_n(b.begin(), sector, 73);
                            return b;
                        }(),
                    "reset generation hides old physical bytes"
                );
                check(array.read(report[1].start, 1) == byte_buffer(sector, 71), "native cross-zone reset isolation");
                array.manage(0, zone_op::close);
                array.manage(0, zone_op::open);
                rejects([&] { array.write(0, byte_buffer(sector)); });
                array.close();
            }
            rig.restart();
            stripe_array recovered(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
            check(
                recovered.read(0, 1) == byte_buffer(sector, 73) && recovered.report_zones()[0].generation == 1,
                "native restart generation/data"
            );
            recovered.append(0, byte_buffer(stripe, 79));
            recovered.scrub();
            for (std::uint32_t missing = 0; missing < config.members; ++missing)
            {
                native_rig cut(rig);
                cut.restart({missing});
                stripe_array degraded(checkpoint_store::assemble(cut.metadata.devices), cut.devices);
                check(
                    degraded.read(0, 1) == byte_buffer(sector, 73)
                        && degraded.read(1, stripe / sector) == byte_buffer(stripe, 79),
                    "native degraded stripe/tail recovery"
                );
                check(!degraded.writable(), "native degraded assembly is read-only");
            }
            // Corruption is an erasure for reads, but scrub must report lost protection.
            auto reports = rig.devices[0]->report_zones();
            std::size_t band = 0;
            while (band < reports.size() && reports[band].wp == 0)
            {
                ++band;
            }
            check(band < reports.size(), "native corruption fixture has a sealed band");
            rig.media[0]->data->bytes[band * 32 * sector] ^= 1;
            check(recovered.read(0, 1) == byte_buffer(sector, 73), "native checksum-directed reconstruction");
            rejects([&] { recovered.scrub(); });
            recovered.repair_zone(0);
            recovered.scrub();
            check(
                recovered.read(0, 1) == byte_buffer(sector, 73),
                "native repair republishes a fully verified physical band"
            );
        }
    }
}

void native_faults()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        for (int operation = 0; operation < 5; ++operation)
        {
            native_rig base(config);
            auto stripe = 1024 * config.data_members();
            byte_buffer old(stripe + 512, 81);
            byte_buffer suffix(operation == 4 ? 3 * stripe : stripe, 83);
            byte_buffer updated = old;
            updated.insert(updated.end(), suffix.begin(), suffix.end());
            {
                stripe_array array(base.metadata.create(), base.devices, 2, 1024);
                array.append(0, old);
                array.append(1, byte_buffer(512, 89));
                if (operation == 2)
                {
                    updated.clear();
                }
                if (operation == 3)
                {
                    updated = old;
                    updated.resize(static_cast<std::size_t>(array.report_zones()[0].capacity * 512));
                }
                array.close();
            }
            base.restart();
            if (operation == 1)
            {
                // Simulate an uncommitted device command on only one mirror/stripe
                // member. The next logical append must copy to a fresh band.
                base.devices[0]->write(1024, byte_buffer(512, 91));
                base.devices[0]->flush();
                base.restart();
            }
            // `durable` is set once the contract promises the result after a crash (RFC 0023 2.2): reset
            // and finish on completion, an append once a FLUSH completed after it, or on completion in
            // the D8 build.
            auto act = [&](stripe_array& array, bool& durable)
            {
                if (operation == 2)
                {
                    array.manage(0, zone_op::reset);
                }
                else if (operation == 3)
                {
                    array.manage(0, zone_op::finish);
                }
                else
                {
                    array.append(0, suffix);
                    durable = per_request_durability;
                    array.flush();
                }
                durable = true;
            };
            native_rig control(base);
            {
                stripe_array array(checkpoint_store::assemble(control.metadata.devices), control.devices);
                bool durable = false;
                act(array, durable);
            }
            auto events = control.metadata.scheduler->events;
            for (auto fault :
                 {fault_kind::crash_before,
                  fault_kind::crash_after,
                  fault_kind::torn,
                  fault_kind::dropped,
                  fault_kind::io_error})
            {
                for (std::size_t point = 0; point <= events; ++point)
                {
                    native_rig cut(base);
                    bool acknowledged = false;
                    bool durable = false;
                    {
                        stripe_array array(checkpoint_store::assemble(cut.metadata.devices), cut.devices);
                        cut.metadata.scheduler->plan = fault_plan{point, fault, 511};
                        try
                        {
                            act(array, durable);
                            acknowledged = true;
                        }
                        catch (const power_cut_event&)
                        {
                        }
                        catch (const error& e)
                        {
                            check(e.code == errc::io, "expected native injected I/O error");
                        }
                        if (!acknowledged)
                        {
                            rejects([&] { array.append(0, byte_buffer(512)); });
                        }
                    }
                    std::vector<std::set<std::uint32_t>> losses{{}};
                    for (std::uint32_t a = 0; a < config.members; ++a)
                    {
                        losses.push_back({a});
                        if (config.parity() == 2)
                        {
                            for (std::uint32_t b = a + 1; b < config.members; ++b)
                            {
                                losses.push_back({a, b});
                            }
                        }
                    }
                    for (const auto& missing : losses)
                    {
                        cut.restart(missing);
                        stripe_array recovered(checkpoint_store::assemble(cut.metadata.devices), cut.devices);
                        auto report = recovered.report_zones();
                        auto visible = report[0].wp * 512;
                        check(
                            visible == old.size() || visible == updated.size(),
                            "native crash publishes an atomic old/new range"
                        );
                        if (durable)
                        {
                            check(
                                visible == updated.size(),
                                "a flushed append, reset or finish survives crash/member loss"
                            );
                        }
                        auto expected = visible == old.size() ? old : updated;
                        expected.resize(static_cast<std::size_t>(report[0].length * 512));
                        check(
                            recovered.read(0, static_cast<std::uint32_t>(report[0].length)) == expected,
                            "native independent logical oracle after crash/member loss"
                        );
                        check(
                            recovered.read(report[1].start, 1) == byte_buffer(512, 89),
                            "native failed append isolates other zones"
                        );
                        ++scenarios;
                    }
                    cut.restart();
                    auto store = checkpoint_store::assemble(cut.metadata.devices);
                    if (!store.healthy())
                    {
                        store.begin_repair();
                        complete_maintenance(store);
                    }
                    stripe_array writable(std::move(store), cut.devices);
                    if (writable.report_zones()[0].state == zone_state::full)
                    {
                        writable.manage(0, zone_op::reset);
                    }
                    auto before = writable.report_zones()[0].wp;
                    writable.append(0, byte_buffer(stripe, 97));
                    check(
                        writable.read(before, stripe / 512) == byte_buffer(stripe, 97),
                        "native recovery remaps divergent pointers before more writes"
                    );
                    writable.scrub();
                    writable.close();
                }
            }
        }
    }
    std::cout << "  " << scenarios << " native append/remap/reset/finish crash/member-loss scenarios\n";
}

void native_volume_tests()
{
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            native_rig rig(config, sector);
            auto factor = sector / 512;
            {
                stripe_array array(rig.metadata.create(), rig.devices, 2, 2 * sector);
                array.create_volume("a", 1);
                array.create_volume("b", 1);
                rejects([&] { array.create_volume("a", 1); });
                rejects([&] { array.create_volume("c", 1); });
                auto result = dispatch(array, {opcode::append, "a", 0, factor, byte_buffer(sector, 101)});
                check(result.append_sector == 0, "native frontend append sector address");
                dispatch(array, {opcode::append, "b", 0, factor, byte_buffer(sector, 103)});
                array.grow_pool(1);
                array.grow_volume("a", 1);
                auto zones = dispatch(array, {opcode::report, "a", 0, 0, {}}).zones;
                check(
                    zones.size() == 2 && zones[1].start_sector == zones[0].length_sectors,
                    "native volume growth preserves contiguous exported address space"
                );
                array.manage_volume("a", 0, zone_op::close);
                auto stripe = 2 * sector * config.data_members();
                auto appended = dispatch(
                    array,
                    {opcode::append, "a", zones[1].start_sector, stripe / 512, byte_buffer(stripe, 107)}
                );
                check(appended.append_sector == zones[1].start_sector, "native noncontiguous extent append address");
                dispatch(array, {opcode::reset, "a", 0, static_cast<std::uint32_t>(zones[0].length_sectors), {}});
                check(
                    array.read_volume("a", 0, 1) == byte_buffer(sector)
                        && array.read_volume("b", 0, 1) == byte_buffer(sector, 103),
                    "native volume reset isolation"
                );
                check(
                    dispatch(array, {opcode::read, "a", zones[1].start_sector, stripe / 512, {}}).data
                        == byte_buffer(stripe, 107),
                    "native grown extent routing"
                );
                rejects([&] { dispatch(array, {opcode::discard, "a", 0, factor, {}}); });
                rejects([&] { array.write_volume("b", zones[0].length_sectors / factor, byte_buffer(sector)); });
                rejects([&] { array.grow_pool(1); });
            }
            rig.restart({0});
            stripe_array recovered(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
            auto zones = recovered.report_volume("a");
            check(
                zones.size() == 2 && recovered.read_volume("a", zones[1].start, 1) == byte_buffer(sector, 107)
                    && recovered.read_volume("b", 0, 1) == byte_buffer(sector, 103),
                "native volume ownership/growth survives restart/member loss"
            );
        }
    }
    for (auto config : layouts)
    {
        native_rig base(config);
        {
            stripe_array a(base.metadata.create(), base.devices, 2, 1024);
            a.create_volume("a", 1);
            a.create_volume("b", 1);
            a.append_volume("a", 0, byte_buffer(512, 109));
            a.append_volume("b", 0, byte_buffer(512, 113));
            a.grow_pool(1);
        }
        native_rig control(base);
        {
            stripe_array a(checkpoint_store::assemble(control.metadata.devices), control.devices);
            a.grow_volume("a", 1);
        }
        auto events = control.metadata.scheduler->events;
        for (std::size_t point = 0; point <= events; ++point)
        {
            native_rig cut(base);
            bool ack = false;
            {
                stripe_array a(checkpoint_store::assemble(cut.metadata.devices), cut.devices);
                cut.metadata.scheduler->plan = fault_plan{point, fault_kind::crash_after, 0};
                try
                {
                    a.grow_volume("a", 1);
                    ack = true;
                }
                catch (const power_cut_event&)
                {
                }
            }
            cut.restart({0});
            stripe_array a(checkpoint_store::assemble(cut.metadata.devices), cut.devices);
            auto zones = a.report_volume("a");
            check(zones.size() == 1 || zones.size() == 2, "native growth has atomic old/new ownership");
            if (ack)
            {
                check(zones.size() == 2, "acknowledged native growth survives member loss");
            }
            check(
                a.read_volume("a", 0, 1) == byte_buffer(512, 109) && a.read_volume("b", 0, 1) == byte_buffer(512, 113),
                "native growth preserves both volumes"
            );
            if (zones.size() == 2)
            {
                check(
                    a.read_volume("a", zones[1].start, 1) == byte_buffer(512),
                    "new native extent is zero-filled logically"
                );
            }
        }
    }
}

void native_tail_tests()
{
    for (auto config : layouts)
    {
        test_rig metadata(config, checkpoint_store::media_size + 12_MiB);
        std::vector<std::shared_ptr<zoned_media_image>> media;
        std::vector<std::shared_ptr<zoned_device>> devices;
        auto connect = [&]
        {
            devices.clear();
            for (const auto& m : media)
            {
                devices.push_back(std::make_shared<memory_zoned_device>(m, metadata.scheduler));
            }
        };
        for (std::uint32_t i = 0; i < config.members; ++i)
        {
            media.push_back(
                std::make_shared<zoned_media_image>(
                    "disk-" + std::to_string(i),
                    physical_geometry{512, 512, 512, 0, 0},
                    6
                )
            );
        }
        connect();
        const auto record_size = ((64_KiB * config.data_members() + 512 + 4095) / 4096) * 4096;
        const auto end_of_slot = checkpoint_store::media_size + 2 * record_size - 1;
        {
            stripe_array a(metadata.create(), devices, 5, 64_KiB);
            // An older, longer frame may leave a suffix in the destination slot.
            for (const auto& m : metadata.media)
            {
                m->bytes[end_of_slot] = 77;
            }
            const auto slots = static_cast<std::ptrdiff_t>(checkpoint_store::media_size + 10 * record_size);
            std::vector<byte_buffer> before;
            before.reserve(metadata.media.size());
            for (const auto& m : metadata.media)
            {
                before.emplace_back(m->bytes.begin() + checkpoint_store::media_size, m->bytes.begin() + slots);
            }
            for (std::uint32_t i = 0; i < 5; ++i)
            {
                a.append(i, byte_buffer(48_KiB, static_cast<std::uint8_t>(131 + i)));
            }
            for (std::size_t m = 0; m < metadata.media.size(); ++m)
            {
                const auto& bytes = metadata.media[m]->bytes;
                check(
                    std::equal(before[m].begin(), before[m].end(), bytes.begin() + checkpoint_store::media_size),
                    "tail-only appends write no tail slot (S1-7d)"
                );
            }
            // Scrub checks the referenced slots (none yet) plus the committed journal patches (4.7.4).
            a.scrub();
            // Tails reach their slots only at checkpoints, which close() writes. T2: version 1 goes to
            // slot 1 of each zone, the slot corrupted below.
            a.close();
            for (const auto& m : metadata.media)
            {
                check(m->bytes[end_of_slot] == 77, "short tail leaves unused slot sectors untouched");
            }
            auto root = checkpoint_store::assemble(metadata.devices, false);
            check(
                root.payload().size() < 1024,
                "replicated tails larger than checkpoint capacity leave a bounded root"
            );
            a.scrub();
        }
        metadata.restart();
        connect();
        metadata.media[0]->bytes[checkpoint_store::media_size + record_size] ^= 1; // Zone 0, tail version 1.
        {
            stripe_array a(checkpoint_store::assemble(metadata.devices), devices);
            auto zones = a.report_zones();
            for (std::uint32_t i = 0; i < 5; ++i)
            {
                check(
                    a.read(zones[i].start, 96) == byte_buffer(48_KiB, static_cast<std::uint8_t>(131 + i)),
                    "replicated tail recovery preserves each zone"
                );
            }
            rejects([&] { a.scrub(); });
            a.repair_zone(0);
            a.scrub();
        }
        for (const auto& m : metadata.media)
        {
            m->bytes[checkpoint_store::media_size] ^= 1; // Repaired version 2, active slot zero.
        }
        metadata.restart();
        connect();
        rejects([&] { stripe_array a(checkpoint_store::assemble(metadata.devices), devices); });
    }
}
} // namespace tau::shora::test
