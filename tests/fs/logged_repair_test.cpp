#include <tau/shora/fs/logged_session.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <future>

namespace tau::shora::test
{
namespace
{
using namespace std::chrono_literals;
using mode = logged_session::mode;
using policy = power_cut_policy;
constexpr std::array repair_layouts{raid_layout::raid10, raid_layout::raid5, raid_layout::raid6};
constexpr physical_geometry geometry{4096, 8, 8, 0, 0};
constexpr auto unit = 4_KiB;

// These cases drive every turn themselves. On a slow host a real clock
// would let a page grow old and add its placement to a repair turn.
// Stay ahead of files created on the real clock. Going back is due too.
std::int64_t still()
{
    static std::atomic<std::int64_t> time = shora_fs::unix_ns() + 3'600'000'000'000;
    return ++time;
}

struct disk
{
    v9_rig rig;
    std::array<std::shared_ptr<memory_device>, 2> legs{};
    write_log::binding binding;
    byte_buffer expected;
    std::vector<std::uint32_t> bands;

    explicit disk(raid_layout layout, unsigned stripes = 2, unsigned zones = 5, bool tail = false)
        : rig({layout, 4}, zones + 2, 24_MiB, geometry)
    {
        {
            auto a = rig.create(zones, unit);
            a->create_volume("vol", zones);
            shora_fs fs(*a, "vol", shora_fs::mode::format, 128, 3);
            expected.resize(stripes * a->stripe_bytes() + (tail ? unit : 0));
            for (std::size_t i = 0; i < expected.size(); ++i)
            {
                expected[i] = static_cast<std::uint8_t>(i / unit + 7 * i + 23);
            }
            fs.write(fs.create("file").ino, 0, expected);
            fs.sync();
            if (tail)
            {
                a->checkpoint();
            }
            bands = a->zone_bands();
        }
        rig.restart();
        for (unsigned i = 0; i < legs.size(); ++i)
        {
            auto image = std::make_shared<media_image>("log-" + std::to_string(i), 256_KiB);
            legs[i] = std::make_shared<memory_device>(image, rig.metadata.scheduler);
        }
        binding = write_log_fence::bind(members(), "vol", logs());
    }

    disk(const disk& live, policy how, std::size_t seed = 0)
        : rig(live.rig.fork(how, seed))
        , binding(live.binding)
        , expected(live.expected)
        , bands(live.bands)
    {
        for (unsigned i = 0; i < legs.size(); ++i)
        {
            auto image = live.legs[i]->crash_image(how, device_seed(seed, 2, i));
            legs[i] = std::make_shared<memory_device>(image, rig.metadata.scheduler);
        }
    }

    zoned_file_set members() const
    {
        return {rig.metadata.devices, rig.devices};
    }

    write_log::devices logs() const
    {
        return {legs[0], legs[1]};
    }

    void damage(unsigned member = 0, unsigned stripe = 0, unsigned zone = 0)
    {
        rig.media[member]->corrupt((geometry.zone_blocks * bands.at(zone) + stripe) * unit + 17);
    }

    void verify(const logged_session& fs) const
    {
        check(fs.read(2, 0, expected.size() + 1) == expected, "wrong logged file after repair");
    }

    scrub_report repair() const
    {
        return write_log_fence::repair(members(), "vol", logs());
    }

    void detach()
    {
        write_log_fence::detach(members(), "vol", logs());
        write_log_fence::detach(members(), "vol", logs());
        auto a = rig.open(false);
        check(a->scrub_media().clean(), "damage after detach");
        const shora_fs fs(*a, "vol", shora_fs::mode::check);
        check(fs.read(2, 0, expected.size() + 1) == expected, "wrong detached file after repair");
    }
};

void step(logged_session& fs, std::unique_lock<std::mutex>& guard)
{
    const auto result = fs.background_step(guard);
    check(guard.owns_lock() && !result.edits && !result.carried, "repair advanced the log");
}

void finish(logged_session& fs, std::unique_lock<std::mutex>& guard)
{
    for (unsigned n = 0; n < 128 && fs.read_repair_pending(); ++n)
    {
        step(fs, guard);
        std::this_thread::sleep_for(300us);
    }
    check(!fs.read_repair_pending(), "logged repair stalled");
}

void repair_reference(raid_layout layout)
{
    disk d(layout);
    {
        logged_session fs(d.members(), "vol", d.logs(), mode::writable, {}, still);
        const byte_buffer bytes(80_KiB, 97);
        fs.append(2, bytes);
        d.expected.insert(d.expected.end(), bytes.begin(), bytes.end());
        fs.write(2, 0, byte_buffer{19});
        d.expected[0] = 19;
        fs.sync();
    }
    d.damage(0, 2);
    {
        logged_session fs(d.members(), "vol", d.logs(), mode::writable, {}, still);
        std::mutex mutex;
        std::unique_lock guard(mutex);
        d.verify(fs);
        check(fs.read_repair_pending(), "lost reference repair");
        finish(fs, guard);
        check(!fs.stats().applied && fs.read_stats().repairs[0].repaired == 1, "repair consumed reference");
        d.verify(fs);
        fs.drain();
    }
    d.detach();
}

void partial_copy(disk& d, logged_session& fs, std::unique_lock<std::mutex>& guard)
{
    const auto& data = d.rig.simulated[0]->data;
    const auto start = data.write_bytes;
    step(fs, guard);
    step(fs, guard);
    check(data.write_bytes == start, "scan or reservation wrote data");
    std::this_thread::sleep_for(1ms);
    step(fs, guard);
    check(data.write_bytes == start + unit, "expected one scratch stripe");
}

// A read on the old view while new stripes are installed must reach the
// owner's queue. Seal again after the first scratch write, then supersede
// the damaged page in the log while the new band is being certified.
void overlap(raid_layout layout)
{
    disk d(layout);
    const auto stripe = d.expected.size() / 2;
    {
        logged_session fs(d.members(), "vol", d.logs(), mode::writable, {}, still);
        fs.create("marker");
        fs.drain();
    }
    d.damage();
    {
        logged_session fs(d.members(), "vol", d.logs(), mode::writable, {}, still);
        std::mutex mutex;
        std::unique_lock guard(mutex);
        const auto append = [&](std::uint8_t value)
        {
            const byte_buffer data(stripe, value);
            fs.append(2, data);
            d.expected.insert(d.expected.end(), data.begin(), data.end());
            fs.sync();
        };
        append(41);
        bool observed = false;
        auto& barrier = d.rig.metadata.simulated[0]->before_barrier;
        barrier = [&]
        {
            check(!guard.owns_lock(), "install barrier held guard");
            if (!std::exchange(observed, true))
            {
                std::async(
                    std::launch::async,
                    [&]
                    {
                        std::unique_lock request(mutex);
                        check(fs.stats().applied == 1, "published before checkpoint");
                        d.verify(fs);
                        check(fs.read_stats().repair_depth == 1, "lost snapshot finding");
                        rejects([&] { fs.background_step(request); });
                    }
                ).get();
            }
        };
        check(fs.background_step(guard, 64, true).edits == 1 && observed, "missed install window");
        barrier = {};
        partial_copy(d, fs, guard);
        append(52);
        check(fs.background_step(guard, 64, true).edits == 1, "forced placement lost priority");
        const auto applied = fs.stats().applied;
        const auto replace = [&](std::uint8_t value)
        {
            fs.write(2, 0, byte_buffer(unit, value));
            std::fill_n(d.expected.begin(), unit, value);
            fs.sync();
        };
        replace(66);
        bool committed = false;
        barrier = [&]
        {
            check(!guard.owns_lock(), "repair barrier held guard");
            if (!std::exchange(committed, true))
            {
                std::async(
                    std::launch::async,
                    [&]
                    {
                        std::unique_lock request(mutex);
                        d.verify(fs);
                        replace(77);
                        d.verify(fs);
                        rejects([&] { fs.background_step(request); });
                    }
                ).get();
            }
        };
        finish(fs, guard);
        barrier = {};
        check(committed && fs.read_stats().repairs[0].repaired == 1, "missing concurrent repair checkpoint");
        check(fs.stats().applied == applied && fs.stats().committed == applied + 2, "repair consumed replacement");
        d.verify(fs);
        fs.audit();
    }
    disk cold(d, policy::drop_all);
    {
        logged_session fs(cold.members(), "vol", cold.logs(), mode::writable, {}, still);
        cold.verify(fs);
        fs.drain();
        fs.audit();
    }
    cold.detach();
}

void reset(raid_layout layout)
{
    disk d(layout, 8);
    d.damage();
    {
        logged_session fs(d.members(), "vol", d.logs(), mode::writable, {}, still);
        std::mutex mutex;
        std::unique_lock guard(mutex);
        d.verify(fs);
        partial_copy(d, fs, guard);
        const byte_buffer patch(d.expected.size() / 2, 119);
        fs.write(2, 0, patch);
        std::ranges::copy(patch, d.expected.begin());
        fs.drain();
        check(fs.collect() && fs.usage().relocated && fs.usage().resets, "GC did not evacuate source");
        fs.append(2, patch);
        d.expected.insert(d.expected.end(), patch.begin(), patch.end());
        fs.drain();
        check(d.rig.media[0]->zones.at(d.bands[0]).wp, "source band was not reused");
        finish(fs, guard);
        const auto r = fs.read_stats().repairs[0];
        check(r.dropped == 1 && !r.repaired, "stale scratch accepted");
        d.verify(fs);
        fs.audit();
    }
    d.detach();
}

void failures(raid_layout layout)
{
    disk d(layout, 8);
    d.damage();
    {
        const logged_session fs(d.members(), "vol", d.logs(), mode::read_only);
        d.verify(fs);
        check(!fs.read_repair_pending() && fs.read_stats().repairs[0].dropped, "read-only queued repair");
    }
    {
        logged_session fs(d.members(), "vol", d.logs(), mode::writable, {}, still);
        d.verify(fs);
        fs.close();
        check(fs.read_stats().repair_depth == 1 && !fs.read_stats().repairs[0].repaired, "close drained repair");
        rejects([&] { fs.write(2, 0, byte_buffer{1}); });
    }
    std::mutex mutex;
    std::unique_lock guard(mutex);
    {
        disk bad(d, policy::drop_all);
        logged_session fs(bad.members(), "vol", bad.logs(), mode::writable, {}, still);
        bad.verify(fs);
        for (auto member : {0U, 1U, 2U})
        {
            bad.damage(member, 1);
        }
        finish(fs, guard);
        const auto r = fs.read_stats().repairs[0];
        check(r.unrepairable == 1 && !r.repaired && !bad.rig.simulated[0]->data.write_bytes, "copied lost band");
    }
    for (bool shutdown : {false, true})
    {
        disk live(d, policy::drop_all);
        {
            logged_session fs(live.members(), "vol", live.logs(), mode::writable, {}, still);
            live.verify(fs);
            for (unsigned i = 1; i < stripe_array::read_failure_limit; ++i)
            {
                live.damage(0, i);
            }
            step(fs, guard);
            check(fs.read_stats().repairs[0].failing, "scan did not suspend failing member");
            if (!shutdown)
            {
                finish(fs, guard);
                check(fs.read_stats().repairs[0].dropped == 1, "suspended repair not retired");
            }
            fs.close();
            check(!live.rig.simulated[0]->data.write_bytes, "wrote to failing member");
        }
        disk cold(live, policy::drop_all);
        logged_session fs(cold.members(), "vol", cold.logs(), mode::writable, {}, still);
        cold.verify(fs);
        const auto r = fs.read_stats().repairs[0];
        check(r.failing && r.dropped && !r.queued && !fs.read_repair_pending(), "forgot failing slot");
    }
}

// A member acknowledges a certificate write but stores damaged bytes.
// Every published step must notice before the next one builds on it.
void damaged_certificate(raid_layout layout)
{
    disk base(layout);
    base.damage();
    const auto run = [](disk& live)
    {
        logged_session fs(live.members(), "vol", live.logs(), mode::writable, {}, still);
        std::mutex mutex;
        std::unique_lock guard(mutex);
        live.verify(fs);
        finish(fs, guard);
        check(fs.read_stats().repairs[0].repaired == 1, "no repair");
    };
    std::vector<std::size_t> events;
    disk control(base, policy::drop_all);
    {
        auto& dev = *control.rig.metadata.simulated.back();
        logged_session fs(control.members(), "vol", control.logs(), mode::writable, {}, still);
        std::mutex mutex;
        std::unique_lock guard(mutex);
        control.verify(fs);
        dev.observe_write = [&](std::uint64_t, std::size_t)
        { events.push_back(control.rig.metadata.scheduler->events - 1); };
        finish(fs, guard);
        dev.observe_write = {};
    }
    check(!events.empty(), "repair wrote no metadata");
    for (const auto event : events)
    {
        disk live(base, policy::drop_all);
        live.rig.metadata.simulated.back()->silent = v9_device::damage{event, 137};
        rejects([&] { run(live); });
        disk cold(live, policy::drop_all);
        logged_session fs(cold.members(), "vol", cold.logs(), mode::writable, {}, still);
        // One bad copy may remain on the media. Reads use the others.
        cold.verify(fs);
        fs.drain();
        cold.verify(fs);
    }
}

void overflow()
{
    constexpr auto count = stripe_array::repair_queue_limit + 1;
    disk d(raid_layout::raid5, count * 8, count + 3);
    logged_session fs(d.members(), "vol", d.logs(), mode::writable, {}, still);
    for (unsigned zone = 0; zone < count; ++zone)
    {
        d.damage(zone % 3, 0, zone);
    }
    d.verify(fs);
    const auto stats = fs.read_stats();
    check(stats.repair_depth == count - 1 && stats.repairs[(count - 1) % 3].dropped == 1, "wrong overflow");
}

// Cross the first repair at genesis, then a repair with H < R and a
// concurrent log commit. The selected head determines whether a cut
// inside that sync exposed the last byte. No earlier byte is optional.
void cuts(raid_layout layout, bool pending, bool remap = false)
{
    disk base(layout);
    if (pending)
    {
        logged_session fs(base.members(), "vol", base.logs(), mode::writable, {}, still);
        fs.write(2, unit, byte_buffer(2 * unit, 89));
        std::fill_n(base.expected.begin() + unit, 2 * unit, 89);
        check(fs.drain_step(1, true).carried == 1, "missing protected forward copy");
    }
    if (remap)
    {
        // An uncommitted stripe advanced one member past the last pack.
        base.rig.media[0]->zones.at(base.bands[0]).wp += unit;
    }
    else
    {
        base.damage();
        if (layout != raid_layout::raid5)
        {
            base.damage(layout == raid_layout::raid6 ? 3 : 1);
        }
    }
    const auto head = write_log::inspect(base.binding, base.logs()).selected;
    const auto run = [&](disk& live, bool& ack)
    {
        logged_session fs(live.members(), "vol", live.logs(), mode::writable, {}, still);
        std::mutex mutex;
        std::unique_lock guard(mutex);
        if (remap)
        {
            fs.enable_pipeline(mutex, io::backend::inline_only);
            const auto before = fs.stats();
            check(fs.needs_service(), "recovery ignored a pending remap");
            try
            {
                fs.append(2, byte_buffer(80_KiB, 51));
                check(false, "append ran its own remap");
            }
            catch (const logged_session::retry&)
            {
                const auto after = fs.stats();
                check(
                    after.visible == before.visible && after.free_pages == before.free_pages
                        && after.occupied_bytes == before.occupied_bytes && !after.referenced_pages,
                    "remap refusal spent credits"
                );
            }
        }
        live.verify(fs);
        auto& barrier = live.rig.metadata.simulated[0]->before_barrier;
        barrier = [&]
        {
            check(!guard.owns_lock(), "foreground blocked on repair");
            if (pending && !ack)
            {
                std::async(
                    std::launch::async,
                    [&]
                    {
                        const std::scoped_lock request(mutex);
                        fs.write(2, 0, byte_buffer{113});
                        fs.sync();
                        ack = true;
                    }
                ).get();
            }
        };
        if (remap)
        {
            // Include unflushed scratch, every flush and the install.
            // A refused caller forces each turn, even with no backlog.
            const auto first = live.rig.metadata.scheduler->events;
            check(fs.background_step(guard, 64, true).remap && fs.remap_pending(), "missing remap copy");
            const auto& trace = live.rig.metadata.scheduler->trace;
            const auto copy = std::span(trace).subspan(first);
            // Genesis can first need a separate recovery checkpoint.
            const auto start = std::ranges::find_if(copy, [](const auto& op) { return op.ends_with(":advance-wp"); });
            check(
                std::ranges::count_if(start, copy.end(), [](const auto& op) { return op.ends_with(":flush"); }) == 4,
                "expected one scratch flush per member"
            );
            check(fs.background_step(guard, 64, true).remap && !fs.remap_pending(), "missing remap install");
        }
        else
        {
            finish(fs, guard);
            check(fs.read_stats().repairs[0].repaired == 1, "no repair publication");
            check(!live.rig.media[0]->zones.at(live.bands[0]).wp, "source not reclaimed");
        }
        barrier = {};
        check(ack == pending, "missed concurrent log commit");
    };
    disk control(base, policy::drop_all);
    bool committed = false;
    run(control, committed);
    const auto sites = control.rig.metadata.scheduler->events;
    if (!pending)
    {
        control.detach();
    }
    for (std::size_t site = 0; site < sites; ++site)
    {
        for (auto fault : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
        {
            disk live(base, policy::drop_all);
            auto& scheduler = *live.rig.metadata.scheduler;
            scheduler.plan = fault_plan{site, fault, 127};
            bool ack = false;
            try
            {
                run(live, ack);
                check(false, "missed repair cut");
            }
            catch (const power_cut_event&)
            {
                check(scheduler.events == site + 1, "wrong repair cut");
            }
            for (auto how : {policy::drop_all, policy::persist_all, policy::prefix, policy::random_subset})
            {
                disk cold(live, how, site * 73 + 11);
                rejects([&] { cold.rig.open(false); });
                const auto recovered = write_log::inspect(cold.binding, cold.logs()).selected;
                const auto end = recovered.committed.lsn;
                check(
                    recovered.floor == head.floor && end >= head.committed.lsn + ack
                        && end <= head.committed.lsn + pending,
                    "repair moved floor or lost sync"
                );
                if (end > head.committed.lsn)
                {
                    cold.expected[0] = 113;
                }
                for (auto access : {mode::read_only, mode::writable})
                {
                    logged_session fs(cold.members(), "vol", cold.logs(), access, {}, still);
                    check(fs.stats().applied == head.floor.lsn && fs.stats().committed == end, "wrong replay cut");
                    cold.verify(fs);
                    if (access == mode::writable)
                    {
                        std::mutex mutex;
                        std::unique_lock guard(mutex);
                        if (fs.remap_pending())
                        {
                            check(
                                fs.background_step(guard).remap && fs.background_step(guard).remap
                                    && !fs.remap_pending(),
                                "remap did not resume"
                            );
                        }
                        finish(fs, guard);
                        fs.drain();
                        cold.verify(fs);
                        fs.audit();
                    }
                }
            }
        }
    }
    std::cout << "  " << sites << " sites, " << sites * 16 << (remap ? " remap images " : " images ")
              << (pending ? "with suffix" : "at genesis") << '\n';
}

void damage_pages(disk& d, unsigned member, std::string_view magic, std::size_t offset = 137)
{
    auto& media = *d.rig.metadata.media.at(member);
    bool found = false;
    for (const auto& [number, page] : media.pages)
    {
        const std::string_view bytes(reinterpret_cast<const char*>(page->data()), 64);
        if (bytes.find(magic) != std::string_view::npos)
        {
            media.corrupt(number * unit + offset);
            found = true;
        }
    }
    check(found, "missing metadata fixture");
}

void lagging_floor(raid_layout layout)
{
    disk d(layout);
    {
        logged_session fs(d.members(), "vol", d.logs(), mode::writable, {}, still);
        fs.write(2, 0, byte_buffer{92});
        fs.sync();
        d.expected[0] = 92;
    }
    // Keep the committed log as it was just before the floor update.
    disk before(d, policy::drop_all);
    {
        logged_session fs(d.members(), "vol", d.logs(), mode::writable, {}, still);
        fs.drain();
    }
    const auto head = write_log::inspect(d.binding, before.logs()).selected;
    check(head.floor != head.committed, "no lagging floor");
    damage_pages(d, 0, "tauSHORA-tail", 2 * unit - 1);
    damage_pages(d, 1, "tauSHORA-tail");
    const auto repair = [&] { return write_log_fence::repair(d.members(), "vol", before.logs()); };
    {
        disk corrupt(before, policy::drop_all);
        corrupt.legs[1]->write_fua(3 * unit, byte_buffer(unit));
        const auto events = d.rig.metadata.scheduler->events;
        rejects([&] { write_log_fence::repair(d.members(), "vol", corrupt.logs()); });
        check(d.rig.metadata.scheduler->events == events, "repaired over damaged protected frame");
    }
    const auto report = repair();
    check(report.resolved() && report.repaired_metadata == 2, "missed a damaged tail or its padding");
    check(write_log::inspect(d.binding, before.logs()).selected == head, "scrub released the last pack");
    {
        logged_session fs(d.members(), "vol", before.logs(), mode::writable, {}, still);
        check(fs.stats().applied == head.committed.lsn, "lost installed pack");
        d.verify(fs);
        fs.audit();
    }
    d.legs = before.legs;
    d.detach();
}

std::uint64_t current_bank(const disk& d)
{
    const auto sequence = [&](std::uint64_t offset)
    {
        const auto cert = unframe(d.rig.metadata.devices.front()->read(offset, unit));
        decoder record{cert};
        check(record.u8() == 2, "expected certificate");
        const auto raw = record.blob();
        decoder root{raw};
        (void)root.string();
        (void)root.u8();
        (void)root.u32();
        return root.u64();
    };
    constexpr auto second = checkpoint_store::bank_size;
    return sequence(0) > sequence(second) ? 0 : second;
}

void refused_repair(disk& d, errc code, std::string_view message)
{
    try
    {
        d.repair();
        check(false, "unexpected repair success");
    }
    catch (const error& e)
    {
        check(e.code == code && e.what() == message, e.what());
    }
}

void failing_member()
{
    disk d(raid_layout::raid10, stripe_array::read_failure_limit);
    {
        logged_session fs(d.members(), "vol", d.logs(), mode::writable, {}, still);
        for (unsigned i = 0; i < stripe_array::read_failure_limit; ++i)
        {
            d.damage(0, i);
        }
        d.verify(fs);
        check(fs.read_stats().repairs[0].failing, "member still eligible");
        fs.close();
    }
    disk cold(d, policy::drop_all);
    refused_repair(cold, errc::resource, "band repair suspended for a failing member");
    check(!cold.rig.metadata.scheduler->events, "repair wrote to a failing roster");
}

// Retain an intact predecessor and enough valid preparations to assemble.
// Every copy agrees on the wrong checksum of the missing first shard.
void inconsistent_preparation()
{
    disk d(raid_layout::raid10);
    const auto bank = current_bank(d);
    const auto body = unframe(d.rig.metadata.media.front()->read(bank, unit));
    decoder cert{body};
    check(cert.u8() == 2, "expected certificate");
    auto descriptor = cert.blob();
    decoder root{descriptor};
    (void)root.string();
    (void)root.u8();
    const auto members = root.u32();
    (void)root.u64();
    (void)root.u64();
    check(root.u64() == 9 && members == 4, "expected bound preparations");
    for (unsigned i = 0; i < members; ++i)
    {
        (void)root.string();
    }
    (void)root.u32();
    (void)root.u32();
    descriptor.at(root.pos) ^= 1;
    encoder changed;
    changed.u8(2);
    changed.blob(descriptor);
    for (unsigned i = 0; i < members; ++i)
    {
        auto& media = *d.rig.metadata.media[i];
        const auto bytes = unframe(media.read(bank + unit, checkpoint_store::bank_size - unit));
        decoder prep{bytes};
        check(prep.u8() == 1 && prep.blob().size() == descriptor.size() && prep.u32() == i, "wrong preparation");
        encoder updated;
        updated.u8(1);
        updated.blob(descriptor);
        updated.u32(i);
        updated.blob(prep.blob());
        media.overwrite(bank, frame(changed.bytes));
        media.overwrite(bank + unit, frame(updated.bytes));
    }
    const auto before = d.rig.metadata.simulated[0]->write_bytes;
    refused_repair(d, errc::corrupt, "unverified checkpoint reconstruction");
    check(d.rig.metadata.simulated[0]->write_bytes == before, "replaced an uncertified shard");
}

// The device passes the copy readback but loses the repair by the
// time the new mapping is certified. Only a fresh scrub sees the loss.
void lost_repair()
{
    disk d(raid_layout::raid10);
    d.damage();
    std::optional<std::uint64_t> replacement;
    bool damaged = false;
    d.rig.simulated[0]->data.observe_write = [&](auto at, auto)
    {
        if (!replacement)
        {
            replacement = at;
        }
    };
    d.rig.metadata.simulated[0]->observe_write = [&](auto at, auto)
    {
        if (replacement && !damaged && (at == 0 || at == checkpoint_store::bank_size))
        {
            d.rig.media[0]->corrupt(*replacement + 17);
            damaged = true;
        }
    };
    refused_repair(d, errc::corrupt, "write log checkpoint failed verification");
    check(damaged, "missed repair publication");
}

void scrub_fixture(disk& d, bool pending, bool remap)
{
    if (pending)
    {
        logged_session fs(d.members(), "vol", d.logs(), mode::writable, {}, still);
        fs.write(2, unit, byte_buffer(2 * unit, 89));
        std::fill_n(d.expected.begin() + unit, 2 * unit, 89);
        check(fs.drain_step(1, true).carried == 1, "expected a protected forward copy");
    }
    if (remap)
    {
        // A cut after a member advanced its write pointer. The entire
        // committed prefix still verifies, so only remap moves this band.
        d.rig.media[0]->zones.at(d.bands[0]).wp += unit;
        return;
    }
    // At genesis bind prepared both banks. After a step the small
    // checkpoint is inline. Exercise both kinds of incomplete root.
    d.rig.metadata.media[0]->corrupt(current_bank(d) + (pending ? 0 : unit) + 137);
    damage_pages(d, 1, "tauSHORA-native-page");
    damage_pages(d, 2, "tauSHORA-index-page");
    damage_pages(d, 3, "tauSHORA-tail");
    const auto layout = d.rig.metadata.config.layout;
    d.damage(layout == raid_layout::raid5 ? 3 : 0);
    if (layout != raid_layout::raid5)
    {
        d.damage(layout == raid_layout::raid6 ? 3 : 1);
    }
}

void verify_scrub(const disk& d, const disk& original, const write_log::head& head)
{
    rejects([&] { checkpoint_store::assemble(d.rig.metadata.devices, false); });
    for (unsigned i = 0; i < d.legs.size(); ++i)
    {
        const auto bytes = d.legs[i]->size();
        check(d.legs[i]->read(0, bytes) == original.legs[i]->read(0, bytes), "scrub changed log bytes");
    }
    const logged_session fs(d.members(), "vol", d.logs(), mode::read_only);
    const auto s = fs.stats();
    check(
        s.applied == head.floor.lsn && s.committed == head.committed.lsn && s.visible == s.committed
            && s.next_inode == 3,
        "scrub changed replay positions"
    );
    d.verify(fs);
}

void scrub_cuts(raid_layout layout, bool pending, bool remap)
{
    disk base(layout, 2, 5, !pending);
    scrub_fixture(base, pending, remap);
    const auto head = write_log::inspect(base.binding, base.logs()).selected;
    check((head.floor != head.committed) == pending, "wrong log fixture");
    disk control(base, policy::drop_all);
    const auto report = control.repair();
    const auto sites = control.rig.metadata.scheduler->events;
    check(sites && report.resolved() && report.repaired_zones == 1, "missed bound relocation");
    if (remap)
    {
        check(!report.errors, "remap reported a damaged shard");
    }
    else
    {
        check(
            report.repaired_metadata >= 4 && report.repaired_shards == (layout == raid_layout::raid5 ? 1U : 2U),
            "missed bound repair"
        );
        for (const auto kind : {damage_kind::checkpoint_copy, damage_kind::index_page, damage_kind::tail_copy})
        {
            check(report.counts.at(static_cast<std::size_t>(kind)), "missing metadata finding");
        }
    }
    verify_scrub(control, base, head);
    check(control.repair().clean() && sites == control.rig.metadata.scheduler->events, "clean retry issued I/O");
    for (std::size_t site = 0; site < sites; ++site)
    {
        for (auto fault : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
        {
            disk live(base, policy::drop_all);
            auto& scheduler = *live.rig.metadata.scheduler;
            scheduler.plan = fault_plan{site, fault, 127};
            try
            {
                live.repair();
                check(false, "missed bound scrub cut");
            }
            catch (const power_cut_event&)
            {
                check(scheduler.events == site + 1, "wrong bound scrub cut");
            }
            for (auto how : {policy::drop_all, policy::persist_all, policy::prefix, policy::random_subset})
            {
                disk cold(live, how, site * 73 + 11);
                verify_scrub(cold, base, head);
                check(cold.repair().resolved(), "bound scrub retry failed");
                verify_scrub(cold, base, head);
                if (pending)
                {
                    logged_session fs(cold.members(), "vol", cold.logs(), mode::writable, {}, still);
                    fs.audit();
                    fs.drain();
                    cold.verify(fs);
                }
                cold.detach();
            }
        }
    }
    std::cout << "  " << sites << " sites, " << sites * 16 << " bound scrub images "
              << (pending ? "with suffix" : "at genesis") << '\n';
}
} // namespace

void logged_repair_tests()
{
    if (!per_request_durability)
    {
        for (auto layout : repair_layouts)
        {
            repair_reference(layout);
            overlap(layout);
            reset(layout);
            failures(layout);
            damaged_certificate(layout);
        }
        overflow();
    }
}

void logged_repair_cuts(unsigned layout)
{
    if (!per_request_durability)
    {
        cuts(repair_layouts.at(layout), false);
        cuts(repair_layouts.at(layout), true);
    }
}

void logged_scrub_tests()
{
    if (per_request_durability)
    {
        return;
    }
    failing_member();
    inconsistent_preparation();
    lost_repair();
    for (auto layout : repair_layouts)
    {
        lagging_floor(layout);
        disk base(layout, 2, 5, true);
        damage_pages(base, 1, "tauSHORA-native-page");
        const auto before = base.rig.metadata.scheduler->events;
        const auto members = base.members();
        const auto logs = base.logs();
        rejects([&] { write_log_fence::detach(members, "vol", logs); });
        rejects([&] { write_log_fence::repair(members, "other", logs); });
        rejects([&] { write_log_fence::repair(members, "vol", {logs[1], logs[0]}); });
        rejects([&] { write_log_fence::repair(members, "vol", {logs[0], nullptr}); });
        {
            const auto lease = logs[1]->try_acquire_writer();
            rejects([&] { base.repair(); });
        }
        check(before == base.rig.metadata.scheduler->events, "bad binding or lease changed media");
        for (const auto* magic : {"tauSHORA-index-page", "tauSHORA-tail", "tauSHORA-native-page"})
        {
            disk bad(base, policy::drop_all);
            for (unsigned i = 0; i < 4; ++i)
            {
                if (i != 1 || std::string_view(magic) != "tauSHORA-native-page")
                {
                    damage_pages(bad, i, magic);
                }
            }
            rejects([&] { bad.repair(); });
            check(!bad.rig.metadata.scheduler->events, "replaced a lost metadata page");
        }
        disk lost(base, policy::drop_all);
        for (unsigned i = 0; i < 3; ++i)
        {
            lost.damage(i, 1);
        }
        const auto report = lost.repair();
        check(
            report.unrepairable && !report.resolved() && !lost.rig.metadata.scheduler->events,
            "mutated media before checking the last stripe"
        );
        const auto clean = base.repair();
        check(clean.resolved() && clean.repaired_metadata, "bound metadata not replaced");
        base.detach();
        rejects([&] { base.repair(); });
    }
}

void logged_scrub_cuts(unsigned layout, bool remap)
{
    if (!per_request_durability)
    {
        if (remap)
        {
            cuts(repair_layouts.at(layout), false, true);
            cuts(repair_layouts.at(layout), true, true);
        }
        scrub_cuts(repair_layouts.at(layout), false, remap);
        scrub_cuts(repair_layouts.at(layout), true, remap);
    }
}
} // namespace tau::shora::test
