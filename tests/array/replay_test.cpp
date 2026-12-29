// Journaled zone deltas and replay (RFC 0023 S1-7c, S1-7d, S1-7e): per-request transactions, tails at
// checkpoints only, block-map deltas, J4 recovery checkpoints, J8, proof of loss, and the F4, F7
// (pre-switch), F10 (tail part) and F5 (context part) fault matrices.
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
namespace
{
std::vector<byte_buffer> metadata_images(const native_rig& rig)
{
    std::vector<byte_buffer> images;
    images.reserve(rig.metadata.media.size());
    for (const auto& m : rig.metadata.media)
    {
        images.push_back(m->bytes);
    }
    return images;
}

std::uint64_t store_sequence(native_rig& rig)
{
    rig.restart();
    return checkpoint_store::assemble(rig.metadata.devices, false).sequence();
}

byte_buffer zone_bytes(const stripe_array& array, std::uint32_t zone)
{
    const auto report = array.report_zones()[zone];
    return array.read(report.start, static_cast<std::uint32_t>(report.wp - report.start));
}

byte_buffer joined(byte_buffer a, const byte_buffer& b)
{
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

// A writable assembly; a cut may have left members at different checkpoints, which a repair
// publication reconciles first.
std::unique_ptr<stripe_array> open_repaired(native_rig& rig)
{
    rig.restart();
    auto store = checkpoint_store::assemble(rig.metadata.devices);
    if (!store.healthy())
    {
        store.begin_repair();
        complete_maintenance(store);
    }
    return std::make_unique<stripe_array>(std::move(store), rig.devices);
}

std::unique_ptr<stripe_array> open_read_only(native_rig& rig)
{
    return std::make_unique<stripe_array>(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
}

// The tail slot region of every metadata member (RFC 0004): `zones` physical zones, two slots each,
// for a 4 KiB stripe unit.
std::vector<byte_buffer> tail_slots(const native_rig& rig, std::uint32_t zones = 4)
{
    const auto record = (4096 * rig.metadata.config.data_members() + 512 + 4095) / 4096 * 4096;
    const auto begin = static_cast<std::ptrdiff_t>(checkpoint_store::media_size);
    const auto end = begin + static_cast<std::ptrdiff_t>(2 * zones * record);
    std::vector<byte_buffer> slots;
    slots.reserve(rig.metadata.media.size());
    for (const auto& m : rig.metadata.media)
    {
        slots.emplace_back(m->bytes.begin() + begin, m->bytes.begin() + end);
    }
    return slots;
}

// Flips one byte of `zone`'s tail record of `version` on metadata member `member`.
void corrupt_tail_slot(native_rig& rig, std::uint32_t member, std::uint32_t zone, std::uint64_t version)
{
    const std::uint64_t record = (4096ULL * rig.metadata.config.data_members() + 512 + 4095) / 4096 * 4096;
    rig.metadata.media[member]->bytes[checkpoint_store::media_size + ((2ULL * zone) + (version % 2)) * record + 100] ^=
        1;
}

std::vector<std::set<std::uint32_t>> single_losses(const raid_config& config)
{
    std::vector<std::set<std::uint32_t>> losses{{}};
    for (std::uint32_t i = 0; i < config.members; ++i)
    {
        losses.push_back({i});
    }
    return losses;
}

constexpr std::array<fault_kind, 5> faults{
    fault_kind::crash_before,
    fault_kind::crash_after,
    fault_kind::torn,
    fault_kind::dropped,
    fault_kind::io_error
};

// Runs `act` with a fault at every event from `first` on; `event_count` is the control run's total.
template <class Act, class Verify>
void cut_every_event(
    const native_rig& base,
    std::size_t first,
    std::size_t event_count,
    Act&& act,
    Verify&& verify,
    std::size_t& scenarios
)
{
    for (auto fault : faults)
    {
        for (auto point = first; point < event_count; ++point)
        {
            native_rig cut(base);
            cut.metadata.scheduler->plan = fault_plan{point, fault, 511};
            try
            {
                act(cut);
            }
            catch (const power_cut_event&)
            {
            }
            catch (const error& e)
            {
                check(e.code == errc::io, "expected an injected I/O error");
            }
            verify(cut);
            ++scenarios;
        }
    }
}
} // namespace

void native_journal_tests()
{
    // Acceptance (RFC 0023 11, S1-7c, S1-7d): a 4 KiB RAID5x4 write costs at most 4 data flushes and
    // 2 FUA writes, and no checkpoint. A tail-only write is one transaction and writes no tail slot.
    {
        native_rig rig({raid_layout::raid5, 4}, 4096);
        auto data = std::make_shared<native_io_counts>();
        auto meta = std::make_shared<metadata_counts>();
        for (std::size_t i = 0; i < rig.devices.size(); ++i)
        {
            rig.devices[i] = std::make_shared<counted_zoned_device>(rig.devices[i], data);
            rig.metadata.devices[i] = std::make_shared<counted_metadata>(rig.metadata.devices[i], meta);
        }
        stripe_array array(rig.metadata.create(), rig.devices, 2, 4096);
        array.append(0, byte_buffer(12_KiB, 5)); // allocates the band and seals one stripe
        array.flush();
        const auto layout = array.journal_layout();
        // Each write and its FLUSH (S1-8a: the write alone issues nothing).
        auto expect = [&](std::size_t bytes, std::size_t data_flushes, const char* message)
        {
            *data = {};
            *meta = {};
            const auto commits = array.checkpoint_sequence();
            array.append(0, byte_buffer(bytes, 7));
            array.flush();
            check(
                data->data_flushes == data_flushes && meta->flushes == 0 && meta->writes == 0 && meta->fua == 2
                    && array.checkpoint_sequence() == commits + 1 && array.journal_layout().epoch == layout.epoch,
                message
            );
        };
        expect(4_KiB, 0, "a tail-only 4 KiB write is one transaction of two FUA writes and no slot write");
        expect(8_KiB, 4, "a stripe-completing write is one data flush per member and two FUA writes");
        expect(16_KiB, 4, "sealing with a new tail writes no tail slot either");
        native_rig crashed(rig);
        stripe_array recovered(checkpoint_store::assemble(crashed.metadata.devices, false), crashed.devices);
        check(
            zone_bytes(recovered, 0)
                == joined(
                    joined(joined(byte_buffer(12_KiB, 5), byte_buffer(4_KiB, 7)), byte_buffer(8_KiB, 7)),
                    byte_buffer(16_KiB, 7)
                ),
            "journaled writes replay from the rings"
        );
    }
    for (auto config : layouts)
    {
        native_rig rig(config);
        const auto stripe = 1024 * config.data_members();
        byte_buffer a(2 * stripe + 512, 21);
        byte_buffer b(stripe + 1024, 23);
        {
            stripe_array array(rig.metadata.create(), rig.devices, 2, 1024);
            array.append(0, a);
            array.append(1, b);
            array.manage(1, zone_op::finish);
            array.append(0, byte_buffer(512, 25));
            array.manage(0, zone_op::reset);
            array.append(0, a);
            array.flush();
        }
        const auto before = store_sequence(rig);
        // J8: replay writes nothing, and a read-only assembly keeps the replayed state in RAM.
        auto images = metadata_images(rig);
        {
            stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
            const auto full = array.report_zones()[1];
            check(
                zone_bytes(array, 0) == a && array.read(full.start, static_cast<std::uint32_t>(b.size() / 512)) == b
                    && full.state == zone_state::full && !array.writable(),
                "read-only assembly replays appends, finish and reset"
            );
        }
        check(metadata_images(rig) == images, "read-only replay writes nothing");
        // J4: a writable assembly starts a new epoch at once, with LSNs that are never reused.
        std::uint64_t next_lsn = 0;
        {
            rig.restart();
            stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
            const auto layout = array.journal_layout();
            next_lsn = layout.next_lsn;
            check(
                layout.epoch == before + 1 && next_lsn > 3 && zone_bytes(array, 0) == a, // finish, reset, FLUSH
                "a writable assembly writes one recovery checkpoint before anything else"
            );
            array.append(0, byte_buffer(512, 27));
            array.scrub();
        }
        check(store_sequence(rig) == before + 1, "journaled requests write no checkpoint");
        for (int round = 0; round < 2; ++round)
        {
            rig.restart();
            stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
            check(
                zone_bytes(array, 0) == joined(a, byte_buffer(512, 27)) && array.journal_layout().next_lsn >= next_lsn,
                "repeated recovery keeps every committed transaction"
            );
            next_lsn = array.journal_layout().next_lsn;
        }
    }
    {
        // One stripe of 128 KiB per zone: a tail up to 124 KiB cannot fit a 64 KiB group.
        native_rig rig({raid_layout::raid5, 3}, 4096);
        array_options small;
        small.group_max_bytes = 64_KiB;
        bool refused = false;
        try
        {
            stripe_array array(rig.metadata.create(), rig.devices, 2, 64_KiB, false, small);
        }
        catch (const error& e)
        {
            refused = e.code == errc::invalid;
        }
        check(refused, "creation refuses a geometry whose largest zone delta exceeds a group");
    }
    // Proof of loss: every copy of the first transaction is gone, but a later group proves that it was
    // durable. Assembly refuses; accept_journal_loss assembles the state before the gap, read-only.
    {
        native_rig rig({raid_layout::raid5, 3});
        std::uint64_t region = 0;
        {
            stripe_array array(rig.metadata.create(), rig.devices, 2, 1024);
            region = array.journal_layout().region_offset;
            for (int i = 0; i < 3; ++i)
            {
                array.append(0, byte_buffer(512, static_cast<std::uint8_t>(31 + i)));
                array.flush();
            }
        }
        // LSN 1 is the first group on slots 1 and 2, LSN 2 on slot 0; LSN 2 survives on slot 2.
        for (auto& m : rig.metadata.media)
        {
            std::fill_n(m->bytes.begin() + static_cast<std::ptrdiff_t>(checkpoint_store::media_size + region), 4096, 0);
        }
        rig.restart();
        bool refused = false;
        try
        {
            stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        }
        catch (const error& e)
        {
            refused = e.code == errc::corrupt;
        }
        check(refused, "a proven journal loss refuses assembly");
        // With valid replacement members at hand, nothing may write: neither requests nor the
        // maintenance publications of a replacement and its rebuild.
        native_replacement_rig replacing(rig);
        const auto images = metadata_images(replacing.base);
        {
            array_options force;
            force.accept_journal_loss = true;
            stripe_array array(
                checkpoint_store::assemble(replacing.base.metadata.devices),
                replacing.base.devices,
                force
            );
            check(
                array.journal_loss() && !array.writable()
                    && array.report_zones()[0].wp == array.report_zones()[0].start,
                "accept_journal_loss assembles the state before the gap, read-only"
            );
            rejects([&] { array.append(0, byte_buffer(512)); });
            auto read_only = [](auto&& call)
            {
                try
                {
                    call();
                }
                catch (const error& e)
                {
                    return e.code == errc::read_only;
                }
                return false;
            };
            check(
                read_only([&] { array.begin_replacement(replacing.replacements); })
                    && read_only([&] { (void)array.step_rebuild(1024); }),
                "a journal-loss assembly refuses replacement and rebuild"
            );
        }
        check(metadata_images(replacing.base) == images, "a journal-loss assembly writes nothing");
    }
    // Only the second transaction is lost: an assembly that accepts the loss holds the first one's
    // tail, and its scrub rebuilds that tail from the groups before the gap.
    {
        native_rig rig({raid_layout::raid5, 3});
        std::uint64_t region = 0;
        {
            stripe_array array(rig.metadata.create(), rig.devices, 2, 1024);
            region = array.journal_layout().region_offset;
            for (int i = 0; i < 3; ++i)
            {
                array.append(0, byte_buffer(512, static_cast<std::uint8_t>(41 + i)));
                array.flush();
            }
        }
        // LSN 2 is the first group on slot 0 and the second on slot 2; LSN 3 proves it durable.
        for (auto [member, offset] : {std::pair{0U, 0ULL}, std::pair{2U, 4096ULL}})
        {
            auto& bytes = rig.metadata.media[member]->bytes;
            std::fill_n(
                bytes.begin() + static_cast<std::ptrdiff_t>(checkpoint_store::media_size + region + offset),
                4096,
                0
            );
        }
        rig.restart();
        rejects([&] { stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices); });
        array_options force;
        force.accept_journal_loss = true;
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices, force);
        check(
            array.journal_loss() && zone_bytes(array, 0) == byte_buffer(512, 41),
            "accept_journal_loss keeps the tail before the gap"
        );
        const auto report = array.scrub_media();
        check(
            !report.complete && report.unrepairable == 2 && report.findings.front().object == 2,
            "scrub reports the accepted journal gap"
        );
    }
}

// F4: checkpoint and recovery-checkpoint cuts, the first transaction of an epoch torn on some
// replicas, and repeated recovery (J4, J8).
void native_journal_checkpoint_faults()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        native_rig base(config);
        const auto stripe = 1024 * config.data_members();
        const byte_buffer a(2 * stripe + 512, 51);
        const byte_buffer b(stripe + 1024, 53);
        {
            stripe_array array(base.metadata.create(), base.devices, 2, 1024);
            array.append(0, a);
            array.append(1, b);
            array.flush();
        }
        auto open = [](native_rig& rig, bool writable = true)
        {
            return std::make_unique<stripe_array>(
                checkpoint_store::assemble(rig.metadata.devices, writable),
                rig.devices
            );
        };
        auto holds = [&](const stripe_array& array, const byte_buffer& zone0)
        { return zone_bytes(array, 0) == zone0 && zone_bytes(array, 1) == b; };
        // Recovery-checkpoint cuts: whichever part of it is durable, every later assembly replays the
        // same state, and the next writable one completes it.
        std::size_t events = 0;
        {
            native_rig control(base);
            (void)open(control);
            events = control.metadata.scheduler->events;
        }
        cut_every_event(
            base,
            0,
            events,
            [&](native_rig& cut) { (void)open(cut); },
            [&](native_rig& cut)
            {
                cut.restart();
                check(holds(*open(cut, false), a), "a cut recovery checkpoint keeps the journaled state");
                for (int round = 0; round < 2; ++round)
                {
                    auto array = open_repaired(cut);
                    check(array->writable() && holds(*array, a), "recovery repeats after a cut recovery checkpoint");
                }
            },
            scenarios
        );
        // Checkpoint cuts: an administrative checkpoint after journaled requests.
        native_rig reopened(base);
        (void)open(reopened);
        std::size_t first = 0;
        {
            native_rig control(reopened);
            auto array = open(control);
            first = control.metadata.scheduler->events;
            array->grow_pool(1);
            events = control.metadata.scheduler->events;
        }
        for (auto fault : faults)
        {
            for (auto point = first; point < events; ++point)
            {
                native_rig cut(reopened);
                {
                    auto array = open(cut);
                    cut.metadata.scheduler->plan = fault_plan{point, fault, 511};
                    try
                    {
                        array->grow_pool(1);
                    }
                    catch (const power_cut_event&)
                    {
                    }
                    catch (const error& e)
                    {
                        check(e.code == errc::io, "expected an injected checkpoint I/O error");
                    }
                }
                auto array = open_repaired(cut);
                check(holds(*array, a), "a cut checkpoint keeps every journaled request");
                ++scenarios;
            }
        }
        // The first transaction of an epoch, cut at each of its writes: torn on one replica and
        // complete on another, its outcome is the same on every assembly, and the next epoch's
        // transactions follow it.
        const byte_buffer c(stripe, 55);
        const byte_buffer d(512, 57);
        {
            native_rig control(reopened);
            auto array = open(control);
            first = control.metadata.scheduler->events;
            array->append(0, c);
            array->flush();
            events = control.metadata.scheduler->events;
        }
        for (auto fault : faults)
        {
            for (auto point = first; point < events; ++point)
            {
                for (auto policy : {power_cut_policy::drop_all, power_cut_policy::persist_all})
                {
                    native_rig live(reopened);
                    auto array = open(live);
                    live.metadata.scheduler->plan = fault_plan{point, fault, 511};
                    try
                    {
                        array->append(0, c);
                        array->flush();
                    }
                    catch (const power_cut_event&)
                    {
                    }
                    catch (const error& e)
                    {
                        check(e.code == errc::io, "expected an injected journal I/O error");
                    }
                    native_rig cut = live.fork(policy, point);
                    array.reset();
                    for (const auto& missing : single_losses(config))
                    {
                        cut.restart(missing);
                        const auto zone0 = zone_bytes(*open(cut, false), 0);
                        check(zone0 == a || zone0 == joined(a, c), "a cut transaction is all or nothing");
                    }
                    byte_buffer state;
                    {
                        auto writer = open_repaired(cut);
                        state = zone_bytes(*writer, 0);
                        check(state == a || state == joined(a, c), "the writable assembly picks one outcome");
                        writer->append(0, d);
                        writer->flush();
                    }
                    for (const auto& missing : single_losses(config))
                    {
                        cut.restart(missing);
                        check(
                            holds(*open(cut, false), joined(state, d)),
                            "the next epoch never mixes with the torn one"
                        );
                    }
                    ++scenarios;
                }
            }
        }
    }
    std::cout << "  " << scenarios << " checkpoint, recovery-checkpoint and torn-epoch scenarios\n";
}

// Two tail writes in one epoch: the second is an append patch on the first's journaled tail, and
// neither writes a tail slot (S1-7d). Cut at every event of the second: read-only scrub checks
// the recovered replicas, the writable recovery checkpoint writes the tail to its slot (T2), and every later
// assembly, with or without a member, holds it.
void native_journal_tail_faults()
{
    std::size_t scenarios = 0;
    for (auto config : {raid_config{raid_layout::raid5, 3}, raid_config{raid_layout::mirror, 2}})
    {
        native_rig base(config);
        {
            stripe_array array(base.metadata.create(), base.devices, 2, 4096);
        }
        const byte_buffer x(512, 71);
        const byte_buffer y(512, 73);
        const byte_buffer z(512, 75);
        // The two transactions each occupy one block per replica. Compare
        // the actual post-cut images against a fault-free execution.
        const auto rings = [](const native_rig& rig, const stripe_array& a)
        {
            std::vector<byte_buffer> result;
            const auto offset = checkpoint_store::media_size + a.journal_layout().region_offset;
            for (const auto& member : rig.metadata.media)
            {
                const auto bytes = std::span(member->bytes).subspan(offset, 2 * journal_format::block_bytes);
                result.emplace_back(bytes.begin(), bytes.end());
            }
            return result;
        };
        std::vector<byte_buffer> before;
        std::vector<byte_buffer> after;
        std::size_t first = 0;
        std::size_t last = 0;
        {
            native_rig control(base);
            auto array = open_repaired(control);
            array->append(0, x);
            array->flush();
            first = control.metadata.scheduler->events;
            before = rings(control, *array);
            array->append(0, y);
            array->flush();
            last = control.metadata.scheduler->events;
            after = rings(control, *array);
        }
        check(last > first, "the second append writes");
        for (auto fault : faults)
        {
            for (auto point = first; point < last; ++point)
            {
                for (auto policy : {power_cut_policy::drop_all, power_cut_policy::persist_all})
                {
                    native_rig live(base);
                    auto array = open_repaired(live);
                    array->append(0, x);
                    array->flush();
                    live.metadata.scheduler->plan = fault_plan{point, fault, 511};
                    try
                    {
                        array->append(0, y);
                        array->flush();
                    }
                    catch (const power_cut_event&)
                    {
                    }
                    catch (const error& e)
                    {
                        check(e.code == errc::io, "expected an injected tail or journal I/O error");
                    }
                    native_rig cut = live.fork(policy, point);
                    array.reset();
                    cut.restart();
                    {
                        stripe_array ro(checkpoint_store::assemble(cut.metadata.devices, false), cut.devices);
                        const auto zone0 = zone_bytes(ro, 0);
                        check(zone0 == x || zone0 == joined(x, y), "a cut second append is all or nothing");
                        const auto report = ro.scrub_media();
                        const auto actual = rings(cut, ro);
                        const bool committed = zone0 != x;
                        std::size_t damaged = 0;
                        for (unsigned m = 0; m < config.members; ++m)
                        {
                            if (actual[m] != (committed ? after : before)[m])
                            {
                                ++damaged;
                                check(
                                    std::ranges::any_of(
                                        report.findings,
                                        [&](const auto& f)
                                        {
                                            return f.kind == damage_kind::journal_copy && f.member == m
                                                   && f.object == ro.journal_layout().next_lsn + 1
                                                   && f.repairable == committed;
                                        }
                                    ),
                                    "missing or torn second replica"
                                );
                            }
                        }
                        check(
                            report.errors == damaged && report.interrupted == damaged && report.clean(),
                            "replayed prefix and uncertain journal suffix"
                        );
                    }
                    byte_buffer state;
                    for (int round = 0; round < 2; ++round)
                    {
                        auto writer = open_repaired(cut);
                        if (round == 0)
                        {
                            state = zone_bytes(*writer, 0);
                            check(state == x || state == joined(x, y), "the writable assembly picks one outcome");
                        }
                        check(zone_bytes(*writer, 0) == state, "repeated recovery keeps the tail");
                        writer->scrub();
                    }
                    for (const auto& missing : single_losses(config))
                    {
                        cut.restart(missing);
                        check(
                            zone_bytes(*open_read_only(cut), 0) == state,
                            "the recovery checkpoint's tail slot holds the replayed tail on every member"
                        );
                    }
                    {
                        auto writer = open_repaired(cut);
                        writer->append(0, z);
                        writer->flush();
                        state = joined(state, z);
                    }
                    cut.restart();
                    check(zone_bytes(*open_read_only(cut), 0) == state, "writes continue after the rewrite");
                    ++scenarios;
                }
            }
        }
    }
    std::cout << "  " << scenarios << " second-tail-write cut scenarios\n";
}

// F7: replacement and repair of a member before any writable checkpoint, with journaled flushed
// data, and writes and flushes during the rebuild (J5a-c): every flushed write survives.
void native_journal_membership_faults()
{
    for (auto config : layouts)
    {
        const auto stripe = 1024 * config.data_members();
        const byte_buffer a(stripe + 512, 61);
        const byte_buffer b(512, 63);
        // Crash, then member loss, then replacement before any writable checkpoint.
        native_rig source(config);
        {
            stripe_array array(source.metadata.create(), source.devices, 2, 1024);
            array.append(0, a);
            array.append(1, b);
            array.flush();
        }
        native_replacement_rig rig(source);
        std::set<std::uint32_t> missing;
        for (const auto& [slot, replacement] : rig.replacements)
        {
            (void)replacement;
            missing.insert(slot);
        }
        rig.base.restart(missing);
        byte_buffer c(512, 65);
        {
            stripe_array array(checkpoint_store::assemble(rig.base.metadata.devices), rig.base.devices);
            check(
                !array.writable() && zone_bytes(array, 0) == a && zone_bytes(array, 1) == b,
                "a degraded assembly replays the journal into RAM"
            );
            array.begin_replacement(rig.replacements);
            while (!array.writable())
            {
                check(!array.step_rebuild(1024), "enrollment is not rebuild completion");
            }
            check(
                zone_bytes(array, 0) == a && zone_bytes(array, 1) == b,
                "replay after the maintenance publication keeps the journaled data (J5c)"
            );
            array.append(1, c);
            array.flush();
            check(!array.step_rebuild(1024), "the rebuild continues after a foreground write");
            array.append(1, byte_buffer(512, 67)); // never flushed: lost with the crash below (D8: kept)
        }
        // A crash during the rebuild: the foreground write was journaled under the new roster.
        rig.restart();
        {
            auto array = rig.open();
            const auto expected = per_request_durability ? joined(joined(b, c), byte_buffer(512, 67)) : joined(b, c);
            check(zone_bytes(*array, 1) == expected, "flushed requests during a rebuild survive a crash");
            finish_native_rebuild(*array);
            array->scrub();
        }
        // begin_repair of a stale member: its certificate banks and its journal ring miss a checkpoint
        // and the journaled groups after it (the store does not repair index arenas).
        native_rig stale(config);
        std::shared_ptr<media_image> snapshot;
        stripe_journal_layout ring;
        {
            stripe_array array(stale.metadata.create(), stale.devices, 2, 1024);
            array.append(0, a);
            array.flush();
            snapshot = std::make_shared<media_image>(*stale.metadata.media[0]);
            array.create_volume("v", 1);
            array.append(1, b);
            array.flush();
            ring = array.journal_layout();
        }
        auto& member = stale.metadata.media[0]->bytes;
        std::copy_n(snapshot->bytes.begin(), checkpoint_store::media_size, member.begin());
        const auto at = static_cast<std::ptrdiff_t>(checkpoint_store::media_size + ring.region_offset);
        std::copy_n(snapshot->bytes.begin() + at, ring.region_bytes, member.begin() + at);
        stale.restart();
        auto store = checkpoint_store::assemble(stale.metadata.devices);
        check(!store.healthy(), "the stale member is detected");
        store.begin_repair();
        complete_maintenance(store);
        {
            stripe_array array(std::move(store), stale.devices);
            check(
                array.writable() && zone_bytes(array, 0) == a && zone_bytes(array, 1) == b,
                "assembly after a repair publication replays the journal and checkpoints (J5b, J5c)"
            );
            array.append(1, c);
            array.scrub();
        }
        stale.restart(std::set<std::uint32_t>{1});
        stripe_array array(checkpoint_store::assemble(stale.metadata.devices), stale.devices);
        check(zone_bytes(array, 1) == joined(b, c), "the repaired member carries the next epoch");
    }
}

// Scrub and rebuild with tails changed since the last checkpoint (4.7.4, N2): an append patch on a
// referenced record, a sealed stripe that replaces the tail, and a new tail after a reset. Scrub checks
// the referenced slots plus the committed patches; rebuild checkpoints a changed tail and copies the
// referenced record, never the RAM tail, to its targets.
void native_journal_dirty_tails()
{
    for (auto config : layouts)
    {
        native_rig rig(config);
        // A 4 KiB unit keeps every tail below one stripe, so append patches stack on the record.
        const auto stripe = 4096 * config.data_members();
        const byte_buffer a(512, 81);
        const byte_buffer b(1024, 83);
        const byte_buffer c(stripe + 512, 85);
        const byte_buffer d(512, 87);
        std::vector<byte_buffer> expected;
        {
            stripe_array array(rig.metadata.create(), rig.devices, 3, 4096);
            for (std::uint32_t zone = 0; zone < 3; ++zone)
            {
                array.append(zone, a);
                array.manage(zone, zone_op::close);
            }
            array.checkpoint(); // every tail is referenced at version 1
            const auto clean = tail_slots(rig);
            array.append(0, b); // two append patches with a state-only delta between them
            array.manage(0, zone_op::close);
            array.append(0, d);
            array.manage(0, zone_op::close);
            array.append(1, c);
            array.manage(1, zone_op::close);
            array.manage(2, zone_op::reset);
            array.append(2, d);
            array.manage(2, zone_op::close);
            check(tail_slots(rig) == clean, "journaled tail changes write no tail slot");
            array.scrub();
            expected = {joined(joined(a, b), d), joined(a, c), d};
        }
        auto holds = [&](const stripe_array& array)
        {
            const auto zones = array.report_zones();
            for (std::uint32_t zone = 0; zone < 3; ++zone)
            {
                // Zone 2 is finished below: its write pointer moves to the end, its data stays.
                const auto blocks = static_cast<std::uint32_t>(expected[zone].size() / 512);
                if (zones[zone].wp < zones[zone].start + blocks
                    || array.read(zones[zone].start, blocks) != expected[zone])
                {
                    return false;
                }
            }
            return true;
        };
        {
            native_rig crashed(rig);
            auto ro = open_read_only(crashed);
            check(holds(*ro), "a read-only assembly applies patches to the referenced records");
            ro->scrub();
        }
        // A damaged referenced record fails scrub even where RAM no longer needs it: zone 2 was reset,
        // so replay never reads its old record.
        for (std::uint32_t zone : {0U, 2U})
        {
            native_rig broken(rig);
            corrupt_tail_slot(broken, 0, zone, 1);
            auto ro = open_read_only(broken);
            check(holds(*ro), "other replicas of a damaged referenced record serve reads");
            rejects([&] { ro->scrub(); });
        }
        // repair_zone retires the reference of a tail that a journaled reset emptied: its old record
        // no longer fails scrub.
        {
            native_rig live(rig);
            auto array = open_repaired(live); // the recovery checkpoint references zone 2's tail at 2
            array->manage(2, zone_op::reset); // no band: journaled, not checkpointed
            corrupt_tail_slot(live, 0, 2, 2);
            rejects([&] { array->scrub(); });
            array->repair_zone(2);
            array->scrub();
        }
        // Rebuild: zone 0 changes after enrollment and is checkpointed at its completion; zone 1's
        // record is copied to the targets from the referenced version.
        native_replacement_rig replacing(rig);
        {
            auto array = std::make_unique<stripe_array>(
                checkpoint_store::assemble(replacing.base.metadata.devices),
                replacing.base.devices
            );
            check(holds(*array), "the writable assembly replays the dirty tails");
            array->manage(2, zone_op::finish); // rebuild reserves an active zone
            array->begin_replacement(replacing.replacements);
            while (!array->writable())
            {
                check(!array->step_rebuild(4096), "enrollment is not rebuild completion");
            }
            array->append(0, d);
            array->manage(0, zone_op::close);
            expected[0] = joined(expected[0], d);
            for (unsigned step = 0; step < 1000 && !array->step_rebuild(4096); ++step)
            {
            }
            check(array->redundancy_restored(), "the rebuild completes");
            check(holds(*array), "rebuild keeps tails that changed during it");
            array->scrub();
        }
        std::set<std::string> sources;
        for (std::uint32_t slot = config.parity(); slot < config.members && sources.size() < config.parity(); ++slot)
        {
            sources.insert("disk-" + std::to_string(slot));
        }
        replacing.restart(sources);
        check(holds(*replacing.open()), "rebuilt targets hold the referenced tail records");
    }
}

// F10, tail part (finding 3): append patches on a referenced record and a new tail after a reset (T1
// keeps the version) reach their slots at the next checkpoint. Cut at every event of an administrative
// checkpoint, of the J4 recovery checkpoint after a crash, and of the J5c step of a replacement: the
// slots the durable checkpoint references are never written, and every assembly holds the committed
// tails.
void native_tail_checkpoint_faults()
{
    std::size_t scenarios = 0;
    for (auto config : {raid_config{raid_layout::raid5, 3}, raid_config{raid_layout::mirror, 2}})
    {
        native_rig base(config);
        const byte_buffer x(512, 91);
        const byte_buffer y(1024, 93);
        const byte_buffer y2(512, 94);
        const byte_buffer z(512, 95);
        {
            // A 4 KiB unit keeps every tail below one stripe, so append patches stack on the record.
            stripe_array array(base.metadata.create(), base.devices, 2, 4096);
            for (std::uint32_t zone = 0; zone < 2; ++zone)
            {
                array.append(zone, x);
                array.manage(zone, zone_op::close);
            }
            array.checkpoint(); // version 1 in slot 1 of both zones
        }
        base.restart();
        { // the recovery checkpoint, so that each scenario's open below writes nothing to the slots
            auto array = open_repaired(base);
        }
        // Two append patches with a state-only delta between them, then a reset and a new tail, each
        // its own transaction (S1-8a: a FLUSH commits them).
        auto change = [&](stripe_array& array)
        {
            array.append(0, y);
            array.flush();
            array.manage(0, zone_op::close);
            array.flush();
            array.append(0, y2);
            array.flush();
            array.manage(1, zone_op::reset);
            array.append(1, z);
            array.flush();
        };
        const auto referenced = tail_slots(base, 2);
        // Slot 1 of both zones is referenced; T2 writes version 2 to slot 0.
        auto intact = [&](const native_rig& rig)
        {
            const auto slots = tail_slots(rig, 2);
            for (std::size_t m = 0; m < slots.size(); ++m)
            {
                const auto record = slots[m].size() / 4;
                for (std::size_t zone = 0; zone < 2; ++zone)
                {
                    const auto at = static_cast<std::ptrdiff_t>((2 * zone + 1) * record);
                    check(
                        std::equal(
                            slots[m].begin() + at,
                            slots[m].begin() + at + static_cast<std::ptrdiff_t>(record),
                            referenced[m].begin() + at
                        ),
                        "a checkpoint never writes a referenced tail slot"
                    );
                }
            }
        };
        auto holds = [&](const stripe_array& array)
        { return zone_bytes(array, 0) == joined(joined(x, y), y2) && zone_bytes(array, 1) == z; };
        auto recovers = [&](native_rig& cut)
        {
            cut.restart();
            check(holds(*open_read_only(cut)), "a cut checkpoint keeps the committed tails");
            for (int round = 0; round < 2; ++round)
            {
                auto writer = open_repaired(cut);
                check(holds(*writer), "recovery after a cut checkpoint keeps the committed tails");
                writer->scrub();
            }
            for (const auto& missing : single_losses(config))
            {
                cut.restart(missing);
                check(holds(*open_read_only(cut)), "every member holds the checkpointed tails");
            }
            ++scenarios;
        };
        auto expected_cut = [](auto&& act)
        {
            try
            {
                act();
            }
            catch (const power_cut_event&)
            {
            }
            catch (const error& e)
            {
                check(e.code == errc::io, "expected an injected checkpoint I/O error");
            }
        };
        // An administrative checkpoint.
        std::size_t first = 0;
        std::size_t last = 0;
        {
            native_rig control(base);
            auto array = open_repaired(control);
            change(*array);
            first = control.metadata.scheduler->events;
            array->checkpoint();
            last = control.metadata.scheduler->events;
        }
        for (auto fault : faults)
        {
            for (auto point = first; point < last; ++point)
            {
                for (auto policy : {power_cut_policy::drop_all, power_cut_policy::persist_all})
                {
                    native_rig live(base);
                    auto array = open_repaired(live);
                    change(*array);
                    live.metadata.scheduler->plan = fault_plan{point, fault, 511};
                    expected_cut([&] { array->checkpoint(); });
                    native_rig cut = live.fork(policy, point);
                    array.reset();
                    intact(cut);
                    recovers(cut);
                }
            }
        }
        // The changes are committed through the journal only, then the process dies: the J4 recovery
        // checkpoint writes the replayed tails.
        native_rig crashed(base);
        {
            auto array = open_repaired(crashed);
            change(*array);
        }
        auto writable = [](native_rig& rig)
        { return std::make_unique<stripe_array>(checkpoint_store::assemble(rig.metadata.devices), rig.devices); };
        {
            native_rig control(crashed);
            (void)writable(control);
            last = control.metadata.scheduler->events;
        }
        for (auto fault : faults)
        {
            for (std::size_t point = 0; point < last; ++point)
            {
                for (auto policy : {power_cut_policy::drop_all, power_cut_policy::persist_all})
                {
                    native_rig live(crashed);
                    live.metadata.scheduler->plan = fault_plan{point, fault, 511};
                    expected_cut([&] { (void)writable(live); });
                    native_rig cut = live.fork(policy, point);
                    intact(cut);
                    recovers(cut);
                }
            }
        }
        // A degraded assembly cannot checkpoint; the replacement's J5c step does, from the same rings.
        auto degraded = [](native_replacement_rig& rig)
        {
            rig.restart({"disk-0"});
            std::vector<std::shared_ptr<storage_device>> metadata;
            std::vector<std::shared_ptr<zoned_device>> data;
            for (std::size_t i = 0; i < rig.metadata.size(); ++i)
            {
                if (!rig.metadata[i]->identity().starts_with("replacement"))
                {
                    metadata.push_back(rig.metadata[i]);
                    data.push_back(rig.data[i]);
                }
            }
            auto array = std::make_unique<stripe_array>(checkpoint_store::assemble(metadata), data);
            array->begin_replacement(rig.replacements);
            return array;
        };
        const native_replacement_rig replacing(crashed);
        std::size_t steps = 0;
        {
            native_replacement_rig control(replacing);
            auto array = degraded(control);
            while (!array->writable())
            {
                first = control.base.metadata.scheduler->events;
                (void)array->step_rebuild(4096);
                ++steps;
            }
            last = control.base.metadata.scheduler->events;
        }
        for (auto fault : faults)
        {
            for (auto point = first; point < last; ++point)
            {
                native_replacement_rig live(replacing);
                auto array = degraded(live);
                for (std::size_t step = 1; step < steps; ++step)
                {
                    (void)array->step_rebuild(4096);
                }
                live.base.metadata.scheduler->plan = fault_plan{point, fault, 511};
                expected_cut([&] { (void)array->step_rebuild(4096); });
                array.reset();
                intact(live.base);
                live.restart({"disk-0"});
                check(holds(*live.open(true)), "a cut J5c checkpoint keeps the committed tails");
                ++scenarios;
            }
        }
    }
    std::cout << "  " << scenarios << " tail checkpoint cut scenarios\n";
}

namespace
{
// The block-map oracle of the S1-7e tests: the values of an embedded index and its context.
struct map_oracle
{
    std::map<std::uint64_t, paged_index::index_payload> values;
    byte_buffer context;
};

constexpr std::uint64_t map_keys = 1024;

bool holds_map(const stripe_array& array, const map_oracle& oracle)
{
    if (array.index_context("map") != oracle.context || array.index_stats("map").entries != oracle.values.size())
    {
        return false;
    }
    for (std::uint64_t key = 0; key < map_keys; ++key)
    {
        const auto it = oracle.values.find(key);
        const auto value = array.index_get("map", key);
        if (it == oracle.values.end() ? value.has_value() : value != it->second)
        {
            return false;
        }
    }
    return true;
}

// Random index changes and context edits: scattered bytes, a resize or a whole rewrite.
struct map_workload
{
    std::uint64_t state;

    std::uint64_t next(std::uint64_t bound)
    {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        return (state >> 33) % bound;
    }

    std::vector<paged_index::index_change> changes(map_oracle& oracle, std::size_t most)
    {
        std::map<std::uint64_t, std::optional<paged_index::index_payload>> picked;
        for (auto n = 1 + next(most); n--;)
        {
            const auto key = next(map_keys);
            std::optional<paged_index::index_payload> value;
            if (next(4) != 0)
            {
                value.emplace();
                std::ranges::generate(*value, [&] { return static_cast<std::uint8_t>(next(256)); });
            }
            picked.insert_or_assign(key, value);
        }
        std::vector<paged_index::index_change> out;
        for (const auto& [key, value] : picked)
        {
            out.push_back({key, value});
            if (value)
            {
                oracle.values.insert_or_assign(key, *value);
            }
            else
            {
                oracle.values.erase(key);
            }
        }
        return out;
    }

    byte_buffer context(map_oracle& oracle, std::size_t largest)
    {
        auto& c = oracle.context;
        switch (next(3))
        {
            case 0:
                c.resize(next(largest));
                break;
            case 1:
                c.resize(std::max<std::size_t>(c.size(), 64));
                std::ranges::generate(c, [&] { return static_cast<std::uint8_t>(next(256)); });
                break;
            default:
                c.resize(std::max<std::size_t>(c.size(), 64));
                for (auto n = 1 + next(4); n--;)
                {
                    c[next(c.size())] ^= static_cast<std::uint8_t>(1 + next(255));
                }
                break;
        }
        return c;
    }
};

// One translated write: 512 bytes at the volume's write pointer with its map change and context, and
// the FLUSH that commits it (S1-8a).
void translated_write(stripe_array& array, const std::shared_ptr<void>& lease, map_workload& w, map_oracle& oracle)
{
    auto zone = array.report_volume_zone("v", 0);
    if (zone.wp == zone.start + zone.capacity)
    {
        array.manage_volume("v", 0, zone_op::reset, lease); // releases the band: a checkpoint
        zone = array.report_volume_zone("v", 0);
    }
    const auto changes = w.changes(oracle, 4);
    const stripe_array::index_update update{"map", changes, w.context(oracle, 600)};
    array.write_volume("v", zone.wp, byte_buffer(512, static_cast<std::uint8_t>(w.next(256))), lease, &update);
    array.flush();
}

std::unique_ptr<stripe_array> map_array(native_rig& rig, const array_options& options, std::shared_ptr<void>& lease)
{
    auto array = std::make_unique<stripe_array>(rig.metadata.create(), rig.devices, 2, 1024, false, options);
    array->create_volume("v", 1);
    lease = array->acquire_volume("v");
    array->create_index("v", "map", map_keys, 64, lease);
    return array;
}
} // namespace

// S1-7e: block maps publish deferred, and their changes ride in the journal as index_delta entries
// with context patches. A translated 4 KiB write is one transaction; replay rebuilds the map and its
// context (F5, context part, against a std::map oracle across captures and crashes).
void native_index_journal_tests()
{
    // Acceptance (RFC 0023 11, S1-7e): a translated 4 KiB RAID5x4 write is one transaction of two FUA
    // writes, with no metadata flush, no page write and no checkpoint. From S1-8b the transaction is
    // the FLUSH that follows the write.
    {
        native_rig rig({raid_layout::raid5, 4}, 4096, 8);
        auto data = std::make_shared<native_io_counts>();
        auto meta = std::make_shared<metadata_counts>();
        for (std::size_t i = 0; i < rig.devices.size(); ++i)
        {
            rig.devices[i] = std::make_shared<counted_zoned_device>(rig.devices[i], data);
            rig.metadata.devices[i] = std::make_shared<counted_metadata>(rig.metadata.devices[i], meta);
        }
        {
            std::shared_ptr<stripe_array> array = block_array(rig, true);
            block_volume block(array, "block", 16);
            // Seals a stripe, so the segment's band is allocated before the measured writes.
            block.write(0, byte_buffer(std::size_t{4} * 4096, 61));
            block.flush();
            const auto epoch = array->journal_layout().epoch;
            std::size_t tails = 0;
            std::size_t sealing = 0;
            for (std::uint64_t lba = 4; lba < 16; ++lba)
            {
                *meta = {};
                data->data_flushes = 0;
                data->written = 0;
                const auto commits = array->checkpoint_sequence();
                block.write(lba, byte_buffer(4096, static_cast<std::uint8_t>(61 + lba)));
                // S1-8b: the write completes without a commit; its FLUSH is the transaction. In the D8 build
                // the write is that transaction itself, and the FLUSH finds nothing left.
                check(
                    per_request_durability
                        ? meta->fua == 2 && meta->flushes == 0 && array->checkpoint_sequence() == commits + 1
                        : meta->fua == 0 && meta->flushes == 0 && meta->writes == 0 && data->data_flushes == 0
                              && array->checkpoint_sequence() == commits,
                    "a translated 4 KiB write completes without a commit (D8: with its own)"
                );
                block.flush();
                check(
                    meta->fua == 2 && meta->flushes == 0 && meta->writes == 0
                        && array->checkpoint_sequence() == commits + 1 && array->journal_layout().epoch == epoch,
                    "a translated 4 KiB write is one transaction: two FUA writes, no flush and no checkpoint"
                );
                // A tail-only write touches no data member; one that seals a stripe flushes each member once.
                check(
                    data->written ? data->data_flushes <= 4 : data->data_flushes == 0,
                    "a translated write flushes data members only for the stripe it seals"
                );
                ++(data->written ? sealing : tails);
            }
            check(tails && sealing, "the measured writes include tail-only and sealing writes");
        }
        native_rig crashed(rig);
        block_volume block(block_array(crashed), "block");
        check(
            !block.recovery_stats().records_read && block.read(0, 1) == byte_buffer(4096, 61)
                && block.read(15, 1) == byte_buffer(4096, 76),
            "the journal restores the map and its recovery summary without reading records"
        );
    }
    // Two logical groups, each replicated twice. Folding them must count as one checkpoint.
    {
        native_rig rig({raid_layout::raid5, 3});
        array_options options;
        options.group_max_bytes = 4_KiB;
        std::shared_ptr<void> lease;
        auto array = map_array(rig, options, lease);
        const auto before = array->concurrency_stats();
        array->index_apply("v", "map", {}, byte_buffer(6000, 7), lease);
        array->flush();
        const auto after = array->concurrency_stats();
        check(
            after.journal_transactions == before.journal_transactions + 1
                && after.journal_groups == before.journal_groups + 2
                && after.full_checkpoints == before.full_checkpoints,
            "split context counts one transaction and two groups"
        );
        array->checkpoint();
        const auto folded = array->concurrency_stats();
        check(
            folded.full_checkpoints == before.full_checkpoints + 1
                && folded.journal_transactions == after.journal_transactions
                && folded.journal_groups == after.journal_groups,
            "fold counts only a full checkpoint"
        );
    }
    // F5, context part: random map changes, contexts and translated writes, with checkpoints between,
    // against the oracle after every crash. 4 KiB groups split large change sets and contexts over
    // several entries.
    std::size_t crashes = 0;
    for (std::uint32_t group : {1_MiB, 4_KiB})
    {
        native_rig rig({raid_layout::raid5, 3});
        array_options options;
        options.group_max_bytes = group;
        std::shared_ptr<void> lease;
        auto array = map_array(rig, options, lease);
        map_oracle oracle;
        map_workload w{0x0123'4567'89ab'cdefULL + group};
        for (int op = 0; op < 160; ++op)
        {
            switch (w.next(10))
            {
                case 0:
                case 1:
                case 2:
                    array->index_apply("v", "map", w.changes(oracle, group == 4_KiB ? 200 : 16), std::nullopt, lease);
                    array->flush();
                    break;
                case 3:
                    array->index_apply("v", "map", w.changes(oracle, 8), w.context(oracle, 6000), lease);
                    array->flush();
                    break;
                case 4:
                case 5:
                case 6:
                    translated_write(*array, lease, w, oracle);
                    break;
                case 7:
                    array->checkpoint(); // captures the overlay
                    break;
                default:
                {
                    native_rig crashed(rig);
                    check(holds_map(*open_read_only(crashed), oracle), "read-only replay rebuilds the map");
                    auto reopened = open_repaired(crashed);
                    check(holds_map(*reopened, oracle), "writable replay rebuilds the map");
                    reopened->scrub();
                    ++crashes;
                    break;
                }
            }
            check(holds_map(*array, oracle), "the live map follows the oracle");
        }
    }
    std::cout << "  " << crashes << " map replays checked\n";
}

// S1-7e, replay near a full arena: small map arenas, 4 KiB groups that split large change sets, and
// batches that fill new leaves while emptying whole others. Requests near the full arena are refused
// or checkpoint; whatever was journaled must replay on a writable assembly (replay is bounded by the
// arena only, never by request admission).
void native_index_journal_full_arena()
{
    std::size_t refused = 0;
    std::size_t journaled = 0;
    std::size_t split = 0;
    std::size_t replays = 0;
    for (std::uint64_t seed = 1; seed <= 24; ++seed)
    {
        map_workload w{seed * 0x9e37'79b9'7f4a'7c15ULL};
        const auto pages = static_cast<std::uint32_t>(8 + w.next(60));
        const std::uint64_t keys = w.next(2) ? 4096 : 64 * 64 * 8;
        native_rig rig({raid_layout::raid5, 3});
        array_options options;
        options.group_max_bytes = 4_KiB;
        auto array = std::make_unique<stripe_array>(rig.metadata.create(), rig.devices, 2, 1024, false, options);
        array->create_volume("v", 1);
        auto lease = array->acquire_volume("v");
        array->create_index("v", "map", keys, pages, lease);
        std::map<std::uint64_t, paged_index::index_payload> oracle;
        for (int op = 0; op < 60; ++op)
        {
            std::map<std::uint64_t, std::optional<paged_index::index_payload>> picked;
            const auto mode = w.next(3); // 0: inserts, 1: inserts low and empties high leaves, 2: mixed
            const auto leaves = 1 + w.next(4);
            std::vector<std::uint64_t> base;
            base.reserve(leaves);
            for (std::size_t l = 0; l < leaves; ++l)
            {
                base.push_back(w.next(mode == 1 ? keys / 128 : keys / 64) * 64);
            }
            for (auto n = 1 + w.next(250); n--;)
            {
                std::optional<paged_index::index_payload> value;
                if (mode != 2 || w.next(2))
                {
                    value.emplace();
                    (*value)[0] = static_cast<std::uint8_t>(w.next(256));
                    (*value)[1] = 1;
                }
                picked.insert_or_assign(base[w.next(leaves)] + w.next(64), value);
            }
            if (mode == 1)
            {
                for (const auto& [key, value] : oracle)
                {
                    if (key >= keys / 2 && w.next(8))
                    {
                        picked.insert_or_assign(key, std::nullopt);
                    }
                }
            }
            std::vector<paged_index::index_change> changes;
            changes.reserve(picked.size());
            for (const auto& [key, value] : picked)
            {
                changes.push_back({key, value});
            }
            const auto commits = array->checkpoint_sequence();
            const auto epoch = array->journal_layout().epoch;
            try
            {
                array->index_apply("v", "map", changes, std::nullopt, lease);
                array->flush();
            }
            catch (const error& e)
            {
                check(e.code == errc::no_space || e.code == errc::bounds, "a full map refuses the batch");
                ++refused;
                continue;
            }
            if (array->journal_layout().epoch == epoch && array->checkpoint_sequence() == commits + 1)
            {
                ++journaled;
                split += changes.size() > 96 ? 1 : 0; // more than one 4 KiB group entry holds
            }
            for (const auto& [key, value] : picked)
            {
                if (value)
                {
                    oracle.insert_or_assign(key, *value);
                }
                else
                {
                    oracle.erase(key);
                }
            }
            if (w.next(2))
            {
                continue;
            }
            native_rig crashed(rig);
            auto reopened = open_repaired(crashed);
            for (std::uint64_t key = 0; key < keys; ++key)
            {
                const auto it = oracle.find(key);
                const auto value = reopened->index_get("map", key);
                check(it == oracle.end() ? !value : value == it->second, "a nearly full map replays");
            }
            ++replays;
        }
    }
    check(refused && journaled && split && replays, "the arenas fill, and split transactions replay");
    std::cout << "  " << journaled << " journaled (" << split << " split), " << refused << " refused, " << replays
              << " replays\n";
}

// F5 cuts (S1-7e): a translated write, an index change and the checkpoint that captures them, cut at
// every event. Every later assembly holds the map before or after the cut operation. With 4 KiB groups
// the index change is a transaction of several groups, each holding several split entries.
void native_index_journal_faults()
{
    std::size_t scenarios = 0;
    // The assembly in the act must not restart the rig: a restart replaces the scheduler and its plan.
    auto open = [](native_rig& rig)
    { return std::make_unique<stripe_array>(checkpoint_store::assemble(rig.metadata.devices), rig.devices); };
    for (std::uint32_t group : {1_MiB, 4_KiB})
    {
        native_rig base({raid_layout::raid5, 3});
        array_options options;
        options.group_max_bytes = group;
        map_oracle before;
        map_workload w{0x5151'0e7eULL + group};
        {
            std::shared_ptr<void> lease;
            auto array = map_array(base, options, lease);
            for (int i = 0; i < 6; ++i)
            {
                translated_write(*array, lease, w, before);
            }
        }
        const std::size_t most = group == 4_KiB ? 300 : 40;
        using operation = std::function<void(stripe_array&, const std::shared_ptr<void>&, map_oracle&)>;
        const std::vector<std::pair<bool, operation>> operations{
            {true,
             [&](stripe_array& array, const std::shared_ptr<void>& lease, map_oracle& oracle)
             {
                 auto copy = w;
                 translated_write(array, lease, copy, oracle);
             }},
            {true,
             [&](stripe_array& array, const std::shared_ptr<void>& lease, map_oracle& oracle)
             {
                 auto copy = w;
                 auto changes = copy.changes(oracle, most);
                 array.index_apply("v", "map", changes, copy.context(oracle, 6000), lease);
                 array.flush();
             }},
            {false, [](stripe_array& array, const std::shared_ptr<void>&, map_oracle&) { array.checkpoint(); }},
        };
        for (const auto& [changes_map, act] : operations)
        {
            // The control run counts the operation's events after the writable assembly.
            std::size_t first = 0;
            std::size_t events = 0;
            map_oracle after = before;
            {
                native_rig control(base);
                auto array = open(control);
                auto lease = array->acquire_volume("v");
                first = control.metadata.scheduler->events;
                act(*array, lease, after);
                events = control.metadata.scheduler->events;
            }
            std::size_t olds = 0;
            std::size_t news = 0;
            cut_every_event(
                base,
                first,
                events,
                [&](native_rig& cut)
                {
                    auto array = open(cut);
                    auto lease = array->acquire_volume("v");
                    map_oracle ignored = before;
                    act(*array, lease, ignored);
                    check(false, "every cut point fires inside the operation");
                },
                [&](native_rig& cut)
                {
                    cut.restart();
                    const auto read_only = open_read_only(cut);
                    const bool old = holds_map(*read_only, before);
                    check(old || holds_map(*read_only, after), "a cut leaves the map before or after the operation");
                    const auto array = open_repaired(cut);
                    check(holds_map(*array, old ? before : after), "writable recovery agrees with read-only replay");
                    array->scrub();
                    ++(old ? olds : news);
                },
                scenarios
            );
            check(!changes_map || (olds && news), "cuts leave both the old and the new map");
        }
    }
    std::cout << "  " << scenarios << " map cut scenarios\n";
}

// S1-8a1: band releases are journaled band_after deltas. A reset or a remap is one transaction and
// no checkpoint, and the released band is reclaimed as soon as that transaction is durable. Replay
// checks band ownership per transaction: a band may leave one zone and join another inside one
// transaction, in either entry order and across groups, but never end it owned twice.
void native_band_release_journal()
{
    constexpr auto none = UINT32_MAX;
    {
        native_rig rig({raid_layout::raid5, 4}, 4096);
        auto data = std::make_shared<native_io_counts>();
        auto meta = std::make_shared<metadata_counts>();
        std::vector<std::uint32_t> resets;
        data->before_manage = [&resets](std::uint32_t band, zone_op op)
        {
            if (op == zone_op::reset)
            {
                resets.push_back(band);
            }
        };
        for (std::size_t i = 0; i < rig.devices.size(); ++i)
        {
            rig.devices[i] = std::make_shared<counted_zoned_device>(rig.devices[i], data);
            rig.metadata.devices[i] = std::make_shared<counted_metadata>(rig.metadata.devices[i], meta);
        }
        stripe_array array(rig.metadata.create(), rig.devices, 2, 4096);
        array.append(0, byte_buffer(24_KiB, 5)); // two stripes on band 0, no tail
        array.append(1, byte_buffer(12_KiB, 6)); // one stripe on band 1
        array.checkpoint();
        const auto epoch = array.journal_layout().epoch;
        auto expect = [&](std::uint32_t released, const char* message)
        {
            check(
                meta->fua == 2 && meta->flushes == 0 && meta->writes == 0 && array.journal_layout().epoch == epoch
                    && resets == std::vector<std::uint32_t>(4, released),
                message
            );
        };
        *meta = {};
        resets.clear();
        auto commits = array.checkpoint_sequence();
        array.repair_zone(0); // remaps zone 0 to band 2
        check(array.checkpoint_sequence() == commits + 1, "a remap is one durable commit");
        expect(0, "a remap is one transaction of two FUA writes, and the old band is reclaimed at once");
        *meta = {};
        resets.clear();
        commits = array.checkpoint_sequence();
        array.manage(1, zone_op::reset);
        check(array.checkpoint_sequence() == commits + 1, "a reset is one durable commit");
        expect(1, "a reset is one transaction of two FUA writes, and its band is reclaimed at once");
        native_rig crashed(rig);
        {
            const stripe_array replayed(checkpoint_store::assemble(crashed.metadata.devices, false), crashed.devices);
            check(
                replayed.zone_bands() == std::vector<std::uint32_t>{2, none}
                    && zone_bytes(replayed, 0) == byte_buffer(24_KiB, 5) && zone_bytes(replayed, 1).empty()
                    && replayed.report_zones()[1].generation == 1,
                "the journaled remap and reset replay"
            );
        }
        const auto recovered = open_repaired(crashed);
        recovered->append(1, byte_buffer(12_KiB, 7));
        check(
            zone_bytes(*recovered, 0) == byte_buffer(24_KiB, 5) && zone_bytes(*recovered, 1) == byte_buffer(12_KiB, 7),
            "released bands serve new data after recovery"
        );
        recovered->scrub();
    }
    // Crafted transactions on a RAID5x3 array with 4 KiB stripes and 4 KiB groups: zone 1 takes band 0
    // in the first group, and zone 0 releases it in the second group of the same transaction, in a
    // transaction of its own, or never.
    native_rig rig({raid_layout::raid5, 3});
    array_options options;
    options.group_max_bytes = 4_KiB;
    stripe_journal_layout layout;
    {
        stripe_array array(rig.metadata.create(), rig.devices, 3, 2048, false, options);
        array.append(0, byte_buffer(8_KiB, 3)); // two stripes on band 0
        array.manage(0, zone_op::close);
        array.checkpoint();
        layout = array.journal_layout();
    }
    const byte_buffer tail(3584, 0x77);
    const byte_buffer small(512, 0x78);
    enum class release : std::uint8_t
    {
        same,
        next,
        never
    };
    auto craft = [&](native_rig& target, release when)
    {
        target.restart();
        auto store = checkpoint_store::assemble(target.metadata.devices);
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
        auto delta = [](std::uint32_t zone,
                        std::uint64_t generation,
                        std::uint8_t state,
                        std::uint32_t band,
                        std::uint32_t sealed,
                        std::span<const std::uint8_t> bytes)
        {
            return journal_format::zone_delta{
                .fields =
                    {
                        .zone = zone,
                        .generation_before = 0,
                        .generation_after = generation,
                        .state_after = state,
                        .band_after = band,
                        .sealed_before = sealed,
                        .sealed_after = 0,
                        .width = 3,
                        .tail_offset = 0,
                        .tail_length_after = static_cast<std::uint32_t>(bytes.size()),
                        .tail_crc_after = crc32c(bytes),
                    },
                .sums = {},
                .tail_patch = bytes,
            };
        };
        constexpr auto closed = static_cast<std::uint8_t>(zone_state::closed);
        txn.add(delta(1, 0, closed, 0, 0, tail));
        txn.add(delta(2, 0, closed, none, 0, small));
        if (when == release::same)
        {
            txn.add(delta(0, 1, 0, none, 2, {}));
        }
        check(txn.groups() == 2, "the crafted transaction spans two groups");
        writer.commit(store, txn, {});
        if (when == release::next)
        {
            txn.clear();
            txn.add(delta(0, 1, 0, none, 2, {}));
            writer.commit(store, txn, {});
        }
    };
    auto corrupt = [&](native_rig& target)
    {
        target.restart();
        try
        {
            (void)open_read_only(target);
        }
        catch (const error& e)
        {
            return e.code == errc::corrupt;
        }
        return false;
    };
    native_rig conflict(rig);
    native_rig late(rig);
    craft(rig, release::same);
    rig.restart();
    {
        const auto replayed = open_read_only(rig);
        check(
            replayed->zone_bands() == std::vector<std::uint32_t>{none, 0, none} && zone_bytes(*replayed, 0).empty()
                && zone_bytes(*replayed, 1) == tail && zone_bytes(*replayed, 2) == small,
            "a band released and taken in one transaction replays, whatever the entry order"
        );
    }
    {
        // The writable assembly remaps zone 1 off the stale stripes of band 0 at its first stripe.
        const auto array = open_repaired(rig);
        array->append(1, byte_buffer(512, 0x79));
        check(zone_bytes(*array, 1) == joined(tail, byte_buffer(512, 0x79)), "the taken band serves its new zone");
        array->scrub();
    }
    craft(conflict, release::never);
    check(corrupt(conflict), "a transaction that leaves a band owned by two zones is corrupt");
    // Ownership is settled per transaction, not once for the whole log: a later transaction's
    // release does not excuse an earlier one that took a band another zone still owned.
    craft(late, release::next);
    check(corrupt(late), "a band taken before its release is durable is corrupt");
}
} // namespace tau::shora::test
