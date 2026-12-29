#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
void native_maintenance_tests()
{
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            for (auto kind : {stripe_maintenance_kind::scrub, stripe_maintenance_kind::rebalance})
            {
                const auto unit = 2 * sector;
                const auto stripe = unit * config.data_members();
                native_rig rig(config, sector);
                auto counts = std::make_shared<native_io_counts>();
                for (auto& d : rig.devices)
                {
                    d = std::make_shared<counted_zoned_device>(d, counts);
                }
                auto a = std::make_unique<stripe_array>(rig.metadata.create(), rig.devices, 3, unit);
                byte_buffer expected(stripe * 8 + sector, 173);
                a->append(0, expected);
                a->append(1, byte_buffer(sector, 181));
                a->begin_maintenance(kind);
                rejects([&] { a->begin_maintenance(kind); });
                rejects([&] { a->grow_pool(1); });
                rejects([&] { a->step_maintenance(unit - 1); });
                for (unsigned i = 0; i < 3; ++i)
                {
                    a->step_maintenance(unit);
                }
                a->pause_maintenance(true);
                auto sequence = a->checkpoint_sequence();
                check(
                    !a->step_maintenance(unit) && a->checkpoint_sequence() == sequence,
                    "paused native maintenance does no work"
                );
                a.reset();
                a = reopen_maintenance(rig);
                check(
                    a->maintenance_status()->paused && a->maintenance_status()->zone == 0,
                    "native maintenance pause and zone survive restart"
                );
                a->pause_maintenance(false);
                // Change the currently scanned generation and another zone between steps.
                a->step_maintenance(unit);
                a->manage(0, zone_op::reset);
                expected.assign(stripe * 5 + sector, 193);
                a->append(0, expected);
                a->step_maintenance(unit);
                a->append(0, byte_buffer(stripe, 197));
                expected.insert(expected.end(), stripe, 197);
                a->append(1, byte_buffer(sector, 199));
                a->manage(0, zone_op::finish);
                a.reset();
                a = reopen_maintenance(rig);
                // Instrument the same source through a new lease after reopening.
                a.reset();
                rig.restart();
                for (auto& d : rig.devices)
                {
                    d = std::make_shared<counted_zoned_device>(d, counts);
                }
                a = std::make_unique<stripe_array>(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
                std::size_t steps = 0;
                std::size_t reads = 0;
                while (a->maintenance_status())
                {
                    *counts = {};
                    a->step_maintenance(unit);
                    check(
                        counts->read + counts->written <= static_cast<std::size_t>(3 * config.members) * unit,
                        "native maintenance stripe I/O obeys its quantum"
                    );
                    check(
                        counts->largest <= unit && counts->commands <= config.members,
                        "native maintenance request and command bounds"
                    );
                    reads += counts->read;
                    check(++steps < 200, "native maintenance terminates after foreground mutation/restart");
                }
                check(reads > 0 && steps > 5, "long native maintenance yields across stripe quanta");
                check(
                    a->read(0, static_cast<std::uint32_t>(expected.size() / sector)) == expected,
                    "maintenance preserves current generation and appended bytes"
                );
                auto start = a->report_zones()[1].start;
                check(
                    a->read(start, 2) ==
                        [&]
                        {
                            byte_buffer b(sector, 181);
                            b.insert(b.end(), sector, 199);
                            return b;
                        }(),
                    "maintenance isolates concurrent other-zone writes"
                );
                a->scrub();
                a->begin_maintenance(kind);
                a->step_maintenance(unit);
                a->cancel_maintenance();
                a.reset();
                a = reopen_maintenance(rig);
                check(!a->maintenance_status(), "native maintenance cancellation persists");
                check(
                    a->read(0, static_cast<std::uint32_t>(expected.size() / sector)) == expected,
                    "cancellation retains committed contents"
                );
                a->begin_maintenance(kind);
                // Restart after each durable zone checkpoint: no process-local copy
                // cursor is required to advance a persistent job.
                while (a->maintenance_status())
                {
                    auto before = a->checkpoint_sequence();
                    do
                    {
                        a->step_maintenance(unit);
                    } while (a->maintenance_status() && a->checkpoint_sequence() == before);
                    a.reset();
                    a = reopen_maintenance(rig);
                }
                a->scrub();
            }
        }
    }
    for (auto config : layouts)
    {
        native_rig rig(config);
        auto a = std::make_unique<stripe_array>(rig.metadata.create(), rig.devices, 3, 1024);
        byte_buffer expected(3_KiB * config.data_members(), 211);
        a->append(0, expected);
        a->begin_maintenance(stripe_maintenance_kind::rebalance);
        a->step_maintenance(1024);
        a->step_maintenance(1024);
        a->step_maintenance(1024);
        // The source occupies band 0; first scratch is band 1. Corruption after
        // copy/readback must be detected by the separate promotion verification.
        rig.media[0]->data->bytes[std::size_t{32} * 512] ^= 1;
        rejects([&] { a->step_maintenance(1024); });
        a.reset();
        a = reopen_maintenance(rig);
        finish_native_maintenance(*a);
        check(
            a->read(0, static_cast<std::uint32_t>(expected.size() / 512)) == expected,
            "corrupt uncommitted relocation is discarded after restart"
        );
        a->scrub();
        a->begin_maintenance(stripe_maintenance_kind::scrub);
        auto reports = rig.devices[0]->report_zones();
        std::size_t band = 0;
        while (band < reports.size() && reports[band].wp == 0)
        {
            ++band;
        }
        rig.media[0]->data->bytes[band * 32 * 512] ^= 1;
        finish_native_maintenance(*a);
        const auto report = a->maintenance_report();
        check(
            report.complete && report.errors == 1 && report.findings.front().member == 0 && !a->poisoned(),
            "a media error completes scrub with a finding"
        );
        a.reset();
        a = reopen_maintenance(rig);
        a->repair_zone(0);
        finish_native_maintenance(*a);
        a->scrub();
    }
}

void native_maintenance_preemption()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        for (auto kind : {stripe_maintenance_kind::scrub, stripe_maintenance_kind::rebalance})
        {
            native_rig source(config);
            byte_buffer expected(3_KiB * config.data_members() + 512, 229);
            {
                stripe_array a(source.metadata.create(), source.devices, 2, 1024);
                a.append(0, expected);
                a.manage(0, zone_op::finish);
                a.append(1, byte_buffer(512, 233));
                a.begin_maintenance(kind);
                a.step_maintenance(1024);
                a.pause_maintenance(true);
            }
            native_replacement_rig control(source);
            std::set<std::string> missing;
            for (const auto& [slot, replacement] : control.replacements)
            {
                (void)replacement;
                missing.insert(control.base.metadata.media[slot]->identity);
            }
            auto original = [&](native_replacement_rig& rig)
            {
                std::vector<std::shared_ptr<storage_device>> metadata;
                std::vector<std::shared_ptr<zoned_device>> data;
                auto old_identity = [&](const auto& id)
                {
                    return std::any_of(
                        rig.base.metadata.media.begin(),
                        rig.base.metadata.media.end(),
                        [&](const auto& m) { return m->identity == id; }
                    );
                };
                for (const auto& d : rig.metadata)
                {
                    if (old_identity(d->identity()))
                    {
                        metadata.push_back(d);
                    }
                }
                for (const auto& d : rig.data)
                {
                    if (old_identity(d->identity()))
                    {
                        data.push_back(d);
                    }
                }
                return std::make_unique<stripe_array>(checkpoint_store::assemble(metadata), data);
            };
            auto enroll = [&](native_replacement_rig& rig, stripe_array& a)
            {
                a.begin_replacement(rig.replacements);
                while (!a.writable())
                {
                    a.step_rebuild(1024);
                }
            };
            control.restart(missing);
            {
                auto a = original(control);
                enroll(control, *a);
            }
            auto events = control.base.metadata.scheduler->events;
            for (auto fault :
                 {fault_kind::crash_before,
                  fault_kind::crash_after,
                  fault_kind::torn,
                  fault_kind::dropped,
                  fault_kind::io_error})
            {
                for (std::size_t point = 0; point <= events; ++point)
                {
                    native_replacement_rig cut(source);
                    cut.restart(missing);
                    bool acknowledged = false;
                    {
                        auto a = original(cut);
                        cut.base.metadata.scheduler->plan = fault_plan{point, fault, 511};
                        try
                        {
                            enroll(cut, *a);
                            acknowledged = true;
                        }
                        catch (const power_cut_event&)
                        {
                        }
                        catch (const error& e)
                        {
                            check(e.code == errc::io, "expected maintenance-preemption fault");
                        }
                    }
                    cut.restart(missing);
                    auto store = checkpoint_store::assemble(cut.metadata);
                    bool all_current = std::all_of(
                        store.members().begin(),
                        store.members().end(),
                        [&](const auto& id)
                        {
                            return std::any_of(
                                cut.metadata.begin(),
                                cut.metadata.end(),
                                [&](const auto& d) { return d->identity() == id; }
                            );
                        }
                    );
                    if (all_current && !store.maintenance() && !store.healthy())
                    {
                        store.begin_repair();
                        complete_maintenance(store);
                    }
                    auto a = std::make_unique<stripe_array>(std::move(store), cut.data);
                    check(
                        a->read(0, static_cast<std::uint32_t>(expected.size() / 512)) == expected,
                        "replacement preemption preserves maintenance source mapping"
                    );
                    check(
                        a->read(a->report_zones()[1].start, 1) == byte_buffer(512, 233),
                        "preemption preserves another zone"
                    );
                    if (a->rebuild_status())
                    {
                        check(!a->maintenance_status(), "durable replacement supersedes remaining maintenance");
                        finish_native_rebuild(*a);
                        a->scrub();
                        check(
                            a->read(0, static_cast<std::uint32_t>(expected.size() / 512)) == expected,
                            "preempted rebuild restores native contents"
                        );
                    }
                    else
                    {
                        check(
                            !acknowledged && a->maintenance_status().has_value(),
                            "unpublished replacement retains prior maintenance job"
                        );
                    }
                    ++scenarios;
                }
            }
        }
    }
    // All logical bands occupied, one spare, one open zone permitted. An
    // unrelated foreground remap must preempt speculative copying to get space.
    for (auto config : layouts)
    {
        native_rig rig(config);
        for (auto& media : rig.media)
        {
            media = std::make_shared<zoned_media_image>(media->data->identity, physical_geometry{512, 32, 28, 1, 4}, 4);
        }
        rig.restart();
        stripe_array a(rig.metadata.create(), rig.devices, 3, 1024);
        auto stripe = 1024 * config.data_members();
        for (std::uint32_t z = 0; z < 3; ++z)
        {
            a.append(z, byte_buffer(std::size_t{2} * stripe, static_cast<std::uint8_t>(241 + z)));
            a.manage(z, zone_op::close);
        }
        a.begin_maintenance(stripe_maintenance_kind::rebalance);
        a.step_maintenance(1024);
        // Force a physical pointer divergence on zone 1, whose band is 1.
        rig.devices[0]->write(32 * 512 + 2048, byte_buffer(512, 249));
        rig.devices[0]->flush();
        a.append(1, byte_buffer(stripe, 251));
        finish_native_maintenance(a);
        a.scrub();
        check(
            a.read(a.report_zones()[1].start + 2 * stripe / 512, stripe / 512) == byte_buffer(stripe, 251),
            "foreground remapping reclaims maintenance scratch at maximum band occupancy"
        );
    }
    std::cout << "  " << scenarios << " native maintenance-to-replacement enrollment fault scenarios\n";
}

void native_maintenance_faults()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        for (auto kind : {stripe_maintenance_kind::scrub, stripe_maintenance_kind::rebalance})
        {
            for (unsigned operation = 0; operation < 4; ++operation)
            {
                native_rig base(config);
                byte_buffer expected(2_KiB * config.data_members() + 512, 223);
                {
                    stripe_array a(base.metadata.create(), base.devices, 2, 1024);
                    a.append(0, expected);
                    a.manage(0, zone_op::finish);
                    a.append(1, byte_buffer(512, 227));
                    if (operation)
                    {
                        a.begin_maintenance(kind);
                    }
                    a.close(); // the data assertions below need the append durable
                }
                auto act = [&](stripe_array& a)
                {
                    if (!operation)
                    {
                        a.begin_maintenance(kind);
                    }
                    else if (operation == 1)
                    {
                        a.pause_maintenance(true);
                    }
                    else if (operation == 2)
                    {
                        a.cancel_maintenance();
                    }
                    else
                    {
                        while (a.maintenance_status())
                        {
                            a.step_maintenance(1024);
                        }
                    }
                };
                native_rig control(base);
                {
                    stripe_array a(checkpoint_store::assemble(control.metadata.devices), control.devices);
                    act(a);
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
                        {
                            stripe_array a(checkpoint_store::assemble(cut.metadata.devices), cut.devices);
                            cut.metadata.scheduler->plan = fault_plan{point, fault, 511};
                            try
                            {
                                act(a);
                                acknowledged = true;
                            }
                            catch (const power_cut_event&)
                            {
                            }
                            catch (const error& e)
                            {
                                check(e.code == errc::io, "expected native maintenance fault");
                            }
                        }
                        std::vector<std::set<std::uint32_t>> losses{{}};
                        for (std::uint32_t i = 0; i < config.members; ++i)
                        {
                            losses.push_back({i});
                            if (config.parity() == 2)
                            {
                                for (std::uint32_t j = i + 1; j < config.members; ++j)
                                {
                                    losses.push_back({i, j});
                                }
                            }
                        }
                        for (const auto& missing : losses)
                        {
                            cut.restart(missing);
                            stripe_array a(checkpoint_store::assemble(cut.metadata.devices), cut.devices);
                            check(
                                a.read(0, static_cast<std::uint32_t>(expected.size() / 512)) == expected,
                                "maintenance crash/member loss preserves acknowledged data"
                            );
                            check(
                                a.read(a.report_zones()[1].start, 1) == byte_buffer(512, 227),
                                "maintenance crash isolates another zone"
                            );
                            if (acknowledged)
                            {
                                if (!operation)
                                {
                                    check(a.maintenance_status().has_value(), "acknowledged job start persists");
                                }
                                else if (operation == 1)
                                {
                                    check(a.maintenance_status()->paused, "acknowledged pause persists");
                                }
                                else
                                {
                                    check(!a.maintenance_status(), "acknowledged cancellation/completion persists");
                                }
                            }
                            ++scenarios;
                        }
                        auto a = reopen_maintenance(cut);
                        if (auto job = a->maintenance_status(); job && job->paused)
                        {
                            a->pause_maintenance(false);
                        }
                        finish_native_maintenance(*a);
                        a->scrub();
                    }
                }
            }
        }
    }
    std::cout << "  " << scenarios << " native scrub/rebalance lifecycle crash/member-loss scenarios\n";
}
} // namespace tau::shora::test
