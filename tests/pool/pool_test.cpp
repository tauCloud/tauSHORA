#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
void pool_block_open_budget()
{
    physical_geometry member{4096, 65536, 65536, 128, 0};
    stripe_journal_layout layout{.logical_max_open = 125, .logical_max_active = 128};
    lab::check_pool_zone_budget(member, layout, 125, true, false);
    rejects([&] { lab::check_pool_zone_budget(member, layout, 126, true, false); });
    rejects([&] { lab::check_pool_zone_budget(member, layout, 125, false, false); });
    lab::check_pool_zone_budget(member, layout, 129, true, true);
    member.max_active = 4;
    layout.logical_max_active = 3;
    rejects([&] { lab::check_pool_zone_budget(member, layout, 3, true, false); });
    lab::check_pool_zone_budget(member, layout, 2, true, false);
    member.max_open = member.max_active = 0;
    layout.logical_max_open = layout.logical_max_active = 128;
    lab::check_pool_zone_budget(member, layout, 128, false, false);
    rejects([&] { lab::check_pool_zone_budget(member, layout, 129, false, false); });
    pool_rig rig({{raid_layout::raid5, 4}}, 240, 4096);
    for (auto& media : rig.groups.front().metadata)
    {
        media->bytes.resize(checkpoint_store::media_size + 12_MiB);
    }
    rig.restart();
    for (auto& media : rig.groups.front().data)
    {
        media->geometry.max_open = 128;
    }
    auto group = rig.create(0);
    lab::check_pool_zone_budget(
        rig.groups.front().zd.front()->geometry(),
        group->journal_layout(),
        group->report_zones().size(),
        true,
        false
    );
    std::shared_ptr<storage_pool> pool = storage_pool::create(group, "finite-raid5");
    pool->create_volume("fs", 4);
    byte_buffer data(128_KiB, 57);
    {
        block_volume volume(pool, "fs", 64);
        unsigned reclaimed = 0;
        for (unsigned i = 0; i < 32; ++i)
        {
            while (!volume.try_write((static_cast<std::uint64_t>(i % 2)) * 32, data))
            {
                reclaimed += volume.step_gc().reclaimed;
            }
        }
        volume.flush();
        check(reclaimed > 0, "four-member RAID5 with 128 open zones crosses a GC boundary");
    }
    pool.reset();
    group.reset();
    rig.restart();
    std::shared_ptr<storage_pool> reopened = rig.pool(1);
    block_volume recovered(reopened, "fs");
    check(recovered.read(0, 32) == data && recovered.read(32, 32) == data, "finite-zone pool recovers extents");
}

void native_pool_tests()
{
    for (auto config : layouts)
    {
        pool_rig rig({config, config, config});
        auto anchor = rig.create(0);
        auto second = rig.create(1);
        auto third = rig.create(2);
        auto pool = storage_pool::create(anchor, "multi-group");
        pool->create_volume("a", 2);
        auto original = pool->volumes().at("a");
        byte_buffer expected(std::size_t{9} * 512, 83);
        pool->append("a", 0, expected);
        pool->append("a", 1, byte_buffer(512, 89));
        pool->add_group(second);
        pool->grow_volume("a", 3);
        pool->create_volume("b", 2);
        auto extents = pool->volumes().at("a").extents;
        check(
            extents[0].group == original.extents[0].group && extents[0].zone == original.extents[0].zone
                && extents[1].group == original.extents[1].group && extents[1].zone == original.extents[1].zone,
            "adding a group and growing a volume preserve existing logical addresses"
        );
        check(
            std::any_of(extents.begin(), extents.end(), [](const auto& x) { return x.group == 1; }),
            "whole zones are allocated across groups"
        );
        pool->append("b", 0, byte_buffer(512, 97));
        auto before = pool->report_volume("a")[0];
        pool->begin_move("a", 0, pool->groups()[1].id);
        rejects([&] { pool->append("a", 0, byte_buffer(512)); });
        rejects([&] { pool->manage("a", 0, zone_op::reset); });
        pool->step_move(4096);
        pool->step_move(4096);
        pool->pause_move(true);
        auto sequence = pool->sequence();
        check(!pool->step_move() && pool->sequence() == sequence, "paused pool move retains reservation without work");
        pool->append("b", 0, byte_buffer(512, 101));
        pool->flush(); // pool data survives the restart once flushed (RFC 0023 2.2)
        pool.reset();
        anchor.reset();
        second.reset();
        third.reset();
        rig.restart();
        pool = rig.pool();
        check(pool->move_status()->paused, "pool move pause survives reassembly from HDD members");
        pool->pause_move(false);
        finish_pool_move(*pool);
        auto after = pool->report_volume("a")[0];
        // The open source zone reassembled closed (open is volatile, 2.2), and the destination takes
        // that state.
        check(
            before.state == zone_state::implicit_open && after.generation == before.generation && after.wp == before.wp
                && after.state == zone_state::closed,
            "cross-group promotion preserves logical zone contract"
        );
        check(pool->read("a", 0, 9) == expected, "pool move preserves source contents");
        pool->manage("a", 0, zone_op::reset);
        check(
            pool->report_volume("a")[0].generation == before.generation + 1
                && pool->read("a", 0, 9) == byte_buffer(std::size_t{9} * 512),
            "reset after movement increments logical generation and hides old bytes"
        );
        expected.assign(std::size_t{11} * 512, 103);
        pool->append("a", 0, expected);
        pool->manage("a", 0, zone_op::finish);
        pool->begin_move("a", 0, pool->groups()[0].id);
        pool->step_move(4096);
        pool->cancel_move();
        check(
            !pool->move_status() && pool->read("a", 0, 11) == expected,
            "cancelled pool move retains authoritative source"
        );
        pool->begin_move("a", 0, pool->groups()[0].id);
        finish_pool_move(*pool);
        check(
            pool->report_volume("a")[0].state == zone_state::full && pool->read("a", 0, 11) == expected,
            "full-zone migration preserves valid bytes and finish state"
        );
        pool->add_group(rig.open(2));
        pool->grow_volume("b", 3);
        pool->scrub();
        check(
            pool->read("b", 0, 2) ==
                [&]
                {
                    byte_buffer b(512, 97);
                    b.insert(b.end(), 512, 101);
                    return b;
                }(),
            "unrelated zone accepts writes throughout migration"
        );
        pool.reset();
        rig.restart();
        // Fail independently in every group, including the catalog anchor.
        std::set<std::string> missing;
        for (const auto& g : rig.groups)
        {
            for (std::uint32_t i = 0; i < config.parity(); ++i)
            {
                missing.insert(g.metadata[i]->identity);
            }
        }
        rig.restart(missing);
        pool = rig.pool(3);
        check(
            pool->read("a", 0, 11) == expected && pool->volumes().at("a").uuid == original.uuid,
            "multi-group degraded assembly preserves data and volume identity"
        );
        rejects([&] { pool->create_volume("readonly", 1); });
        rejects([&] { pool->manage("a", 0, zone_op::reset); });
        pool.reset();
        rig.restart();
        // A read-only catalog fences writes even to a fully healthy data group.
        auto readonly_anchor =
            std::make_shared<stripe_array>(checkpoint_store::assemble(rig.groups[0].md, false), rig.groups[0].zd);
        pool = std::make_unique<storage_pool>(std::vector{readonly_anchor, rig.open(1), rig.open(2)});
        auto reports = pool->report_volume("a");
        check(pool->group_writable(1), "data group is independently writable during catalog fencing test");
        rejects([&] { pool->manage("a", 2, zone_op::reset); });
        rejects([&] { pool->write("a", reports[2].start, byte_buffer(512, 131)); });
        rejects([&] { pool->append("a", 2, byte_buffer(512, 131)); });
        check(pool->read("a", reports[2].start, 1) == byte_buffer(512), "read-only catalog fences every data mutation");
        pool.reset();
        readonly_anchor.reset();
        rig.restart();
        // An unavailable data group affects its extents, not the catalog or
        // independently mapped zones in another group.
        pool = std::make_unique<storage_pool>(std::vector{rig.open(0), rig.open(2)});
        check(
            pool->read("a", 0, 11) == expected,
            "unaffected pool extents remain readable when another group is unavailable"
        );
        rejects([&] { pool->read("a", pool->report_volume("a")[0].length * 2, 1); });
    }
    pool_rig mixed({{raid_layout::mirror, 2}, {raid_layout::raid5, 3}});
    auto p = storage_pool::create(mixed.create(0), "mixed");
    p->add_group(mixed.create(1));
    p->create_volume("mirror", 1);
    p->create_volume("parity", 2, p->groups()[1].id);
    p->append("mirror", 0, byte_buffer(512, 107));
    p->append("parity", 0, byte_buffer(512, 109));
    rejects([&] { p->begin_move("mirror", 0, p->groups()[1].id); });
    check(
        p->read("mirror", 0, 1) == byte_buffer(512, 107) && p->read("parity", 0, 1) == byte_buffer(512, 109),
        "pool supports distinct immutable per-volume protection policies"
    );
    // Open and close are volatile (RFC 0023 2.2): a migration frozen while its source zone was open
    // resumes after the zone reassembles closed, or empty when it held no data.
    for (bool holds_data : {false, true})
    {
        pool_rig opened({{raid_layout::raid5, 3}, {raid_layout::raid5, 3}});
        {
            auto pool = storage_pool::create(opened.create(0), "opened");
            pool->add_group(opened.create(1));
            pool->create_volume("o", 1);
            if (holds_data)
            {
                pool->append("o", 0, byte_buffer(512, 113));
            }
            pool->manage("o", 0, zone_op::open);
            const auto source = pool->volumes().at("o").extents[0].group;
            pool->begin_move("o", 0, pool->groups()[1 - source].id);
        }
        opened.restart();
        auto pool = opened.pool();
        finish_pool_move(*pool);
        const auto zone = pool->report_volume("o")[0];
        check(
            zone.wp - zone.start == (holds_data ? 1U : 0U) && zone.state != zone_state::full
                && pool->read("o", 0, 1) == byte_buffer(512, holds_data ? 113 : 0),
            "a migration frozen with an open source zone resumes after reassembly"
        );
        // The destination takes the reassembled source state, not the recorded open one.
        check(
            zone.state == (holds_data ? zone_state::closed : zone_state::empty),
            "a migrated zone that reassembled closed or empty is not reopened"
        );
    }
}

void pool_frontend_tests()
{
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            pool_rig rig({config, config}, 240, sector);
            auto pool = storage_pool::create(rig.create(0), "frontend");
            pool->add_group(rig.create(1));
            pool->create_volume("v", 4);
            auto factor = sector / 512;
            auto native = pool->report_volume("v");
            frontend_request r{opcode::report, "v", 0, 0, {}};
            auto zones = dispatch(*pool, r).zones;
            check(
                zones.size() == 4 && zones[1].start_sector == native[1].start * factor
                    && zones[0].capacity_sectors == native[0].capacity * factor,
                "pool frontend reports Linux sector units"
            );
            r = {opcode::append, "v", 0, factor, byte_buffer(sector, 31)};
            check(
                dispatch(*pool, r).append_sector == 0 && dispatch(*pool, r).append_sector == factor,
                "pool frontend returns append positions"
            );
            r = {opcode::read, "v", 0, 2 * factor, {}};
            check(
                dispatch(*pool, r).data == byte_buffer(std::size_t{2} * sector, 31),
                "pool frontend reads appended data"
            );
            r = {opcode::write_zeroes, "v", std::uint64_t{2} * factor, factor, {}};
            dispatch(*pool, r);
            r = {opcode::write, "v", zones[1].start_sector, factor, byte_buffer(sector, 37)};
            dispatch(*pool, r);
            r = {opcode::read, "v", zones[1].start_sector - factor, 2 * factor, {}};
            auto expected = byte_buffer(sector);
            expected.insert(expected.end(), sector, 37);
            check(
                dispatch(*pool, r).data == expected,
                "pool frontend reads across a group boundary and unwritable tail"
            );
            r = {opcode::append, "v", factor, factor, byte_buffer(sector)};
            rejects([&] { dispatch(*pool, r); });
            r = {opcode::write, "v", std::uint64_t{3} * factor, factor, byte_buffer(sector - 1)};
            rejects([&] { dispatch(*pool, r); });
            r = {opcode::read, "missing", 0, factor, {}};
            rejects([&] { dispatch(*pool, r); });
            if (factor > 1)
            {
                r = {opcode::read, "v", 1, factor, {}};
                rejects([&] { dispatch(*pool, r); });
            }
            r = {opcode::discard, "v", 0, factor, {}};
            rejects([&] { dispatch(*pool, r); });
            r = {opcode::reset, "v", 0, factor, {}};
            rejects([&] { dispatch(*pool, r); });
            r.sectors = static_cast<std::uint32_t>(zones[0].length_sectors);
            dispatch(*pool, r);
            check(pool->read("v", 0, 3) == byte_buffer(std::size_t{3} * sector), "pool frontend reset hides old data");
            r.op = opcode::open;
            dispatch(*pool, r);
            r.op = opcode::close;
            dispatch(*pool, r);
            r.op = opcode::finish;
            dispatch(*pool, r);
            check(pool->report_volume("v")[0].state == zone_state::full, "pool frontend forwards zone management");
            r = {opcode::flush, "v", 0, 0, {}};
            dispatch(*pool, r);
            r = {opcode::report, "v", zones[1].start_sector + factor, 0, {}};
            check(
                dispatch(*pool, r).zones.front().start_sector == zones[1].start_sector,
                "pool report includes containing zone"
            );
            auto lease = pool->acquire_volume("v");
            r = {opcode::reset, "v", 0, static_cast<std::uint32_t>(zones[0].length_sectors), {}};
            rejects([&] { dispatch(*pool, r); });
            dispatch(*pool, r, lease);
            r = {opcode::append, "v", 0, factor, byte_buffer(sector, 43)};
            rejects([&] { dispatch(*pool, r); });
            check(dispatch(*pool, r, lease).append_sector == 0, "pool frontend conveys owning append capability");
            r = {opcode::write, "v", factor, factor, byte_buffer(sector, 47)};
            dispatch(*pool, r, lease);
            r = {opcode::write_zeroes, "v", std::uint64_t{2} * factor, factor, {}};
            dispatch(*pool, r, lease);
            check(
                pool->read("v", 1, 1) == byte_buffer(sector, 47) && pool->read("v", 2, 1) == byte_buffer(sector),
                "leased pool frontend writes and zeroes preserve units"
            );
        }
    }
}

void full_zone_append_bounds()
{
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            native_rig rig(config, sector);
            for (auto& media : rig.media)
            {
                media = std::make_shared<zoned_media_image>(
                    media->data->identity,
                    physical_geometry{sector, 32, 32, 0, 0},
                    4
                );
            }
            rig.restart();
            stripe_array a(rig.metadata.create(), rig.devices, 2, 2 * sector);
            a.create_volume("both", 2);
            auto count = a.report_zones()[0].capacity;
            a.append(0, byte_buffer(static_cast<std::size_t>(count * sector), 17));
            rejects([&] { a.append(0, byte_buffer(sector, 19)); });
            rejects([&] { a.append_volume("both", 0, byte_buffer(sector, 19)); });
            auto lease = a.acquire_volume("both");
            rejects([&] { a.append_volume("both", 0, byte_buffer(sector, 19), lease); });
            check(
                a.read(a.report_zones()[1].start, 1) == byte_buffer(sector),
                "full-zone append never rolls into the next native zone"
            );
        }
    }
    for (auto config : layouts)
    {
        pool_rig rig({config}, 256);
        auto p = storage_pool::create(rig.create(0), "pool-full-zone");
        p->create_volume("v", 2);
        auto report = p->report_volume("v");
        p->append("v", 0, byte_buffer(static_cast<std::size_t>(report[0].capacity * 512), 23));
        rejects([&] { p->append("v", 0, byte_buffer(512, 29)); });
        check(
            p->read("v", report[1].start, 1) == byte_buffer(512),
            "full-zone append never changes the next pool extent"
        );
    }
}

void native_pool_faults(bool live)
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        for (unsigned operation = 0; operation < 7; ++operation)
        {
            if (live && operation != 1 && operation != 3)
            {
                continue;
            }
            pool_rig base({config, config, config});
            byte_buffer expected(std::size_t{9} * 512, 113);
            std::string uuid;
            {
                auto a = base.create(0);
                auto b = base.create(1);
                (void)base.create(2);
                auto p = storage_pool::create(a, "pool-faults");
                p->add_group(b);
                p->create_volume("v", 4);
                uuid = p->volumes().at("v").uuid;
                p->append("v", 0, expected);
                p->append("v", 1, byte_buffer(512, 127));
                if (operation >= 4)
                {
                    p->begin_move("v", 0, p->groups()[1].id);
                }
                p->close();
            }
            auto act = [&](pool_rig& rig, storage_pool& p)
            {
                auto lease = live ? p.acquire_volume("v") : std::shared_ptr<void>{};
                if (operation == 0)
                {
                    p.create_volume("extra", 1);
                }
                else if (operation == 1)
                {
                    p.grow_volume("v", 1, lease);
                }
                else if (operation == 2)
                {
                    p.add_group(rig.open(2));
                }
                else if (operation == 3)
                {
                    p.begin_move("v", 0, p.groups()[1].id, lease, live);
                }
                else if (operation == 4)
                {
                    finish_pool_move(p);
                }
                else if (operation == 5)
                {
                    p.pause_move(true);
                }
                else
                {
                    p.cancel_move();
                }
            };
            pool_rig control(base);
            {
                auto p = control.pool();
                act(control, *p);
            }
            auto events = control.scheduler->events;
            for (auto fault :
                 {fault_kind::crash_before,
                  fault_kind::crash_after,
                  fault_kind::torn,
                  fault_kind::dropped,
                  fault_kind::io_error})
            {
                for (std::size_t point = 0; point <= events; ++point)
                {
                    pool_rig cut(base);
                    bool ack = false;
                    {
                        auto p = cut.pool();
                        cut.scheduler->plan = fault_plan{point, fault, 511};
                        try
                        {
                            act(cut, *p);
                            ack = true;
                        }
                        catch (const power_cut_event&)
                        {
                        }
                        catch (const error& e)
                        {
                            check(e.code == errc::io, "expected pool transaction I/O fault");
                        }
                    }
                    // Independently lose a maximum-budget set in both committed groups.
                    // Rotate identities by fault point to cover every member as well as
                    // the healthy assembly. The separate-process file integration test
                    // checks the exhaustive independent maximum-loss combinations.
                    for (bool loss : {false, true})
                    {
                        std::set<std::string> missing;
                        if (loss)
                        {
                            for (std::size_t g = 0; g < 2; ++g)
                            {
                                for (std::uint32_t j = 0; j < config.parity(); ++j)
                                {
                                    missing.insert(cut.groups[g].metadata[(point + g + j) % config.members]->identity);
                                }
                            }
                        }
                        cut.restart(missing);
                        auto p = cut.pool();
                        auto v = p->volumes().at("v");
                        check(
                            v.uuid == uuid && p->read("v", 0, 9) == expected,
                            "pool crash/loss preserves volume UUID and acknowledged data"
                        );
                        check(
                            p->read("v", p->groups()[0].zone_blocks, 1) == byte_buffer(512, 127),
                            "pool crash isolates another group's extent"
                        );
                        if (live && p->move_status())
                        {
                            check(p->move_status()->paused, "interrupted paused start never publishes a running job");
                        }
                        if (ack)
                        {
                            if (!operation)
                            {
                                check(p->volumes().contains("extra"), "acknowledged pool allocation persists");
                            }
                            else if (operation == 1)
                            {
                                check(v.extents.size() == 5, "acknowledged pool growth persists");
                            }
                            else if (operation == 2)
                            {
                                check(p->groups().size() == 3, "acknowledged group addition persists");
                            }
                            else if (operation == 3)
                            {
                                check(p->move_status().has_value(), "acknowledged migration reservation persists");
                            }
                            else if (operation == 4)
                            {
                                check(
                                    !p->move_status() && v.extents[0].group == 1,
                                    "acknowledged migration promotion persists"
                                );
                            }
                            else if (operation == 5)
                            {
                                check(
                                    p->move_status() && p->move_status()->paused,
                                    "acknowledged migration pause persists"
                                );
                            }
                            else
                            {
                                check(!p->move_status(), "acknowledged migration cancellation persists");
                            }
                        }
                        ++scenarios;
                    }
                    cut.restart();
                    auto p = cut.pool(2, true);
                    if (operation == 2)
                    {
                        p->add_group(cut.open(2, true));
                    }
                    if (p->move_status())
                    {
                        p->pause_move(false);
                        finish_pool_move(*p);
                    }
                    check(
                        p->read("v", 0, 9) == expected,
                        "pool resumes after interrupted catalog publication or copying"
                    );
                    p->scrub();
                }
            }
        }
    }
    std::cout << "  " << scenarios
              << " multi-group catalog/allocation/migration crash and independent-group-loss scenarios\n";
}

void native_pool_format_faults()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        pool_rig base({config});
        {
            auto a = base.create(0);
        }
        pool_rig control(base);
        {
            auto p = storage_pool::create(control.open(0), "format-resume");
        }
        auto events = control.scheduler->events;
        for (auto fault :
             {fault_kind::crash_before,
              fault_kind::crash_after,
              fault_kind::torn,
              fault_kind::dropped,
              fault_kind::io_error})
        {
            for (std::size_t point = 0; point <= events; ++point)
            {
                pool_rig cut(base);
                {
                    auto a = cut.open(0);
                    cut.scheduler->plan = fault_plan{point, fault, 511};
                    try
                    {
                        auto p = storage_pool::create(a, "format-resume");
                    }
                    catch (const power_cut_event&)
                    {
                    }
                    catch (const error& e)
                    {
                        check(e.code == errc::io, "expected pool format fault");
                    }
                }
                cut.restart();
                auto a = cut.open(0, true);
                auto p = storage_pool::create(a, "format-resume");
                p->create_volume("v", 1);
                p->append("v", 0, byte_buffer(512, 131));
                p->scrub();
                check(
                    p->read("v", 0, 1) == byte_buffer(512, 131),
                    "interrupted protected pool format resumes without host-side state"
                );
                ++scenarios;
            }
        }
    }
    std::cout << "  " << scenarios << " resumable pool format fault scenarios\n";
}

void shared_native_volume_tests()
{
    for (auto config : layouts)
    {
        native_rig rig(config, 512, 10);
        for (auto& media : rig.media)
        {
            media =
                std::make_shared<zoned_media_image>(media->data->identity, physical_geometry{512, 32, 28, 4, 8}, 10);
        }
        rig.restart();
        auto array = std::make_shared<stripe_array>(rig.metadata.create(), rig.devices, 9, 1024);
        array->create_volume("metadata", 6);
        array->create_volume("data", 2);
        auto block = std::make_unique<block_volume>(array, "metadata", 6);
        block->write(0, byte_buffer(4096, 19));
        rejects([&] { block_volume duplicate(array, "metadata"); });
        rejects([&] { array->acquire_volume("metadata"); });
        rejects([&] { array->manage_volume("metadata", 0, zone_op::reset); });
        rejects([&] { array->append_volume("metadata", 1, byte_buffer(512)); });
        rejects([&] { array->write_volume("metadata", 0, byte_buffer(512)); });
        rejects([&] { array->manage(0, zone_op::reset); });
        rejects([&] { array->append(1, byte_buffer(512)); });
        rejects([&] { array->write(0, byte_buffer(512)); });
        rejects([&] { array->grow_volume("metadata", 1); });
        check(block->read(0, 1) == byte_buffer(4096, 19), "raw mutators cannot bypass a live translated-volume lease");
        auto lease = array->acquire_volume("data");
        rejects([&] { array->acquire_volume("data"); });
        rejects([&] { array->append_volume("data", 0, byte_buffer(512)); });
        auto wrong = std::make_shared<int>(0);
        rejects([&] { array->append_volume("data", 0, byte_buffer(512), wrong); });
        std::shared_ptr<void> alias(wrong, lease.get());
        rejects([&] { array->append_volume("data", 0, byte_buffer(512), alias); });
        rejects([&] { array->manage_volume("metadata", 0, zone_op::reset, lease); });
        rejects([&] { array->grow_volume("data", 1); });
        frontend_request request{opcode::append, "data", 0, 1, byte_buffer(512, 23)};
        rejects([&] { dispatch(*array, request); });
        check(dispatch(*array, request, lease).append_sector == 0, "native dispatch conveys the volume capability");
        array->manage_volume("data", 0, zone_op::reset, lease);
        std::exception_ptr block_error;
        std::exception_ptr native_error;
        std::thread block_writer(
            [&]
            {
                try
                {
                    for (unsigned i = 0; i < 48; ++i)
                    {
                        block->write(i % 6, byte_buffer(4096, static_cast<std::uint8_t>(31 + i)));
                    }
                }
                catch (...)
                {
                    block_error = std::current_exception();
                }
            }
        );
        std::thread native_writer(
            [&]
            {
                try
                {
                    for (unsigned i = 0; i < 16; ++i)
                    {
                        array->append_volume("data", 0, byte_buffer(512, static_cast<std::uint8_t>(91 + i)), lease);
                    }
                }
                catch (...)
                {
                    native_error = std::current_exception();
                }
            }
        );
        block_writer.join();
        native_writer.join();
        if (block_error)
        {
            std::rethrow_exception(block_error);
        }
        if (native_error)
        {
            std::rethrow_exception(native_error);
        }
        byte_buffer expected;
        for (unsigned i = 0; i < 16; ++i)
        {
            expected.insert(expected.end(), 512, static_cast<std::uint8_t>(91 + i));
        }
        check(
            array->read_volume("data", 0, 16) == expected,
            "concurrent native appends survive translated metadata GC"
        );
        for (unsigned i = 0; i < 6; ++i)
        {
            check(
                block->read(i, 1) == byte_buffer(4096, static_cast<std::uint8_t>(73 + i)),
                "concurrent translated writes retain latest versions"
            );
        }
        block->scrub();
        block.reset();
        block = std::make_unique<block_volume>(array, "metadata");
        for (unsigned i = 0; i < 6; ++i)
        {
            check(
                block->read(i, 1) == byte_buffer(4096, static_cast<std::uint8_t>(73 + i)),
                "new translated view recovers after the prior lease is released"
            );
        }
        block.reset();
        lease.reset();
        array.reset();
        rig.restart();
        array = std::make_shared<stripe_array>(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        block = std::make_unique<block_volume>(array, "metadata");
        check(
            array->read_volume("data", 0, 16) == expected,
            "shared-array restart preserves the separate native volume"
        );
        for (unsigned i = 0; i < 6; ++i)
        {
            check(
                block->read(i, 1) == byte_buffer(4096, static_cast<std::uint8_t>(73 + i)),
                "shared-array restart recovers protected metadata records"
            );
        }
        block->scrub();
    }
}
} // namespace tau::shora::test

namespace tau::shora::test
{
// RFC 0023 5.4 (S1-8b): a translated write whose data lands in group 1 commits the data with FUA in
// group 1 and applies its map change in group 0 without a commit. A power cut before a FLUSH leaves
// group 1's records ahead of the durable map: recovery treats them as dead space and the block reads
// its flushed value. After a FLUSH, data and map both survive.
void pool_cross_group_commit()
{
    pool_rig rig({layouts[1], layouts[1]});
    std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0), "cross-group");
    // Allocation prefers the group with the fewest zones: "filler" stays in group 0, "b" lands in 1.
    pool->create_volume("filler", 5);
    pool->add_group(rig.create(1));
    pool->create_volume("b", 4);
    const auto extents = pool->volumes().at("b").extents;
    check(
        std::ranges::all_of(extents, [](const auto& x) { return x.group == 1; }),
        "the translated volume lives in data group 1"
    );
    block_volume b(pool, "b", 4);
    {
        pool_rig crashed(rig); // the durable images only: every cached write is dropped
        std::shared_ptr<storage_pool> reopened = crashed.pool();
        block_volume recovered(reopened, "b");
        check(
            recovered.read(0, 4) == byte_buffer(std::size_t{4} * 4096),
            "creating a translated volume is durable on completion"
        );
    }
    for (std::uint64_t lba = 0; lba < 3; ++lba)
    {
        const auto value = static_cast<std::uint8_t>(41 + lba);
        b.write(lba, byte_buffer(4096, value));
        {
            pool_rig crashed(rig);
            std::shared_ptr<storage_pool> reopened = crashed.pool();
            block_volume recovered(reopened, "b");
            for (std::uint64_t i = 0; i < lba; ++i)
            {
                check(
                    recovered.read(i, 1) == byte_buffer(4096, static_cast<std::uint8_t>(41 + i)),
                    "flushed cross-group writes survive a power cut"
                );
            }
            // The D8 build commits the map change with the write (RFC 0023 2.5).
            check(
                recovered.read(lba, 1) == byte_buffer(4096, per_request_durability ? value : 0),
                "an unflushed cross-group write whose map change was lost reads its flushed value"
            );
            recovered.write(lba, byte_buffer(4096, 91));
            recovered.flush();
            check(recovered.read(lba, 1) == byte_buffer(4096, 91), "recovery skips the unpublished records");
            recovered.scrub();
        }
        b.flush();
        pool_rig crashed(rig);
        std::shared_ptr<storage_pool> reopened = crashed.pool();
        block_volume recovered(reopened, "b");
        for (std::uint64_t i = 0; i <= lba; ++i)
        {
            check(
                recovered.read(i, 1) == byte_buffer(4096, static_cast<std::uint8_t>(41 + i)),
                "a flushed cross-group write keeps its data and its map after a power cut"
            );
        }
    }
}
} // namespace tau::shora::test
