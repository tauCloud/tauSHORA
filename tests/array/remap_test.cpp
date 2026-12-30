// F11 (RFC 0023 5.4, 10.3, S1-13): the background recovery remap. A crash leaves stripes submitted but
// not committed on up to logical_max_active zones; the writable assembly marks them, a job copies them to a
// spare one zone at a time, reads never wait for it, and the first write to such a zone waits for it,
// boosted. No remap fails with no_space while a spare is reserved.
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <array>
#include <chrono>
#include <condition_variable>
#include <thread>

namespace tau::shora::test
{
namespace
{
using namespace std::chrono_literals;

// The rig geometry {512, 32, 28, 2, 4} gives logical_max_active 3, here all of them with uncommitted stripes;
// one physical zone more than logical ones leaves a single reserved spare, on which every remap serializes.
constexpr std::uint32_t logical_zones = 4;
constexpr std::uint32_t dirty_zones = 3;
constexpr std::array<raid_config, 5> remap_layouts{{
    {raid_layout::mirror, 2},
    {raid_layout::raid5, 3},
    {raid_layout::raid6, 4},
    {raid_layout::raid10, 4},
    {raid_layout::stripe, 2},
}};

byte_buffer zone_data(const stripe_array& array, std::uint32_t zone)
{
    const auto report = array.report_zones()[zone];
    return array.read(report.start, static_cast<std::uint32_t>(report.wp - report.start));
}

// Durable images after a crash with stripes submitted but not committed on zones 0..dirty-1 of `logical`,
// and only committed ones on the next `clean` zones; `committed` receives every zone's flushed contents.
native_rig crashed_rig(
    raid_config config,
    std::vector<byte_buffer>& committed,
    std::uint32_t logical = logical_zones,
    std::uint32_t dirty = dirty_zones,
    std::uint32_t clean = 0
)
{
    native_rig rig(config, 512, logical + 1);
    array_options options;
    options.zone_batch_bytes = 1; // batches of one stripe reach the members at once, unflushed
    stripe_array a(rig.metadata.create(), rig.devices, logical, 1024, false, options);
    check(a.journal_layout().reserved_spares == 1, "the F11 geometry reserves one spare");
    const auto stripe = a.stripe_bytes();
    committed.assign(logical, {});
    for (std::uint32_t z = 0; z < dirty + clean; ++z)
    {
        committed[z] = byte_buffer(2 * stripe + 512, static_cast<std::uint8_t>(0x20 + z));
        a.append(z, committed[z]);
        a.manage(z, zone_op::close); // the rig allows two open zones
    }
    a.flush();
    for (std::uint32_t z = 0; z < dirty; ++z)
    {
        if constexpr (per_request_durability)
        {
            // D8 commits every write: the stripe of a write cut before its commit, written behind the array.
            const auto& g = rig.devices[0]->geometry();
            const auto at = std::uint64_t{a.zone_bands()[z]} * g.zone_blocks * g.block_size + std::uint64_t{2048};
            for (const auto& d : rig.devices)
            {
                d->write(at, byte_buffer(1024, 0x77));
                d->flush();
                d->manage_zone(a.zone_bands()[z], zone_op::close); // the rig allows two open zones
            }
        }
        else
        {
            a.append(z, byte_buffer(stripe, static_cast<std::uint8_t>(0x40 + z)));
            a.manage(z, zone_op::close);
        }
    }
    return rig.fork(power_cut_policy::persist_all);
}

std::unique_ptr<stripe_array> assemble(native_rig& rig, const array_options& options = {})
{
    return std::make_unique<stripe_array>(checkpoint_store::assemble(rig.metadata.devices), rig.devices, options);
}

// After the job: every zone holds its contents, takes a write and scrubs clean.
void check_remapped(stripe_array& a, std::vector<byte_buffer> expected, const char* what)
{
    check(a.pending_remaps() == 0, what);
    const auto stripe = a.stripe_bytes();
    for (std::uint32_t z = 0; z < logical_zones; ++z)
    {
        check(zone_data(a, z) == expected[z], "a remap keeps the zone's contents");
        if (z < dirty_zones)
        {
            const byte_buffer more(stripe, static_cast<std::uint8_t>(0x50 + z));
            a.append(z, more);
            a.manage(z, zone_op::close); // the rig allows two open zones
            expected[z].insert(expected[z].end(), more.begin(), more.end());
            check(zone_data(a, z) == expected[z], "a remapped zone takes stripes again");
        }
    }
    a.scrub();
}

// Fails the run (a hang cannot be unwound) unless it ends within its limit.
class watchdog
{
public:
    explicit watchdog(const char* what)
        : thread_(
              [this, what]
              {
                  std::unique_lock lock(mutex_);
                  if (!cv_.wait_for(lock, 30s, [&] { return done_; }))
                  {
                      std::cerr << "FAIL: deadlock: " << what << '\n';
                      std::_Exit(1);
                  }
              }
          )
    {
    }

    watchdog(const watchdog&) = delete;
    watchdog& operator=(const watchdog&) = delete;
    watchdog(watchdog&&) = delete;
    watchdog& operator=(watchdog&&) = delete;

    ~watchdog()
    {
        {
            const std::scoped_lock lock(mutex_);
            done_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool done_ = false;
    std::thread thread_;
};
} // namespace

void native_recovery_remap(unsigned layout)
{
    const auto config = remap_layouts[layout];
    std::vector<byte_buffer> committed;
    const auto base = crashed_rig(config, committed);
    std::size_t scenarios = 0;
    {
        native_rig rig(base);
        auto a = assemble(rig);
        auto expected = committed;
        check(a->pending_remaps() == dirty_zones, "the assembly marks every zone with uncommitted stripes");
        const auto bands = a->zone_bands();
        const auto stripe = a->stripe_bytes();
        check(!a->step_remap(1024), "one quantum leaves the job copying zone 0");
        // Reads are never blocked: the old band serves them while the job holds its zone busy mid-copy.
        {
            const watchdog guard("a read waits for a zone the job holds between quanta");
            for (std::uint32_t z = 0; z < logical_zones; ++z)
            {
                check(zone_data(*a, z) == expected[z], "reads are served from the old band");
            }
        }
        check(
            a->pending_remaps() == dirty_zones && a->zone_bands() == bands,
            "a read neither waits for nor runs a remap"
        );
        // The first write to a waiting zone: the job's zone 0 completes, then this one, ahead of zone 1.
        const byte_buffer more(stripe, 0x70);
        a->append(dirty_zones - 1, more);
        a->manage(dirty_zones - 1, zone_op::close);
        expected[dirty_zones - 1].insert(expected[dirty_zones - 1].end(), more.begin(), more.end());
        const auto after = a->zone_bands();
        check(
            a->concurrency_stats().remap_waits == 1 && a->concurrency_stats().remaps == 2 && a->pending_remaps() == 1
                && after[0] != bands[0] && after[1] == bands[1] && after[2] != bands[2],
            "the first write boosts its zone and waits for it"
        );
        while (!a->step_remap())
        {
        }
        check_remapped(*a, expected, "the job remaps every zone without no_space");
        a->close();
    }
    // A first band while the job holds the only reserved spare, with one band left: the spare in use is not
    // withheld twice, and the job's next zone still finds one once this one is installed.
    {
        std::vector<byte_buffer> contents;
        const auto spare = crashed_rig(config, contents, 3, 2);
        native_rig rig(spare);
        auto a = assemble(rig);
        check(!a->step_remap(1024), "the job holds the spare");
        const byte_buffer first(a->stripe_bytes(), 0x60);
        a->append(2, first);
        check(zone_data(*a, 2) == first, "a first band during a remap");
        while (!a->step_remap())
        {
        }
        check(
            a->pending_remaps() == 0 && zone_data(*a, 0) == contents[0] && zone_data(*a, 1) == contents[1],
            "no no_space"
        );
        a->close();
    }
    // Cuts at every event of the job, and an I/O error: the durable state still assembles, holds every zone's
    // contents, and a new job completes from it.
    // Split each band across two writes to cut unflushed scratch between turns.
    for (auto model : {native_rig::pointer_model::durable_at_submit, native_rig::pointer_model::follows_data})
    {
        native_rig seed(base);
        seed.pointers = model;
        std::size_t before = 0;
        std::size_t after = 0;
        std::vector<std::uint32_t> bands;
        {
            native_rig control(seed);
            auto a = assemble(control);
            bands = a->zone_bands();
            before = control.metadata.scheduler->events;
            while (!a->step_remap(1024))
            {
            }
            after = control.metadata.scheduler->events;
        }
        check(after > before, "the job does I/O");
        for (const auto fault :
             {fault_kind::crash_before,
              fault_kind::crash_after,
              fault_kind::torn,
              fault_kind::dropped,
              fault_kind::io_error})
        {
            for (auto point = before; point < after; ++point)
            {
                native_rig cut(seed);
                {
                    auto a = assemble(cut);
                    cut.metadata.scheduler->plan = fault_plan{point, fault, 511};
                    try
                    {
                        while (!a->step_remap(1024))
                        {
                        }
                    }
                    catch (const power_cut_event&)
                    {
                    }
                    catch (const error& e)
                    {
                        check(e.code == errc::io, "a remap fails only with the injected fault");
                    }
                }
                native_rig recovered(cut);
                auto a = assemble(recovered);
                // A zone whose install committed before the cut is on its new, aligned band and unmarked; any other
                // is still on its old band and marked again.
                std::vector<std::uint32_t> marked;
                const auto now = a->zone_bands();
                for (std::uint32_t z = 0; z < logical_zones; ++z)
                {
                    check(zone_data(*a, z) == committed[z], "a cut remap loses nothing");
                    if (z < dirty_zones && now[z] == bands[z])
                    {
                        marked.push_back(z);
                    }
                }
                check(
                    a->remap_zones() == marked && a->pending_remaps() == marked.size(),
                    "exactly the zones not installed before the cut wait for a remap"
                );
                while (!a->step_remap(1024))
                {
                }
                check_remapped(*a, committed, "the job completes after a cut");
                ++scenarios;
            }
        }
    }
    std::cout << "  " << scenarios << " recovery remap cut scenarios\n";
}

void native_recovery_remap_threaded()
{
    std::vector<byte_buffer> committed;
    const auto base = crashed_rig(layouts[1], committed);
    native_rig rig(base);
    std::mutex mutex;
    std::condition_variable cv;
    bool held = false;
    bool released = false;
    std::vector<std::uint64_t> order; // the zones the job copied, in order of their first quantum
    array_options options;
    options.threads = 1;
    options.test_hook = [&](const char* point, std::uint64_t zone)
    {
        if (std::string_view(point) != "remap.copied")
        {
            return false;
        }
        std::unique_lock lock(mutex);
        if (order.empty() || order.back() != zone)
        {
            order.push_back(zone);
        }
        if (zone == 0)
        {
            held = true;
            cv.notify_all();
            cv.wait(lock, [&] { return released; });
        }
        return false;
    };
    auto a = assemble(rig, options);
    const auto stripe = a->stripe_bytes();
    {
        const watchdog guard("the commit thread starts the job");
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] { return held; });
    }
    {
        // The commit thread holds the job mid-copy of zone 0: reads go on.
        const watchdog guard("a read waits for the remap job");
        for (std::uint32_t z = 0; z < logical_zones; ++z)
        {
            check(zone_data(*a, z) == committed[z], "reads are served while the job copies");
        }
    }
    check(a->pending_remaps() == dirty_zones, "the job is still copying zone 0");
    const byte_buffer more(stripe, 0x70);
    std::thread writer(
        [&]
        {
            a->append(2, more);
            a->manage(2, zone_op::close);
        }
    );
    {
        const watchdog guard("the write announces its wait");
        while (a->concurrency_stats().remap_waits == 0)
        {
            std::this_thread::sleep_for(1ms);
        }
    }
    {
        const std::scoped_lock lock(mutex);
        released = true;
    }
    cv.notify_all();
    {
        const watchdog guard("the boosted write completes");
        writer.join();
        while (a->pending_remaps() != 0)
        {
            std::this_thread::sleep_for(1ms);
        }
    }
    {
        const std::scoped_lock lock(mutex);
        check(order == std::vector<std::uint64_t>{0, 2, 1}, "the written zone goes to the front of the job");
    }
    committed[2].insert(committed[2].end(), more.begin(), more.end());
    check_remapped(*a, committed, "the commit thread remaps every zone");
    a->close();
}
} // namespace tau::shora::test

namespace tau::shora::test
{
namespace
{
// Wraps the rig's members so a test can make every read of them fail its CRC.
std::vector<std::shared_ptr<native_io_counts>> wrap_reads(auto& rig)
{
    std::vector<std::shared_ptr<native_io_counts>> counts;
    for (auto& d : rig.devices)
    {
        counts.push_back(std::make_shared<native_io_counts>());
        d = std::make_shared<counted_zoned_device>(d, counts.back());
    }
    return counts;
}

void unreadable(const std::vector<std::shared_ptr<native_io_counts>>& counts, bool on)
{
    for (const auto& c : counts)
    {
        c->bad_shard = on;
    }
}

template <class F>
bool fails(F&& f)
{
    try
    {
        f();
    }
    catch (const error&)
    {
        return true;
    }
    return false;
}

// A physically full zone with its last stripe uncommitted needs recovery.
// A logically full zone can only be moved by an explicit repair or relocation.
void remap_commands(bool recovery)
{
    constexpr std::size_t stripes = 4096;
    constexpr auto unit = 4_KiB;
    v9_rig rig({raid_layout::raid10, 4}, 6, 64_MiB, {4096, stripes, stripes, 0, 0});
    const auto sealed = stripes - (recovery ? 1 : 0);
    std::uint32_t old = 0;
    {
        auto array = rig.create(4, unit);
        for (std::size_t first = 0; first < sealed; first += 128)
        {
            array->append(0, byte_buffer(std::min<std::size_t>(128, sealed - first) * array->stripe_bytes(), 43));
        }
        array->close();
        old = array->zone_bands()[0];
    }
    if (recovery)
    {
        for (auto& member : rig.devices)
        {
            member->write((old * stripes + sealed) * unit, byte_buffer(unit, 97));
        }
    }
    rig.restart();
    const auto counts = wrap_reads(rig);
    auto array = rig.open();
    check(array->pending_remaps() == (recovery ? 1U : 0U), "wrong recovery mark");
    std::size_t writes = 0;
    for (const auto& lane : counts)
    {
        *lane = {};
        lane->before_write = [&] { ++writes; };
        lane->trace_read = [&](std::uint64_t offset, std::size_t)
        {
            if (offset / (stripes * unit) != old)
            {
                check(
                    std::ranges::all_of(
                        counts,
                        [&](const auto& member)
                        { return member->written == sealed * unit && member->data_flushes == 1; }
                    ),
                    "scratch read before the band barrier"
                );
            }
        };
    }
    if (recovery)
    {
        while (!array->step_remap())
        {
        }
    }
    else
    {
        array->repair_zone(0);
    }
    std::size_t reads = 0;
    std::size_t flushes = 0;
    std::size_t management = 0;
    for (const auto& lane : counts)
    {
        lane->trace_read = {};
        reads += lane->reads;
        flushes += lane->data_flushes;
        management += lane->commands;
        check(lane->written == sealed * unit, "relocation copied beyond the sealed prefix");
        check(lane->read == 3 * sealed * unit && lane->largest == 1_MiB, "incomplete relocation verification");
    }
    std::cout << sealed << " stripes, " << writes << " writes, " << reads << " reads, " << flushes << " flushes, "
              << management << " zone commands\n";
    check(array->zone_bands()[0] != old, "relocation did not install");
    check(writes == 64 && reads == 192 && flushes == 4 && management <= 68, "per-stripe relocation I/O");
    array->scrub();
    if (recovery)
    {
        return;
    }
    // Rebalance and repairing scrub also copy to disposable scratch.
    // Scrub charges just one stripe on the first turn, then whole runs.
    for (auto kind : {stripe_maintenance_kind::rebalance, stripe_maintenance_kind::scrub})
    {
        old = array->zone_bands()[0];
        const bool repair = kind == stripe_maintenance_kind::scrub;
        if (repair)
        {
            rig.media[0]->corrupt(old * stripes * unit + 17);
        }
        array->begin_maintenance(kind, repair ? 1U << 20 : 0);
        writes = 0;
        for (const auto& lane : counts)
        {
            *lane = {};
            lane->before_write = [&] { ++writes; };
        }
        while (array->maintenance_status())
        {
            std::this_thread::sleep_for(array->maintenance_delay());
            array->step_maintenance(1_MiB);
        }
        check(array->zone_bands()[0] != old && writes == (repair ? 68U : 64U), "unbatched maintenance copy");
        for (const auto& lane : counts)
        {
            check(
                lane->data_flushes == 1 && lane->reads <= 65 && lane->written == sealed * unit,
                "per-stripe maintenance I/O"
            );
        }
        array->scrub();
    }
}

using zones = std::vector<std::uint32_t>;
} // namespace

void native_recovery_remap_faults()
{
    remap_commands(false);
    remap_commands(true);
    const raid_config raid5{raid_layout::raid5, 3};
    // Finding 1: a source or verify read that fails ends its zone, not the array. Reads go on, the job
    // remaps the other zones, the zone's writes and opens fail until a reset, and tick() does not throw.
    for (const auto config : {raid_config{raid_layout::mirror, 2}, raid5})
    {
        for (const bool verify : {false, true})
        {
            std::vector<byte_buffer> committed;
            native_rig rig(crashed_rig(config, committed));
            const auto counts = wrap_reads(rig);
            auto a = assemble(rig);
            if (verify)
            {
                check(!a->step_remap(), "the first quantum copies zone 0");
            }
            unreadable(counts, true);
            (void)a->step_remap();
            unreadable(counts, false);
            check(a->remap_zones() == zones{1, 2} && a->pending_remaps() == 2, "an unreadable stripe fails its zone");
            a->tick();
            for (std::uint32_t z = 0; z < logical_zones; ++z)
            {
                check(zone_data(*a, z) == committed[z], "reads go on after a failed copy");
            }
            while (!a->step_remap())
            {
            }
            check(a->concurrency_stats().remaps == 2, "the job remaps the other zones");
            const byte_buffer more(a->stripe_bytes(), 0x31);
            check(fails([&] { a->append(0, more); }), "a write to the failed zone fails");
            check(fails([&] { a->manage(0, zone_op::open); }), "an open of the failed zone fails");
            a->manage(0, zone_op::reset);
            a->append(0, more);
            a->manage(0, zone_op::close);
            check(zone_data(*a, 0) == more, "a reset clears the failure");
            committed[0] = more;
            check_remapped(*a, committed, "the array stays writable");
            a->close();
        }
    }
    // 4.6 step 6: a member behind (its shard of the zone lost and partly rewritten) or finished marks the zone;
    // RAID5 reconstructs it, RAID0 cannot and fails the zone alone.
    for (const auto config : {raid5, raid_config{raid_layout::stripe, 2}})
    {
        native_rig rig(config, 512, logical_zones + 1);
        std::vector<byte_buffer> committed(logical_zones);
        std::vector<std::uint32_t> bands;
        {
            stripe_array a(rig.metadata.create(), rig.devices, logical_zones, 1024);
            for (std::uint32_t z = 0; z < 3; ++z)
            {
                committed[z] = byte_buffer(2 * a.stripe_bytes() + 512, static_cast<std::uint8_t>(0x20 + z));
                a.append(z, committed[z]);
                a.manage(z, zone_op::close);
            }
            bands = a.zone_bands();
            a.close();
        }
        const auto& g = rig.devices[0]->geometry();
        rig.devices[0]->manage_zone(bands[0], zone_op::reset);
        rig.devices[0]->write(std::uint64_t{bands[0]} * g.zone_blocks * g.block_size, byte_buffer(1024, 0xEE));
        rig.devices[0]->manage_zone(bands[0], zone_op::close);
        rig.devices[1]->manage_zone(bands[1], zone_op::finish);
        auto a = assemble(rig);
        check(a->remap_zones() == zones{0, 1}, "a member behind or finished marks its zone");
        while (!a->step_remap())
        {
        }
        a->tick();
        if (config.layout == raid_layout::stripe)
        {
            check(a->concurrency_stats().remaps == 1, "RAID0 cannot rebuild the lost shard: the zone fails alone");
            check(fails([&] { a->append(0, committed[0]); }), "its writes fail");
            a->manage(0, zone_op::reset);
            committed[0].clear();
        }
        check_remapped(*a, committed, "behind and finished members are remapped");
        a->close();
    }
    // Finding 3: zone operations on marked zones. Open and close keep the mark; a reset or finish drops it
    // without a copy, and abandons the job's copy of a zone it holds.
    {
        std::vector<byte_buffer> committed;
        native_rig rig(crashed_rig(raid5, committed));
        auto a = assemble(rig);
        check(!a->step_remap(1024), "the job holds zone 0");
        a->manage(1, zone_op::open);
        a->manage(1, zone_op::close);
        check(a->remap_zones() == zones{0, 1, 2}, "open and close keep the mark");
        a->manage(1, zone_op::reset);
        check(a->remap_zones() == zones{0, 2}, "a reset drops the mark");
        a->manage(0, zone_op::reset);
        check(a->remap_zones() == zones{2} && zone_data(*a, 0).empty(), "a reset abandons the job's copy");
        a->manage(2, zone_op::finish);
        const auto finished = zone_data(*a, 2);
        check(
            a->remap_zones().empty() && a->concurrency_stats().remaps == 0
                && std::equal(committed[2].begin(), committed[2].end(), finished.begin())
                && a->report_zones()[2].state == zone_state::full,
            "a finish needs no copy"
        );
        a->manage(2, zone_op::reset);
        for (std::uint32_t z = 0; z < 3; ++z)
        {
            committed[z].clear();
        }
        a->scrub();
        a->close();
        a.reset();
        auto again = assemble(rig);
        check(again->remap_zones().empty(), "nothing is marked after a clean close");
        check_remapped(*again, committed, "reset zones take new bands");
    }
    // A band moved between two quanta: repair remaps the zone the job copies, which abandons the job's copy;
    // maintenance waits while the job holds a zone, and the job drops maintenance scratch.
    {
        std::vector<byte_buffer> committed;
        native_rig rig(crashed_rig(raid5, committed));
        auto a = assemble(rig);
        const auto band = a->zone_bands()[0];
        a->begin_maintenance(stripe_maintenance_kind::rebalance);
        check(!a->step_remap(1024), "the job holds zone 0");
        check(!a->step_maintenance(1024) && a->maintenance_status()->zone == 0, "maintenance waits for the job");
        a->repair_zone(0);
        check(a->zone_bands()[0] != band && a->remap_zones() == zones{1, 2}, "a repair remaps zone 0 itself");
        a->cancel_maintenance();
        while (!a->step_remap())
        {
        }
        check(a->concurrency_stats().remaps == 2, "the job goes on with the other zones");
        check_remapped(*a, committed, "the job restarts after a band change");
        a->close();
    }
    // An inline caller that loops on step_maintenance while the remap job holds a zone drives the job itself,
    // so the loop ends (apps/shora `maintenance`).
    {
        std::vector<byte_buffer> committed;
        native_rig rig(crashed_rig(raid5, committed));
        auto a = assemble(rig);
        check(!a->step_remap(1024), "the job holds zone 0");
        a->begin_maintenance(stripe_maintenance_kind::rebalance);
        unsigned steps = 0;
        while (a->maintenance_status() && !a->step_maintenance(1024))
        {
            if (++steps > 10000)
            {
                check(false, "a maintenance loop blocked by the remap job ends");
            }
        }
        check(!a->maintenance_status(), "maintenance completes");
        while (!a->step_remap())
        {
        }
        check_remapped(*a, committed, "the zones survive maintenance and the job");
        a->close();
    }
    // Finding 2 and members changing between quanta: a replacement makes the array not writable, so the job
    // gives its zone and spare back; J5c marks only the zones ahead, not every zone the new member lacks.
    {
        std::vector<byte_buffer> committed;
        native_replacement_rig rr(crashed_rig(raid5, committed, logical_zones, 1, 1));
        stripe_array a(checkpoint_store::assemble(rr.base.metadata.devices), rr.base.devices);
        check(a.remap_zones() == zones{0}, "the zone ahead is marked");
        check(!a.step_remap(1024), "the job holds zone 0");
        a.begin_replacement(rr.replacements);
        check(!a.step_remap() && !a.writable(), "the job waits while the array cannot write");
        while (!a.writable())
        {
            (void)a.step_rebuild(1024);
        }
        check(a.remap_zones() == zones{0}, "J5c skips the pending rebuild target");
        finish_native_rebuild(a);
        while (!a.step_remap())
        {
        }
        check_remapped(a, committed, "the job completes after a replacement");
        a.close();
    }
}

// A read held after its snapshot (S1-15: no lock across its member I/O) while the job copies its zone and
// installs the new band: the install no longer waits for the read, the read's pin keeps the old band from
// being reclaimed under it (B1), and the read is redone against the new band.
void native_remap_read_race()
{
    for (const auto config : {raid_config{raid_layout::raid5, 3}, raid_config{raid_layout::raid10, 4}})
    {
        std::vector<byte_buffer> committed;
        auto rig = crashed_rig(config, committed, logical_zones, 1);
        std::mutex mutex;
        std::condition_variable cv;
        bool armed = true;
        bool held = false;
        bool go = false;
        array_options options;
        options.test_hook = [&](const char* point, std::uint64_t)
        {
            std::unique_lock lock(mutex);
            if (armed && std::string_view(point) == "read.issued")
            {
                armed = false;
                held = true;
                cv.notify_all();
                cv.wait(lock, [&] { return go; });
            }
            return false;
        };
        auto a = assemble(rig, options);
        check(a->pending_remaps() == 1, "one zone waits for its remap");
        const auto old = a->zone_bands()[0];
        byte_buffer seen;
        std::thread reader([&] { seen = zone_data(*a, 0); });
        {
            std::unique_lock lock(mutex);
            check(cv.wait_for(lock, 30s, [&] { return held; }), "the read is held after its snapshot");
        }
        for (int step = 0; !a->step_remap(); ++step)
        {
            check(step < 1000, "the remap job ends");
        }
        check(a->zone_bands()[0] != old, "the remap installed a new band under the held read");
        check(rig.devices[0]->report_zone(old).wp != 0, "B1: the band the read pinned is not reset under it");
        {
            const std::scoped_lock lock(mutex);
            go = true;
            cv.notify_all();
        }
        reader.join();
        check(seen == committed[0], "a read racing a remap install returns the zone's bytes");
        check(a->read_stats().retries >= 1, "the read is redone against the new band");
        check_remapped(*a, committed, "the remapped zones read back and take writes");
    }
}
} // namespace tau::shora::test
