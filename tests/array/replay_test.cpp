// Journaled zone deltas and replay (RFC 0023 S1-7c): per-request transactions, J4 recovery
// checkpoints, J8, proof of loss, and the F4 and F7 (pre-switch) fault matrices.
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
namespace
{
struct metadata_counts
{
    std::size_t writes = 0, flushes = 0, fua = 0;
};

// Counts the member commands a native array issues to its metadata devices.
class counted_metadata final : public storage_device
{
    std::shared_ptr<storage_device> device_;
    std::shared_ptr<metadata_counts> counts_;

public:
    counted_metadata(std::shared_ptr<storage_device> device, std::shared_ptr<metadata_counts> counts)
        : device_(std::move(device))
        , counts_(std::move(counts))
    {
    }

    const std::string& identity() const override
    {
        return device_->identity();
    }

    std::uint64_t size() const override
    {
        return device_->size();
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const override
    {
        return device_->read(offset, length);
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        ++counts_->writes;
        device_->write(offset, bytes);
    }

    void flush() override
    {
        ++counts_->flushes;
        device_->flush();
    }

    void write_durable(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        ++counts_->writes;
        ++counts_->flushes;
        device_->write_durable(offset, bytes);
    }

    void write_fua(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        ++counts_->fua;
        device_->write_fua(offset, bytes);
    }
};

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
    // Acceptance (RFC 0023 11, S1-7c): a 4 KiB RAID5x4 write costs at most 4 data flushes, one tail
    // slot barrier and 2 FUA writes, and no checkpoint.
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
        const auto layout = array.journal_layout();
        auto expect = [&](std::size_t bytes, std::size_t data_flushes, std::size_t meta_flushes, const char* message)
        {
            *data = {};
            *meta = {};
            const auto commits = array.checkpoint_sequence();
            array.append(0, byte_buffer(bytes, 7));
            check(
                data->data_flushes == data_flushes && meta->flushes == meta_flushes && meta->fua == 2
                    && array.checkpoint_sequence() == commits + 1 && array.journal_layout().epoch == layout.epoch,
                message
            );
        };
        expect(4_KiB, 0, 4, "a tail-only 4 KiB write is one tail-slot barrier and two FUA writes");
        expect(8_KiB, 4, 0, "a stripe-completing write is one data flush per member and two FUA writes");
        expect(16_KiB, 4, 4, "sealing with a new tail adds only the tail-slot barrier");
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
                layout.epoch == before + 1 && next_lsn > 6 && zone_bytes(array, 0) == a,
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

// Deviation 3 (RFC 0023 4.6 apply details): the second tail-writing request of an epoch overwrites
// the slot the first one's committed tail lives in before its own FUA writes. Cut at every event of
// it: a read-only assembly scrubs clean, the writable one rewrites the committed tail, and every
// later assembly, with or without a member, holds it.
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
        std::size_t first = 0;
        std::size_t last = 0;
        {
            native_rig control(base);
            auto array = open_repaired(control);
            array->append(0, x);
            first = control.metadata.scheduler->events;
            array->append(0, y);
            last = control.metadata.scheduler->events;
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
                    live.metadata.scheduler->plan = fault_plan{point, fault, 511};
                    try
                    {
                        array->append(0, y);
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
                        ro.scrub();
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

// F7 before the contract switch: replacement and repair of a member before any writable checkpoint,
// with journaled data, and requests during the rebuild (J5a-c).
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
            check(!array.step_rebuild(1024), "the rebuild continues after a foreground write");
        }
        // A crash during the rebuild: the foreground write was journaled under the new roster.
        rig.restart();
        {
            auto array = rig.open();
            check(zone_bytes(*array, 1) == joined(b, c), "requests during a rebuild survive a crash");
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
            snapshot = std::make_shared<media_image>(*stale.metadata.media[0]);
            array.create_volume("v", 1);
            array.append(1, b);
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
} // namespace tau::shora::test
