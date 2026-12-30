#include <tau/shora/fs/maintenance.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <bit>
#include <future>
#include <random>

namespace tau::shora::test
{
namespace
{
using namespace std::chrono_literals;
constexpr physical_geometry geometry{4096, 32, 28, 0, 0};
constexpr std::uint64_t unit = 4096;
constexpr raid_config raid5{raid_layout::raid5, 4};

byte_buffer payload(std::size_t n, unsigned seed = 923)
{
    byte_buffer bytes(n);
    std::mt19937 rng(seed);
    for (auto& b : bytes)
    {
        b = static_cast<std::uint8_t>(rng());
    }
    return bytes;
}

void flip(v9_rig& rig, std::uint32_t band, unsigned stripe, unsigned member)
{
    rig.media[member]->corrupt((band * geometry.zone_blocks + stripe) * unit + 17);
}

void drain(stripe_array& a)
{
    for (unsigned n = 0; n < 2000 && a.read_repair_pending(); ++n)
    {
        a.step_read_repair();
        std::this_thread::sleep_for(300us);
    }
    check(!a.read_repair_pending() && !a.poisoned(), "bounded read repair completed");
}

void erasures(raid_config config)
{
    v9_rig base(config, 5, 16_MiB, geometry);
    const auto expected = payload(3ULL * config.data_members() * unit + unit, 43);
    {
        auto a = base.create(4, unit);
        a->append(0, expected, true);
        a->checkpoint();
    }
    for (unsigned mask = 1; mask < 16; ++mask)
    {
        v9_rig live(base);
        auto a = live.open();
        const auto source = a->zone_bands()[0];
        // Seed a recoverable read even for parity-only damage on the next stripe.
        flip(live, source, 0, 0);
        for (unsigned member = 0; member < config.members; ++member)
        {
            if (mask & (1U << member))
            {
                flip(live, source, 1, member);
            }
        }
        const auto count = static_cast<unsigned>(std::popcount(mask));
        const bool possible = config.layout == raid_layout::raid10 ? !(mask & (mask >> 2)) : count <= config.parity();
        const auto read = a->read(0, config.data_members());
        check(std::ranges::equal(read, std::span(expected).first(read.size())), "read before band scan");
        drain(*a);
        const auto stats = a->read_stats();
        check((a->zone_bands()[0] != source) == possible, "safe promotion");
        for (unsigned member = 0; member < config.members; ++member)
        {
            if ((mask | 1U) & (1U << member))
            {
                const auto& r = stats.repairs[member];
                check(r.queued == 1 && r.repaired == possible && r.unrepairable == !possible, "per-member outcome");
            }
        }
        check(a->scrub_media().errors == (possible ? 0 : count + 1), "rejected band left intact");
        if (possible)
        {
            check(a->read(0, expected.size() / unit) == expected, "repaired band matches the model");
        }
    }
}

void rediscovery(raid_config config)
{
    v9_rig rig(config, 5, 16_MiB, geometry);
    const auto data = payload(3 * unit * config.data_members());
    auto a = rig.create(4, unit);
    a->append(0, data, true);
    const auto old = a->zone_bands()[0];
    flip(rig, old, 0, 0);
    if (!config.parity())
    {
        rejects([&] { a->read(0, 1); });
        check(!a->read_repair_pending() && a->read_stats().repairs[0].unrepairable == 1, "RAID0 never queues");
        return;
    }
    const auto events = rig.metadata.scheduler->events;
    for (unsigned n = 0; n < 20; ++n)
    {
        check(a->read(0, data.size() / unit) == data, "reads return the independent model");
    }
    auto stats = a->read_stats();
    check(
        stats.repair_depth == 1 && stats.repairs[0].queued == 1 && stats.repairs[0].findings >= 1
            && !stats.repairs[0].failing && !stats.repairs[0].dropped,
        "hot sector deduplicated"
    );
    check(rig.metadata.scheduler->events == events, "foreground read issued no repair writes or barriers");
    a.reset();
    rig.restart();
    a = rig.open(false);
    check(
        !a->read_repair_pending() && !a->maintenance_status() && a->scrub_media().errors == 1,
        "scrub rediscovers a lost volatile queue"
    );
    check(a->read(0, data.size() / unit) == data && !a->read_repair_pending(), "read-only assembly cannot repair");
    a.reset();
    rig.restart();
    a = rig.open();
    check(a->read(0, data.size() / unit) == data, "rediscover by demand");
    drain(*a);
    stats = a->read_stats();
    check(
        stats.repairs[0].repaired == 1 && stats.repair_depth == 0 && a->zone_bands()[0] != old
            && a->scrub_media().clean(),
        "read repair verified and published"
    );
    check(a->read(0, data.size() / unit) == data && !a->read_repair_pending(), "clean repeated read");
}

void interrupted(raid_config config, bool destination)
{
    v9_rig rig(config, 5, 16_MiB, geometry);
    auto a = rig.create(4, unit);
    const auto data = payload(a->stripe_bytes() * 3);
    a->append(0, data, true);
    const auto old = a->zone_bands()[0];
    flip(rig, old, 0, 0);
    check(a->read(0, data.size() / unit) == data, "seed repair");
    a->step_read_repair();
    a->step_read_repair();
    std::this_thread::sleep_for(1ms);
    a->step_read_repair();
    const auto& zones = rig.media[0]->zones;
    const auto spare = std::ranges::find_if(zones, [](const auto& z) { return z.wp == unit; });
    check(spare != zones.end(), "one stripe in scratch");
    if (destination)
    {
        // Damage durable scratch after the band flush, before verification.
        for (unsigned i = 0; i < 100 && spare->wp == unit; ++i)
        {
            std::this_thread::sleep_for(1ms);
            a->step_read_repair();
        }
        check(spare->wp == 3 * unit, "missing final repair run");
        flip(rig, static_cast<std::uint32_t>(spare - zones.begin()), 0, 2);
    }
    else
    {
        for (unsigned m : {0U, 1U, 2U})
        {
            flip(rig, old, 1, m);
        }
    }
    drain(*a);
    const auto r = a->read_stats().repairs[0];
    check(a->zone_bands()[0] == old && r.unrepairable == 1 && !r.repaired, "second fault leaves old mapping");
    if (!destination)
    {
        rejects([&] { a->read(0, data.size() / unit); });
        check(a->read_stats().repairs[2].unrepairable == 1, "lost peer also reported");
    }
}

void prepared_read()
{
    v9_rig rig({raid_layout::raid10, 4}, 5, 16_MiB, geometry);
    auto io = std::make_shared<native_io_counts>();
    io->subrange_reads = true;
    rig.devices[0] = std::make_shared<counted_zoned_device>(rig.devices[0], io);
    auto a = rig.create(4, unit);
    a->create_volume("files", 4);
    const auto lease = a->acquire_volume("files");
    const auto data = payload(a->stripe_bytes());
    a->write_volume("files", 0, data, lease);
    a->flush();
    auto read = a->prepare_stripe_read("files", 0, 1);
    bool first = true;
    io->before_read = [&]
    {
        if (std::exchange(first, false))
        {
            throw error(errc::io, "prepared read failed");
        }
    };
    check(read && read() == byte_buffer(data.begin(), data.begin() + unit), "prepared fallback verified");
    check(a->read_stats().repairs[0].queued == 1, "prepared error remembered after successful retry");
    drain(*a);
    check(a->read_stats().repairs[0].dropped == 1, "no copy for a transient read failure");
}

// A callback can run after a job moved its zone. It has to look the zone
// up again, with or without redundancy.
void moved_prepared_read(raid_config config)
{
    v9_rig rig(config, 5, 16_MiB, geometry);
    auto io = std::make_shared<native_io_counts>();
    io->subrange_reads = true;
    rig.devices[0] = std::make_shared<counted_zoned_device>(rig.devices[0], io);
    auto a = rig.create(4, unit);
    a->create_volume("files", 1);
    const auto lease = a->acquire_volume("files");
    const auto data = payload(a->stripe_bytes());
    a->write_volume("files", 0, data, lease);
    a->flush();
    const auto old = a->zone_bands();
    auto read = a->prepare_stripe_read("files", 0, 1);
    check(static_cast<bool>(read), "prepared direct read");
    a->begin_maintenance(stripe_maintenance_kind::rebalance);
    for (unsigned n = 0; a->maintenance_status(); ++n)
    {
        require(n < 1000, errc::resource, "rebalance did not finish");
        a->step_maintenance();
    }
    check(a->zone_bands() != old, "rebalance moved the zone");
    check(read() == byte_buffer(data.begin(), data.begin() + unit), "prepared read follows a moved zone");
}

void coalesced_error()
{
    v9_rig rig(raid5, 5, 16_MiB, geometry);
    auto io = std::make_shared<native_io_counts>();
    rig.devices[0] = std::make_shared<counted_zoned_device>(rig.devices[0], io);
    auto a = rig.create(4, unit);
    const auto data = payload(a->stripe_bytes() * 10);
    a->append(0, data, true);
    io->trace_read = [](std::uint64_t, std::size_t length)
    {
        if (length > unit)
        {
            throw error(errc::io, "one failed multi-stripe request");
        }
    };
    check(a->read(0, data.size() / unit) == data, "retry of a failed run");
    const auto r = a->read_stats().repairs[0];
    check(r.findings == 1 && !r.failing && r.queued == 1, "one I/O is not eight independent observations");
    drain(*a);
    check(a->read_stats().repairs[0].dropped == 1, "clean retries avoid a rewrite");
}

void preemption()
{
    v9_rig rig(raid5, 5, 16_MiB, geometry);
    auto a = rig.create(4, unit);
    const auto data = payload(3 * a->stripe_bytes());
    a->append(0, data, true);
    flip(rig, a->zone_bands()[0], 0, 0);
    check(a->read(0, data.size() / unit) == data, "read before preemption");
    a->step_read_repair();
    a->step_read_repair();
    std::this_thread::sleep_for(1ms);
    a->step_read_repair();
    a->begin_maintenance(stripe_maintenance_kind::scrub);
    a->pause_maintenance(true);
    const auto events = rig.metadata.scheduler->events;
    a->step_read_repair();
    check(events == rig.metadata.scheduler->events && a->read_repair_pending(), "paused operator job has priority");
    a->cancel_maintenance();
    drain(*a);
    check(a->scrub_media().clean() && a->read_stats().repairs[0].repaired == 1, "resume after losing the spare");
}

void overflow()
{
    constexpr unsigned count = stripe_array::repair_queue_limit + 1;
    v9_rig rig(raid5, count + 1, 24_MiB, geometry);
    auto a = rig.create(count, unit);
    const auto data = payload(a->stripe_bytes());
    for (unsigned z = 0; z < count; ++z)
    {
        a->append(z, data, true);
        flip(rig, a->zone_bands()[z], 0, z % 3);
        check(a->read(a->report_zones()[z].start, 3) == data, "overflow still returns correct bytes");
    }
    const auto stats = a->read_stats();
    check(
        stats.repair_depth == stripe_array::repair_queue_limit && stats.repairs[(count - 1) % 3].dropped == 1,
        "bounded queue drops newest"
    );
    a->manage(0, zone_op::reset);
    a->append(0, data, true);
    const auto replacement = a->zone_bands()[0];
    drain(*a);
    check(
        a->read_stats().repairs[0].dropped == 1 && a->zone_bands()[0] == replacement,
        "generation change drops stale work"
    );
    check(a->scrub_media().errors == 1, "only overflow entry left for scrub");
}

void suppression(raid_config config)
{
    v9_rig rig(config, 5, 16_MiB, geometry);
    auto counts = std::make_shared<native_io_counts>();
    rig.devices[0] = std::make_shared<counted_zoned_device>(rig.devices[0], counts);
    auto a = rig.create(4, unit);
    const auto data = payload(stripe_array::read_failure_limit * a->stripe_bytes());
    a->append(0, data, true);
    const auto old = a->zone_bands()[0];
    const auto bytes = counts->written;
    counts->before_read = [] { throw error(errc::io, "failed member read"); };
    for (unsigned n = 0; n < 12; ++n)
    {
        check(a->read(0, 1) == byte_buffer(data.begin(), data.begin() + unit), "failed member reconstructed");
    }
    check(!a->read_stats().repairs[0].failing, "one repeated error is one independent finding");
    check(a->read(0, data.size() / unit) == data, "failed member still rebuilds");
    check(a->read_stats().repairs[0].failing, "eight independent findings suspend repair");
    drain(*a);
    check(
        counts->written == bytes && a->zone_bands()[0] == old && a->read_stats().repairs[0].dropped == 1,
        "cancel queued work before writing the failing member"
    );
    a.reset();
    rig.restart();
    a = rig.open();
    flip(rig, old, 0, 0);
    check(
        a->read_stats().repairs[0].failing && a->read(0, data.size() / unit) == data && !a->read_repair_pending(),
        "suspension survives writable assembly"
    );
    rejects([&] { a->clear_failing(4); });
    a->clear_failing(0);
    a.reset();
    rig.restart();
    a = rig.open();
    check(!a->read_stats().repairs[0].failing && a->read(0, data.size() / unit) == data, "operator clear persisted");
    drain(*a);
    check(a->scrub_media().clean() && a->read_stats().repairs[0].repaired == 1, "new finding after clear repairs");
}

void failed_destination()
{
    v9_rig rig(raid5, 5, 16_MiB, geometry);
    auto io = std::make_shared<native_io_counts>();
    rig.devices[0] = std::make_shared<counted_zoned_device>(rig.devices[0], io);
    auto a = rig.create(4, unit);
    const auto data = payload(a->stripe_bytes());
    a->append(0, data, true);
    const auto bands = a->zone_bands();
    io->before_read = [] { throw error(errc::io, "permanent read failure"); };
    check(a->read(0, 3) == data, "first degraded read");
    drain(*a);
    const auto written = io->written;
    for (unsigned n = 0; n < 16; ++n)
    {
        check(a->read(0, 3) == data, "hot failed destination still reads");
        a->tick();
    }
    check(
        a->read_stats().repairs[0].unrepairable == 1 && !a->read_repair_pending() && a->zone_bands() == bands
            && io->written == written,
        "no rewrite loop after failed scratch readback"
    );
}

void expiry_and_rate()
{
    v9_rig rig(raid5, 5, 16_MiB, geometry);
    array_options options;
    options.read_failure_window = 30ms;
    options.read_repair_kib_per_second = 200;
    auto a = rig.create(4, unit, options);
    auto data = payload(8 * a->stripe_bytes());
    a->append(0, data, true);
    auto source = a->zone_bands()[0];
    for (unsigned i = 0; i < 8; ++i)
    {
        flip(rig, source, i, 0);
        check(a->read(3ULL * i, 1).size() == unit, "independent finding");
        flip(rig, source, i, 0);
        if (i == 4)
        {
            std::this_thread::sleep_for(40ms);
        }
    }
    check(!a->read_stats().repairs[0].failing, "expired observations leave window");
    flip(rig, source, 0, 0);
    const auto start = std::chrono::steady_clock::now();
    drain(*a);
    check(std::chrono::steady_clock::now() - start >= 160ms && a->scrub_media().clean(), "every rewrite unit charged");
}

void worker(bool threaded)
{
    v9_rig rig(raid5, 5, 16_MiB, geometry);
    array_options options;
    options.threads = threaded ? 1 : 0;
    auto a = rig.create(4, unit, options);
    a->create_volume("files", 4);
    const auto data = payload(3 * a->stripe_bytes());
    shora_fs fs(*a, "files", shora_fs::mode::format, 128, 3);
    const auto ino = fs.create("data").ino;
    fs.write(ino, 0, data);
    fs.sync();
    flip(rig, a->zone_bands()[0], 0, 0);
    check(fs.read(ino, 0, data.size()) == data, "worker trigger");
    {
        std::optional<fs_maintenance> mount;
        if (!threaded)
        {
            mount.emplace(fs);
        }
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (a->read_repair_pending() && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(1ms);
        }
    }
    check(
        a->read_stats().repairs[0].repaired == 1 && a->scrub_media().clean(),
        "automatic worker without a foreground tick"
    );
}

void staged_writeback()
{
    if (per_request_durability)
    {
        return;
    }
    v9_rig rig(raid5, 5, 16_MiB, geometry);
    auto a = rig.create(4, unit);
    a->create_volume("files", 4);
    shora_fs fs(*a, "files", shora_fs::mode::format, 128, 3);
    auto data = payload(a->stripe_bytes() * 3);
    const auto ino = fs.create("staged").ino;
    fs.write(ino, 0, data);
    fs.sync();
    fs.enable_staging(
        std::make_shared<memory_device>(
            std::make_shared<media_image>("scratch", 1_MiB),
            std::make_shared<simulation_scheduler>()
        )
    );
    a->begin_maintenance(stripe_maintenance_kind::scrub);
    a->pause_maintenance(true);
    flip(rig, a->zone_bands()[0], 0, 0);
    check(fs.read(ino, 0, data.size()) == data && a->read_repair_pending(), "repair queued behind paused scrub");
    data[unit] ^= 1;
    fs.write(ino, unit, std::span(data).subspan(unit, unit));
    check(fs.staging_stats().dirty == unit, "one staged page below the pressure threshold");
    {
        fs_maintenance owner(fs);
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(10ms);
            const auto guard = owner.acquire();
            if (!fs.staging_stats().dirty)
            {
                break;
            }
        }
    }
    check(!fs.staging_stats().dirty && a->read_repair_pending(), "blocked repair must not starve age-based writeback");
    a->cancel_maintenance();
    drain(*a);
    check(a->scrub_media().clean() && fs.read(ino, 0, data.size()) == data, "staged write preserved across repair");
}

void foreground_priority()
{
    v9_rig rig(raid5, 5, 16_MiB, geometry);
    std::promise<void> started;
    std::promise<void> release;
    auto wait = release.get_future();
    bool hold = false;
    array_options options;
    options.test_hook = [&](const char* point, std::uint64_t)
    {
        if (hold && std::string_view(point) == "read.issued")
        {
            started.set_value();
            wait.wait();
        }
        return false;
    };
    auto a = rig.create(4, unit, options);
    const auto data = payload(3 * a->stripe_bytes());
    a->append(0, data, true);
    flip(rig, a->zone_bands()[0], 0, 0);
    check(a->read(0, data.size() / unit) == data, "enqueue before holding reader");
    hold = true;
    auto reader = std::async(std::launch::async, [&] { return a->read(0, data.size() / unit); });
    started.get_future().wait();
    auto job = std::async(std::launch::async, [&] { a->step_read_repair(); });
    const bool idle = job.wait_for(1s) == std::future_status::ready;
    release.set_value();
    check(idle && reader.get() == data, "worker yields without waiting for a foreground request");
    job.get();
    hold = false;
    drain(*a);
    check(a->scrub_media().clean(), "repair after foreground read");
}
} // namespace

void read_repair_tests()
{
    for (auto c : {raid_config{raid_layout::raid10, 4}, raid5, raid_config{raid_layout::raid6, 4}})
    {
        erasures(c);
        rediscovery(c);
        interrupted(c, false);
        interrupted(c, true);
        suppression(c);
    }
    rediscovery({raid_layout::stripe, 4});
    prepared_read();
    moved_prepared_read({raid_layout::stripe, 4});
    moved_prepared_read({raid_layout::raid10, 4});
    coalesced_error();
    preemption();
    overflow();
    expiry_and_rate();
    failed_destination();
}

void read_repair_workers()
{
    worker(false);
    worker(true);
    staged_writeback();
    foreground_priority();
}
} // namespace tau::shora::test
