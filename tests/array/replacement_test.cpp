#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
void native_replacement_tests()
{
    for (auto config : layouts)
    {
        for (bool failed : {false, true})
        {
            native_rig source(config);
            auto stripe = config.data_members() * 1024;
            byte_buffer first(stripe * 3 + 512, 121);
            byte_buffer second(stripe + 512, 123);
            {
                stripe_array a(source.metadata.create(), source.devices, 2, 1024);
                a.append(0, first);
                a.manage(0, zone_op::finish);
                a.append(1, second);
                a.close();
            }
            native_replacement_rig rig(source);
            std::set<std::uint32_t> missing;
            if (failed)
            {
                for (const auto& [slot, replacement] : rig.replacements)
                {
                    (void)replacement;
                    missing.insert(slot);
                }
            }
            rig.base.restart(missing);
            {
                stripe_array a(checkpoint_store::assemble(rig.base.metadata.devices), rig.base.devices);
                a.begin_replacement(rig.replacements);
                check(!a.writable() && !a.redundancy_restored(), "native enrollment freezes only metadata handoff");
                while (!a.writable())
                {
                    check(!a.step_rebuild(1024), "metadata enrollment is not native rebuild completion");
                }
                check(
                    a.rebuild_status().has_value() && !a.redundancy_restored(),
                    "new metadata membership remains explicitly rebuilding"
                );
                for (unsigned step = 0; step < 3; ++step)
                {
                    check(!a.step_rebuild(1024), "native rebuild has bounded data-copy steps");
                    a.append(1, byte_buffer(512, static_cast<std::uint8_t>(131 + step)));
                    second.insert(second.end(), 512, static_cast<std::uint8_t>(131 + step));
                    auto reports = a.report_zones();
                    check(
                        a.read(reports[1].start, static_cast<std::uint32_t>(second.size() / 512)) == second,
                        "foreground I/O continues during another zone's rebuild"
                    );
                }
                a.pause_rebuild(true);
                auto before = rig.base.metadata.scheduler->events;
                check(
                    !a.step_rebuild(1024) && before == rig.base.metadata.scheduler->events,
                    "paused native rebuild issues no writes"
                );
            }
            rig.restart();
            {
                auto a = rig.open();
                check(
                    a->rebuild_status().has_value() && a->rebuild_status()->paused,
                    "native rebuild pause/progress survives restart"
                );
                a->pause_rebuild(false);
                finish_native_rebuild(*a);
                a->scrub();
                check(a->redundancy_restored(), "native rebuild restores complete redundancy");
            }
            std::vector<std::string> current;
            current.reserve(config.members);
            for (std::uint32_t slot = 0; slot < config.members; ++slot)
            {
                current.push_back(
                    rig.replacement_metadata.contains(slot) ? rig.replacement_metadata.at(slot)->identity
                                                            : rig.base.metadata.media[slot]->identity
                );
            }
            for (std::uint32_t i = 0; i < config.members; ++i)
            {
                for (std::uint32_t j = i; j < (config.parity() == 2 ? config.members : i + 1); ++j)
                {
                    rig.restart({current[i], current[j]});
                    auto a = rig.open();
                    auto reports = a->report_zones();
                    check(
                        a->read(0, static_cast<std::uint32_t>(first.size() / 512)) == first
                            && a->read(reports[1].start, static_cast<std::uint32_t>(second.size() / 512)) == second,
                        "completed native replacement survives advertised member losses including replicated tails"
                    );
                }
            }
        }
    }
}

void native_replacement_faults()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        native_rig source(config);
        auto stripe = config.data_members() * 1024;
        byte_buffer expected(stripe * 2 + 512, 151);
        {
            stripe_array a(source.metadata.create(), source.devices, 2, 1024);
            a.append(0, expected);
            a.manage(0, zone_op::finish);
            a.append(1, byte_buffer(512, 153));
            a.close();
        }
        native_replacement_rig enrolled(source);
        {
            stripe_array a(checkpoint_store::assemble(enrolled.base.metadata.devices), enrolled.base.devices);
            a.begin_replacement(enrolled.replacements);
        }
        auto begin_events = enrolled.base.metadata.scheduler->events;
        for (auto fault :
             {fault_kind::crash_before,
              fault_kind::crash_after,
              fault_kind::torn,
              fault_kind::dropped,
              fault_kind::io_error})
        {
            for (std::size_t point = 0; point <= begin_events; ++point)
            {
                native_replacement_rig cut(source);
                bool ack = false;
                {
                    stripe_array a(checkpoint_store::assemble(cut.base.metadata.devices), cut.base.devices);
                    cut.base.metadata.scheduler->plan = fault_plan{point, fault, 511};
                    try
                    {
                        a.begin_replacement(cut.replacements);
                        ack = true;
                    }
                    catch (const power_cut_event&)
                    {
                    }
                    catch (const error& e)
                    {
                        check(e.code == errc::io, "expected initial native intent I/O error");
                    }
                }
                cut.restart();
                auto a = cut.open(true);
                check(
                    a->read(0, static_cast<std::uint32_t>(expected.size() / 512)) == expected,
                    "first native intent cannot orphan old data or new destination"
                );
                if (ack)
                {
                    check(a->rebuild_status().has_value(), "acknowledged native intent persists");
                }
                if (!a->rebuild_status())
                {
                    a.reset();
                    a = std::make_unique<stripe_array>(
                        checkpoint_store::assemble(cut.base.metadata.devices),
                        cut.base.devices
                    );
                    a->begin_replacement(cut.replacements);
                }
                finish_native_rebuild(*a);
                a->scrub();
                ++scenarios;
            }
        }
        // Each stop in the annotated metadata handoff must expose either the
        // old membership or the new membership carrying its rebuild marker.
        native_replacement_rig handoff(enrolled);
        {
            auto a = handoff.open();
            while (!a->writable())
            {
                a->step_rebuild(1024);
            }
        }
        auto handoff_events = handoff.base.metadata.scheduler->events;
        for (std::size_t point = 0; point <= handoff_events; ++point)
        {
            native_replacement_rig cut(enrolled);
            {
                auto a = cut.open();
                cut.base.metadata.scheduler->plan = fault_plan{point, fault_kind::crash_after, 0};
                try
                {
                    while (!a->writable())
                    {
                        a->step_rebuild(1024);
                    }
                }
                catch (const power_cut_event&)
                {
                }
            }
            cut.restart();
            auto a = cut.open(true);
            check(
                a->rebuild_status().has_value() && !a->redundancy_restored(),
                "interrupted enrollment cannot claim completed data rebuild"
            );
            check(
                a->read(0, static_cast<std::uint32_t>(expected.size() / 512)) == expected,
                "annotated enrollment preserves acknowledged native data"
            );
            finish_native_rebuild(*a);
            a->scrub();
            ++scenarios;
        }
        auto copying = std::make_unique<native_replacement_rig>(handoff);
        // Exercise each independent data/tail/completion step. Durable physical
        // prefixes, not the journal's numeric cursor, determine safe resumption.
        for (unsigned phase = 0; phase < 16; ++phase)
        {
            native_replacement_rig control(*copying);
            bool finished;
            {
                auto a = control.open();
                finished = advance_native_rebuild(*a);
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
                    native_replacement_rig cut(*copying);
                    bool ack = false;
                    {
                        auto a = cut.open();
                        cut.base.metadata.scheduler->plan = fault_plan{point, fault, 511};
                        try
                        {
                            (void)advance_native_rebuild(*a);
                            ack = true;
                        }
                        catch (const power_cut_event&)
                        {
                        }
                        catch (const error& e)
                        {
                            check(e.code == errc::io, "expected injected native rebuild I/O error");
                        }
                        if (!ack)
                        {
                            rejects([&] { a->append(1, byte_buffer(512)); });
                        }
                    }
                    cut.restart();
                    {
                        auto a = cut.open(true);
                        auto zones = a->report_zones();
                        check(
                            a->read(0, static_cast<std::uint32_t>(expected.size() / 512)) == expected
                                && a->read(zones[1].start, 1) == byte_buffer(512, 153),
                            "native rebuild fault preserves independent acknowledged-data oracle"
                        );
                        if (a->rebuild_status())
                        {
                            finish_native_rebuild(*a);
                        }
                        check(a->redundancy_restored(), "resumed native rebuild completes");
                        a->scrub();
                    }
                    // Lose every original survivor: for these minimal-width
                    // layouts this stresses the newly rebuilt data and tails.
                    std::set<std::string> losses;
                    for (std::uint32_t i = config.members - config.parity(); i < config.members; ++i)
                    {
                        losses.insert(cut.base.metadata.media[i]->identity);
                    }
                    cut.restart(losses);
                    auto a = cut.open();
                    check(
                        a->read(0, static_cast<std::uint32_t>(expected.size() / 512)) == expected,
                        "resumed native replacement restores data failure budget"
                    );
                    ++scenarios;
                }
            }
            copying = std::make_unique<native_replacement_rig>(control);
            if (finished)
            {
                break;
            }
            check(phase < 15, "bounded native rebuild fixture must terminate");
        }
    }
    std::cout << "  " << scenarios << " interrupted native enrollment/data/tail rebuild scenarios\n";
}

void native_replacement_interference()
{
    for (auto config : layouts)
    {
        native_rig source(config);
        auto stripe = config.data_members() * 1024;
        {
            stripe_array a(source.metadata.create(), source.devices, 2, 1024);
            a.append(0, byte_buffer(stripe * 3 + 512, 161));
            a.close();
        }
        native_replacement_rig rig(source);
        {
            stripe_array a(checkpoint_store::assemble(rig.base.metadata.devices), rig.base.devices);
            a.begin_replacement(rig.replacements);
            while (!a.writable())
            {
                a.step_rebuild(1024);
            }
            a.step_rebuild(1024); // Destination has a durable partial prefix.
            a.manage(0, zone_op::reset);
            a.append(1, byte_buffer(static_cast<std::size_t>(stripe) * 2, 163)); // May reuse the former physical band.
            a.append(0, byte_buffer(512, 167));
            a.flush();
        }
        rig.restart();
        // The numeric cursor is an untrusted hint even when its journal frame
        // is valid; reassembly must verify actual bytes and current ownership.
        {
            auto store = checkpoint_store::assemble(rig.metadata);
            auto payload = store.payload();
            std::fill(payload.end() - 9, payload.end() - 1, 0xff);
            store.commit(payload);
        }
        rig.restart();
        {
            auto a = rig.open();
            finish_native_rebuild(*a);
            auto zones = a->report_zones();
            check(
                a->read(0, 2) ==
                        [&]
                        {
                            byte_buffer b(1024);
                            std::fill_n(b.begin(), 512, 167);
                            return b;
                        }()
                    && a->read(zones[1].start, stripe * 2 / 512)
                           == byte_buffer(static_cast<std::size_t>(stripe) * 2, 163),
                "rebuild revalidates generation/band ownership after foreground reset and reuse"
            );
            a->scrub();
        }
        // A corrupt durable copied prefix must be reconstructed, not trusted
        // because an earlier step reported success.
        native_replacement_rig damaged(source);
        {
            stripe_array a(checkpoint_store::assemble(damaged.base.metadata.devices), damaged.base.devices);
            a.begin_replacement(damaged.replacements);
            while (!a.writable())
            {
                a.step_rebuild(1024);
            }
            a.step_rebuild(1024);
        }
        damaged.replacement_data.at(0)->data->bytes[0] ^= 0x7f;
        damaged.restart();
        {
            auto a = damaged.open();
            finish_native_rebuild(*a);
            check(
                a->read(0, stripe * 3 / 512) == byte_buffer(static_cast<std::size_t>(stripe) * 3, 161),
                "corrupt replacement prefix is reset and rebuilt"
            );
            a->scrub();
        }
    }
}

void native_replacement_foreground_faults()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        native_rig source(config);
        auto stripe = config.data_members() * 1024;
        byte_buffer initial(stripe * 3 + 512, 173);
        byte_buffer appended(stripe + 512, 179);
        {
            stripe_array a(source.metadata.create(), source.devices, 2, 1024);
            a.append(0, initial);
            a.append(1, byte_buffer(512, 181));
            a.close();
        }
        native_replacement_rig base(source);
        {
            stripe_array a(checkpoint_store::assemble(base.base.metadata.devices), base.base.devices);
            a.begin_replacement(base.replacements);
            while (!a.writable())
            {
                a.step_rebuild(1024);
            }
            a.step_rebuild(1024);
        }
        for (unsigned op = 0; op < 3; ++op)
        {
            auto act = [&](stripe_array& a)
            {
                if (!op)
                {
                    // Flushed data survives (RFC 0023 10.2); reset and finish are durable on completion.
                    a.append(0, appended);
                    a.flush();
                }
                else
                {
                    a.manage(0, op == 1 ? zone_op::reset : zone_op::finish);
                }
            };
            native_replacement_rig control(base);
            {
                auto a = control.open();
                act(*a);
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
                    native_replacement_rig cut(base);
                    bool ack = false;
                    {
                        auto a = cut.open();
                        cut.base.metadata.scheduler->plan = fault_plan{point, fault, 511};
                        try
                        {
                            act(*a);
                            ack = true;
                        }
                        catch (const power_cut_event&)
                        {
                        }
                        catch (const error& e)
                        {
                            check(e.code == errc::io, "expected foreground-during-rebuild I/O error");
                        }
                    }
                    cut.restart();
                    byte_buffer recovered_bytes;
                    {
                        auto a = cut.open(true);
                        auto zones = a->report_zones();
                        auto old_value = initial;
                        auto new_value = op == 1 ? byte_buffer{} : initial;
                        if (!op)
                        {
                            new_value.insert(new_value.end(), appended.begin(), appended.end());
                        }
                        old_value.resize(static_cast<std::size_t>(zones[0].length * 512));
                        new_value.resize(old_value.size());
                        recovered_bytes = a->read(0, static_cast<std::uint32_t>(zones[0].length));
                        check(
                            recovered_bytes == old_value || recovered_bytes == new_value,
                            "foreground mutation during rebuild exposes atomic old/new bytes"
                        );
                        if (ack)
                        {
                            check(
                                recovered_bytes == new_value && (op != 2 || zones[0].state == zone_state::full),
                                "acknowledged foreground mutation survives interrupted rebuild"
                            );
                        }
                        check(
                            a->read(zones[1].start, 1) == byte_buffer(512, 181),
                            "rebuilding foreground failure isolates another zone"
                        );
                        if (a->rebuild_status())
                        {
                            finish_native_rebuild(*a);
                        }
                        a->scrub();
                    }
                    std::set<std::string> missing;
                    for (std::uint32_t i = config.members - config.parity(); i < config.members; ++i)
                    {
                        missing.insert(cut.base.metadata.media[i]->identity);
                    }
                    cut.restart(missing);
                    auto a = cut.open();
                    check(
                        a->read(0, static_cast<std::uint32_t>(recovered_bytes.size() / 512)) == recovered_bytes,
                        "foreground recovery followed by completed replacement restores member-loss tolerance"
                    );
                    ++scenarios;
                }
            }
        }
    }
    std::cout << "  " << scenarios << " foreground append/reset/finish faults during native rebuild\n";
}

void native_replacement_resources()
{
    for (auto config : layouts)
    {
        for (bool owned : {false, true})
        {
            native_rig source(config);
            auto stripe = config.data_members() * 1024;
            for (auto& media : source.media)
            {
                media =
                    std::make_shared<zoned_media_image>(media->data->identity, physical_geometry{512, 32, 28, 1, 4}, 4);
            }
            source.restart();
            {
                stripe_array a(source.metadata.create(), source.devices, 2, 1024);
                a.append(0, byte_buffer(stripe * 3 + 512, 191));
                a.manage(0, zone_op::close);
                a.append(1, byte_buffer(stripe + 512, 193));
                a.manage(1, zone_op::close);
                a.close();
            }
            native_replacement_rig rig(source);
            {
                stripe_array a(checkpoint_store::assemble(rig.base.metadata.devices), rig.base.devices);
                a.begin_replacement(rig.replacements);
                while (!a.writable())
                {
                    a.step_rebuild(1024);
                }
                a.step_rebuild(1024);
                // Model the open destination left by an interrupted foreground write
                // or spare-band remap. There is only one physical open-zone slot.
                auto target = rig.replacements.at(0).data;
                target->write(static_cast<std::uint64_t>(owned ? 1 : 3) * 32 * 512, byte_buffer(1024, 197));
                target->flush();
            }
            rig.restart();
            auto a = rig.open();
            finish_native_rebuild(*a);
            a->scrub();
            auto reports = a->report_zones();
            check(
                a->read(0, (stripe * 3 + 512) / 512) == byte_buffer(stripe * 3 + 512, 191)
                    && a->read(reports[1].start, (stripe + 512) / 512) == byte_buffer(stripe + 512, 193),
                "native rebuild releases interrupted open-zone resources before continuing"
            );
        }
    }
}

void native_replacement_scan_budget()
{
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            for (bool corrupt : {false, true})
            {
                const auto unit = sector * 2;
                const auto stripe = unit * config.data_members();
                native_rig source(config, sector);
                byte_buffer expected(stripe * 13 + sector);
                for (std::size_t i = 0; i < expected.size(); ++i)
                {
                    expected[i] = static_cast<std::uint8_t>((i * 17 + i / 251) % 256);
                }
                {
                    stripe_array a(source.metadata.create(), source.devices, 2, unit);
                    a.append(0, expected);
                    a.manage(0, zone_op::finish);
                }
                native_replacement_rig rig(source);
                {
                    stripe_array a(checkpoint_store::assemble(rig.base.metadata.devices), rig.base.devices);
                    a.begin_replacement(rig.replacements);
                    while (!a.writable())
                    {
                        a.step_rebuild(unit);
                    }
                }
                // An interrupted destination can already contain a long durable prefix.
                // Seed from the old physical member rather than from rebuild's decoder.
                for (const auto& [slot, replacement] : rig.replacements)
                {
                    byte_buffer prefix(
                        rig.base.media[slot]->data->bytes.begin(),
                        rig.base.media[slot]->data->bytes.begin() + static_cast<std::ptrdiff_t>(10) * unit
                    );
                    if (corrupt && slot == 0)
                    {
                        prefix[7 * unit + 31] ^= 0x71;
                    }
                    replacement.data->write(0, prefix);
                    replacement.data->flush();
                    replacement.data->manage_zone(0, zone_op::close);
                }
                auto counts = std::make_shared<native_io_counts>();
                auto a = counted_rebuild(rig, counts);
                std::size_t scan_steps = 0;
                std::size_t steps = 0;
                byte_buffer other;
                while (a->rebuild_status())
                {
                    *counts = {};
                    auto sequence = a->checkpoint_sequence();
                    a->step_rebuild(unit);
                    ++steps;
                    check(
                        counts->read + counts->written <= (static_cast<std::size_t>(config.members + 2)) * unit,
                        "rebuild data reads plus writes are bounded independently of zone length"
                    );
                    check(counts->largest <= unit, "rebuild data request obeys one-unit test quantum");
                    check(
                        counts->full_reports == 0,
                        "a rebuild quantum must not request a complete physical zone inventory"
                    );
                    check(
                        counts->commands <= config.parity(),
                        "rebuild cleanup/promotion has a bounded zone-command count"
                    );
                    if (counts->read && !counts->written && sequence == a->checkpoint_sequence())
                    {
                        ++scan_steps;
                    }
                    check(steps < 400, "incremental prefix/source/final verification terminates");
                    if (steps == 4 || steps == 19)
                    {
                        // Read-only scan progress must not be treated as durable proof.
                        a.reset();
                        if (corrupt && steps == 4)
                        {
                            rig.replacement_data.at(0)->data->bytes[0] ^= 0x37;
                        }
                        a = counted_rebuild(rig, counts);
                    }
                    if (steps == 6 || steps == 12)
                    {
                        a->append(1, byte_buffer(sector, 211));
                        a->flush(); // it must survive the reopen at step 19
                        other.insert(other.end(), sector, 211);
                    }
                }
                check(scan_steps >= 13, "long prefix and final verification yield to foreground work");
                check(
                    a->read(0, static_cast<std::uint32_t>(expected.size() / sector)) == expected,
                    "budgeted rebuild preserves independent data oracle"
                );
                check(
                    a->read(a->report_zones()[1].start, static_cast<std::uint32_t>(other.size() / sector)) == other,
                    "unrelated foreground writes survive incremental scan restarts"
                );
                a->scrub();
                a.reset();
                std::set<std::string> missing;
                for (std::uint32_t i = config.members - config.parity(); i < config.members; ++i)
                {
                    missing.insert(rig.base.metadata.media[i]->identity);
                }
                rig.restart(missing);
                a = rig.open();
                check(
                    a->read(0, static_cast<std::uint32_t>(expected.size() / sector)) == expected,
                    "budgeted rebuilding restores member-loss tolerance"
                );
            }
        }
    }
}

void native_replacement_scan_mutations()
{
    for (auto config : layouts)
    {
        for (unsigned operation = 0; operation < 5; ++operation)
        {
            auto stripe = config.data_members() * 1024;
            native_rig source(config);
            byte_buffer expected(static_cast<std::size_t>(stripe) * 10, 217);
            byte_buffer other;
            {
                stripe_array a(source.metadata.create(), source.devices, 2, 1024);
                a.append(0, expected);
                a.close();
            }
            native_replacement_rig rig(source);
            {
                stripe_array a(checkpoint_store::assemble(rig.base.metadata.devices), rig.base.devices);
                a.begin_replacement(rig.replacements);
                while (!a.writable())
                {
                    a.step_rebuild(1024);
                }
            }
            auto counts = std::make_shared<native_io_counts>();
            auto a = counted_rebuild(rig, counts);
            bool mutated = false;
            for (unsigned step = 0; a->rebuild_status(); ++step)
            {
                check(step < 400, "scan after foreground mutation terminates");
                *counts = {};
                auto sequence = a->checkpoint_sequence();
                a->step_rebuild(1024);
                if (!mutated && counts->written == 0 && counts->read == static_cast<std::size_t>(config.members) * 1024
                    && sequence == a->checkpoint_sequence())
                {
                    // The strict all-member verification has begun but not finished.
                    // Exercise both data-map invalidation and tail-only mutation.
                    check(
                        a->rebuild_status() && !a->rebuild_status()->done[0],
                        "zone remains unpromoted during incremental verification"
                    );
                    if (operation < 2)
                    {
                        byte_buffer added(operation == 0 ? 512 : stripe, 223);
                        a->append(0, added);
                        expected.insert(expected.end(), added.begin(), added.end());
                    }
                    else if (operation == 2)
                    {
                        a->manage(0, zone_op::reset);
                        other = byte_buffer(static_cast<std::size_t>(stripe) * 2, 227);
                        a->append(1, other);
                        expected = byte_buffer(stripe + 512, 229);
                        a->append(0, expected);
                    }
                    else if (operation == 3)
                    {
                        a->manage(0, zone_op::finish);
                    }
                    else
                    {
                        a.reset();
                        a = counted_rebuild(rig, counts);
                    }
                    mutated = true;
                }
            }
            check(mutated, "fixture interleaves a foreground mutation inside final verification");
            check(
                a->read(0, static_cast<std::uint32_t>(expected.size() / 512)) == expected,
                "scan tracks current generation, band, sealed stripes and tail"
            );
            if (!other.empty())
            {
                check(
                    a->read(a->report_zones()[1].start, static_cast<std::uint32_t>(other.size() / 512)) == other,
                    "scan never resets a reassigned band"
                );
            }
            a->scrub();
        }
    }
}
} // namespace tau::shora::test
