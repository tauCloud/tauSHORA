// RAID partial stripes. A scratch device can disappear after any operation.
// Every durable state must assemble from the member images alone.
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

#include <future>
#include <semaphore>

namespace tau::shora::test
{
namespace
{
constexpr auto page = 4_KiB;

struct scratch
{
    std::shared_ptr<media_image> image;
    std::shared_ptr<memory_device> device;

    explicit scratch(std::size_t bytes = 16 * page, const char* name = "scratch")
        : image(std::make_shared<media_image>(name, bytes))
        , device(std::make_shared<memory_device>(image, std::make_shared<simulation_scheduler>()))
    {
    }

    array_options options() const
    {
        array_options o;
        o.stripe_stage = device;
        o.staging_interval = std::chrono::hours(1);
        o.commit_interval = std::chrono::hours(1);
        return o;
    }
};

using contents = std::array<byte_buffer, 2>;

contents read_zones(const stripe_array& array)
{
    const auto reports = array.report_zones();
    contents actual;
    for (std::size_t z = 0; z < actual.size(); ++z)
    {
        const auto& r = reports.at(z);
        actual[z] = array.read(r.start, static_cast<std::uint32_t>(r.wp - r.start));
    }
    return actual;
}

contents replay(const native_rig& rig, const std::set<std::uint32_t>& missing = {})
{
    // Freeze before copying durable images when the commit worker is live.
    auto cut = [&]
    {
        const std::scoped_lock lock(rig.metadata.scheduler->mutex);
        return native_rig(rig);
    }();
    cut.restart(missing);
    stripe_array recovered(checkpoint_store::assemble(cut.metadata.devices, false), cut.devices);
    return read_zones(recovered);
}

void stage_options()
{
    native_rig rig({raid_layout::raid10, 4});
    {
        stripe_array created(rig.metadata.create(), rig.devices, 2, page);
        created.close();
    }
    auto reject = [&](const scratch& tier, errc code)
    {
        try
        {
            stripe_array a(checkpoint_store::assemble(rig.metadata.devices), rig.devices, tier.options());
        }
        catch (const error& e)
        {
            check(e.code == code, "wrong error for an invalid stripe stage");
            return;
        }
        check(false, "assembly accepted an invalid stripe stage");
    };
    reject(scratch(page - 1), errc::invalid);
    reject(scratch(page + 1), errc::invalid);
    reject(scratch(page, "disk-0"), errc::invalid);
    const scratch tier(page, "replacement-0");
    auto holder = tier.device->try_acquire_writer();
    reject(tier, errc::resource);
    holder.reset();
    {
        stripe_array a(checkpoint_store::assemble(rig.metadata.devices), rig.devices, tier.options());
        check(!tier.device->try_acquire_writer(), "stage lease lasts until array destruction");
        native_replacement_rig candidate(rig);
        rejects([&] { a.begin_replacement(candidate.replacements); }); // scratch ID cannot become a member
    }
    check(tier.device->try_acquire_writer() != nullptr, "array destruction releases the scratch lease");
    rig.restart({0});
    reject(scratch(page, "disk-0"), errc::invalid); // absent but still a member
}

// A patch on scratch storage still goes into the next journal commit,
// so it must hold back writers like one kept in memory.
void staged_pressure()
{
    if constexpr (per_request_durability)
    {
        return;
    }
    native_rig rig({raid_layout::raid10, 4}, 4096);
    const scratch tier;
    auto options = tier.options();
    options.commit_hard_bytes = page;
    stripe_array a(rig.metadata.create(), rig.devices, 2, page, false, options);
    const byte_buffer tail(page, 23);
    a.append(0, tail);
    const auto first = a.concurrency_stats();
    check(first.stripe_staged_bytes == page && !first.budget_waits, "the first patch fits the journal budget");
    a.append(1, tail);
    check(a.concurrency_stats().budget_waits == 1, "a staged patch counts as pending journal state");
    check(replay(rig)[0] == tail, "the wait committed the staged patch");
}

void stage_contract(raid_config config)
{
    native_rig rig(config, 4096);
    const scratch tier;
    contents expected;
    {
        stripe_array a(rig.metadata.create(), rig.devices, 2, page, false, tier.options());
        const byte_buffer whole(a.stripe_bytes(), 17);
        a.append(0, whole);
        expected[0] = whole;
        a.flush();
        const auto full = a.concurrency_stats();
        check(!full.stripe_stage_writes, "an aligned stripe never enters the partial-stripe cache");
        const byte_buffer tail(page, 19);
        a.append(1, tail);
        expected[1] = tail;
        check(read_zones(a) == expected, "a pending tail is immediately readable");
        if constexpr (!per_request_durability)
        {
            const auto s = a.concurrency_stats();
            check(s.stripe_bypass_bytes >= whole.size(), "sealed bytes counted as bypass");
            check(
                s.stripe_staged_bytes == page && s.stripe_stage_used_bytes == page,
                "pending patch occupies one page"
            );
            check(replay(rig)[1].empty(), "a scratch write makes no promise of HDD durability");
        }
        a.flush();
        check(replay(rig) == expected, "FLUSH protects the unsealed tail with no scratch device");
        const auto flushed = a.concurrency_stats();
        check(flushed.stripe_stage_used_bytes == 0, "FLUSH releases stage slots");
        if constexpr (!per_request_durability)
        {
            check(flushed.stripe_stage_reads > 0, "journal commit read back the staged patch");
        }
        a.append(0, tail);
        expected[0].insert(expected[0].end(), tail.begin(), tail.end());
        const auto writes = a.concurrency_stats().stripe_stage_writes;
        a.append(1, tail, true);
        expected[1].insert(expected[1].end(), tail.begin(), tail.end());
        check(a.concurrency_stats().stripe_stage_writes == writes, "FUA bypasses scratch");
        check(replay(rig) == expected, "FUA covers the other zone's earlier tail");
        if constexpr (per_request_durability)
        {
            check(writes == 0, "D8 keeps every write off scratch");
        }
        if (config.parity())
        {
            const std::set<std::uint32_t> loss = config.parity() == 2 ? std::set{0U, 1U} : std::set{0U};
            check(replay(rig, loss) == expected, "HDD journal survives cache loss plus member loss");
        }
        a.append(0, tail);
        a.manage(0, zone_op::reset);
        expected[0].clear();
        a.append(0, byte_buffer(page, 41));
        expected[0] = byte_buffer(page, 41);
        a.checkpoint();
        check(a.concurrency_stats().stripe_stage_used_bytes == 0, "reset and checkpoint release stage slots");
        check(replay(rig) == expected, "reused slots do not resurrect a reset generation");
        a.append(0, tail);
        if constexpr (per_request_durability)
        {
            expected[0].insert(expected[0].end(), tail.begin(), tail.end());
        }
    }
    // Leave stale bytes on scratch, including a newer patch than the HDD journal.
    tier.device->power_cut(power_cut_policy::persist_all);
    rig.restart();
    stripe_array reopened(checkpoint_store::assemble(rig.metadata.devices), rig.devices, tier.options());
    check(read_zones(reopened) == expected, "a stale stage cannot extend recovered data");
    check(!reopened.concurrency_stats().stripe_stage_reads, "assembly never consults stage records");
}

enum class damage
{
    offline_before,
    offline_after,
    corrupt,
    lost
};

void damaged_stage(raid_config config, damage kind)
{
    native_rig rig(config);
    const scratch tier;
    stripe_array a(rig.metadata.create(), rig.devices, 2, page, false, tier.options());
    contents expected;
    if (kind == damage::offline_before)
    {
        tier.image->online = false;
    }
    expected[0] = byte_buffer(page, 0x41);
    a.append(0, expected[0]);
    if (kind == damage::offline_after)
    {
        tier.image->online = false;
    }
    else if (kind == damage::corrupt)
    {
        tier.device->power_cut(power_cut_policy::persist_all);
        for (auto& byte : tier.image->bytes)
        {
            byte ^= 1;
        }
    }
    else if (kind == damage::lost)
    {
        tier.device->power_cut(power_cut_policy::drop_all);
    }
    check(read_zones(a) == expected, "lost scratch never changes live reads");
    a.flush();
    const auto stats = a.concurrency_stats();
    const bool unreadable = kind == damage::offline_before || kind == damage::offline_after;
    check(unreadable ? stats.stripe_stage_errors > 0 : stats.stripe_stage_corrupt > 0, "detect bad stage");
    check(!stats.stripe_stage_used_bytes, "failed stage leaves no slots allocated");
    tier.image->online = true;
    expected[1] = byte_buffer(512, 0x83);
    a.append(1, expected[1]);
    a.flush();
    check(a.concurrency_stats().stripe_stage_writes == stats.stripe_stage_writes, "failed stage remains disabled");
    check(replay(rig) == expected, "journal uses correct patch after stage failure");
}

void stage_drains(raid_config config, bool pressure, bool threaded)
{
    native_rig rig(config, 4096);
    const scratch tier(pressure ? page : 16 * page);
    auto options = tier.options();
    options.threads = threaded ? 1 : 0;
    if (!pressure)
    {
        options.staging_interval = std::chrono::milliseconds(10);
    }
    stripe_array a(rig.metadata.create(), rig.devices, 2, page, false, options);
    contents expected;
    expected[0] = byte_buffer(page, 9);
    a.append(0, expected[0]);
    if (pressure)
    {
        expected[1] = byte_buffer(page, 7);
        a.append(1, expected[1]);
    }
    if (!threaded)
    {
        if (!pressure)
        {
            std::this_thread::sleep_for(options.staging_interval);
        }
        a.tick();
    }
    else
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline)
        {
            const auto s = a.concurrency_stats();
            if (s.journal_transactions && !s.stripe_stage_used_bytes && replay(rig) == expected)
            {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    const auto s = a.concurrency_stats();
    check(pressure ? s.stripe_pressure_drains > 0 : s.stripe_timed_drains > 0, "stage drain trigger accounted");
    check(s.stripe_stage_peak_bytes == page && !s.stripe_stage_used_bytes, "stage slots bounded and recycled");
    check(replay(rig) == expected, "drain makes outstanding patches durable without a caller FLUSH");
}

// Stop the first scratch write or readback inside the adapter. A timeout
// releases even a regressed implementation, so the test can report the stall.
struct slow_stage final : storage_device
{
    scratch backing;
    bool stop_read;
    mutable std::binary_semaphore entered{0}, resume{0};
    mutable std::atomic<bool> stopped = false;
    mutable bool timed_out = false;

    explicit slow_stage(bool readback)
        : stop_read(readback)
    {
    }

    void pause_once(bool reading) const
    {
        if (reading == stop_read && !stopped.exchange(true))
        {
            entered.release();
            timed_out = !resume.try_acquire_for(std::chrono::seconds(5));
        }
    }

    const std::string& identity() const override
    {
        return backing.device->identity();
    }

    std::uint64_t size() const override
    {
        return backing.device->size();
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const override
    {
        pause_once(true);
        return backing.device->read(offset, length);
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> data) override
    {
        pause_once(false);
        backing.device->write(offset, data);
    }

    void flush() override
    {
        backing.device->flush();
    }
};

void stage_overlap(bool readback)
{
    native_rig rig({raid_layout::raid10, 4});
    auto stage = std::make_shared<slow_stage>(readback);
    array_options options;
    options.stripe_stage = stage;
    stripe_array a(rig.metadata.create(), rig.devices, 2, page, false, options);
    const byte_buffer first(512, 42);
    const byte_buffer second(512, 91);
    if (readback)
    {
        a.append(0, first);
    }
    auto request = std::async(
        std::launch::async,
        [&]
        {
            if (readback)
            {
                a.flush();
            }
            else
            {
                a.append(0, first);
            }
        }
    );
    check(stage->entered.try_acquire_for(std::chrono::seconds(5)), "blocked scratch operation did not start");
    check(a.read(0, 1) == first, "in-flight scratch I/O does not hide the live tail");
    a.append(0, second);
    check(a.read(1, 1) == second, "second append visible during the prior patch's I/O");
    check(a.concurrency_stats().stripe_stage_busy > 0, "contended scratch uses RAM");
    if (!readback)
    {
        a.flush();
        // The stalled write still owns its page, even though its transaction
        // reached HDD from RAM. A subsequent patch needs a different slot.
        a.append(0, byte_buffer(512, 29));
        check(a.concurrency_stats().stripe_stage_used_bytes == 2 * page, "late transfer retains its slot");
    }
    stage->resume.release();
    request.get();
    check(!stage->timed_out, "scratch I/O blocked foreground work on the same zone");
    contents expected;
    expected[0] = first;
    if (readback)
    {
        check(replay(rig) == expected, "first FLUSH captures only its own tail");
    }
    expected[0].insert(expected[0].end(), second.begin(), second.end());
    if (!readback)
    {
        check(replay(rig) == expected, "FLUSH during an outstanding stage write uses the current read view");
        expected[0].insert(expected[0].end(), 512, 29);
    }
    a.flush();
    check(replay(rig) == expected, "overlap leaves the next journal patch intact");
    check(!a.concurrency_stats().stripe_stage_used_bytes, "overlapping commits release all slots");
}

void large_patch()
{
    native_rig rig({raid_layout::stripe, 4});
    for (auto& image : rig.media)
    {
        image = std::make_shared<zoned_media_image>(image->data->identity, physical_geometry{512, 512, 512, 0, 0}, 4);
    }
    rig.restart();
    const scratch tier(512_KiB);
    stripe_array a(rig.metadata.create(), rig.devices, 2, 128_KiB, false, tier.options());
    contents expected;
    for (unsigned i = 0; i < 1023; ++i)
    {
        expected[0].insert(expected[0].end(), 512, static_cast<std::uint8_t>(i % 251 + 1));
    }
    a.append(0, expected[0]);
    const auto padded = tier.device->read(0, 512_KiB);
    auto wire = expected[0];
    wire.resize(512_KiB);
    check(padded == wire, "large stage writes cross 64 KiB boundaries with zero-filled padding");
    a.flush();
    const auto s = a.concurrency_stats();
    check(s.stripe_stage_reads == 8 && s.stripe_stage_writes == 8, "large patch splits at 64 KiB");
    check(!s.stripe_stage_corrupt && !s.stripe_stage_errors, "large patch verified without fallback");
    check(replay(rig) == expected, "last partial page recovered at the 512 KiB stripe limit");
}

// Losing a second page mid-patch must reconstruct the entire pending delta
// after an earlier FLUSH, even if the zone has several older committed bytes.
void patch_growth()
{
    native_rig rig({raid_layout::raid5, 4});
    const scratch tier(page);
    tier.device->write(0, byte_buffer(page, 0xa5));
    stripe_array a(rig.metadata.create(), rig.devices, 2, page, false, tier.options());
    contents expected;
    for (std::uint8_t i = 1; i <= 11; ++i)
    {
        a.append(0, byte_buffer(512, i));
        expected[0].insert(expected[0].end(), 512, i);
        if (i <= 2)
        {
            byte_buffer wire(page);
            std::ranges::copy(expected[0], wire.begin());
            check(tier.device->read(0, page) == wire, "short stage rewrites clear unused bytes in a stale slot");
        }
        if (i == 2)
        {
            a.flush();
        }
    }
    check(!a.concurrency_stats().stripe_stage_used_bytes, "oversized patch releases its original page");
    a.tick();
    check(replay(rig) == expected, "pressure preserves earlier bytes of a partially staged patch");
    a.append(0, byte_buffer(512, 12));
    a.append(0, byte_buffer(512, 13), true);
    expected[0].insert(expected[0].end(), 512, 12);
    expected[0].insert(expected[0].end(), 512, 13);
    check(replay(rig) == expected, "same-zone FUA includes the preceding staged bytes");
}

// The deterministic member scheduler covers every write pointer, data write,
// flush, journal FUA and checkpoint publication. Scratch has its own scheduler
// and is discarded at every cut. Each step below has one durability boundary.
std::size_t cut_trace(raid_config config, std::optional<std::size_t> point)
{
    native_rig rig(config);
    auto& scheduler = *rig.metadata.scheduler;
    const scratch tier;
    contents durable;
    contents next;
    std::size_t first = 0;
    bool interrupted = false;
    constexpr std::array faults{
        fault_kind::crash_before,
        fault_kind::crash_after,
        fault_kind::torn,
        fault_kind::dropped,
        fault_kind::io_error
    };
    constexpr std::array policies{
        power_cut_policy::drop_all,
        power_cut_policy::persist_all,
        power_cut_policy::prefix,
        power_cut_policy::random_subset
    };
    {
        stripe_array a(rig.metadata.create(), rig.devices, 2, page, false, tier.options());
        first = scheduler.events;
        if (point)
        {
            scheduler.plan = fault_plan{first + *point, faults[*point % faults.size()], 511};
        }
        auto append = [&](unsigned z, std::size_t length, std::uint8_t fill, bool fua = false)
        {
            const byte_buffer part(length, fill);
            next[z].insert(next[z].end(), part.begin(), part.end());
            a.append(z, part, fua);
        };
        try
        {
            append(0, 512, 1);
            append(0, page, 2); // rewrite a partial page, then spill onto the next
            a.flush();
            durable = next;

            append(0, a.stripe_bytes() - next[0].size(), 3);
            append(1, 512, 4);
            a.flush(); // install the completed stripe and the other zone's patch
            durable = next;

            append(0, 512, 5);
            append(1, 1024, 6, true);
            durable = next;

            append(0, 512, 7);
            a.checkpoint();
            durable = next;

            append(1, 512, 8);
            a.flush(); // first patch in the new journal epoch
            durable = next;
        }
        catch (const power_cut_event&)
        {
            interrupted = true;
        }
        catch (const error& e)
        {
            check(e.code == errc::io, "member I/O failure must fail a durability boundary");
            interrupted = true;
        }
        if (!point)
        {
            const auto s = a.concurrency_stats();
            check(
                s.stripe_stage_reads && !s.stripe_stage_corrupt && !s.stripe_stage_errors,
                "sub-page journal patches reached the stage without fallback"
            );
        }
    }
    const auto events = scheduler.events - first;
    check(interrupted == point.has_value(), "member cut must interrupt the trace");
    if (point)
    {
        const auto policy = policies[*point % policies.size()];
        for (unsigned i = 0; i < config.members; ++i)
        {
            rig.metadata.simulated[i]->power_cut(policy, device_seed(*point, 0, i));
            rig.simulated[i]->power_cut(policy, device_seed(*point, 1, i));
        }
    }
    rig.restart();
    stripe_array recovered(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    const auto actual = read_zones(recovered);
    check(actual == durable || actual == next, "cut replay must return one whole transaction and every earlier one");
    return events;
}

void stage_faults(raid_config config)
{
    const auto events = cut_trace(config, std::nullopt);
    check(events > 0, "no member events recorded");
    for (std::size_t point = 0; point < events; ++point)
    {
        cut_trace(config, point);
    }
    std::cout << "  " << config.name() << " stripe staging, " << events << " member cuts without scratch\n";
}
} // namespace

void native_raid_staging_tests()
{
    stage_options();
    staged_pressure();
    if (!per_request_durability)
    {
        patch_growth();
        large_patch();
        stage_overlap(false);
        stage_overlap(true);
    }
    for (const auto layout : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        const raid_config config{layout, 4};
        stage_contract(config);
        if (!per_request_durability)
        {
            stage_faults(config);
            for (const auto kind : {damage::offline_before, damage::offline_after, damage::corrupt, damage::lost})
            {
                damaged_stage(config, kind);
            }
            for (bool pressure : {false, true})
            {
                stage_drains(config, pressure, false);
                if (layout == raid_layout::raid10)
                {
                    stage_drains(config, pressure, true);
                }
            }
        }
    }
}
} // namespace tau::shora::test
