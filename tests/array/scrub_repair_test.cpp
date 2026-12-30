#include <tau/shora/fs/jobs.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <bit>
#include <random>
#include <thread>

namespace tau::shora::test
{
namespace
{
constexpr physical_geometry geometry{4096, 32, 28, 0, 0};
constexpr std::uint64_t unit = 4096;
constexpr auto band_bytes = geometry.zone_blocks * geometry.block_size;
constexpr auto scrub = stripe_maintenance_kind::scrub;
constexpr auto fast = 1U << 20;
constexpr std::array configs{
    raid_config{raid_layout::raid10, 4},
    raid_config{raid_layout::raid5, 4},
    raid_config{raid_layout::raid6, 4},
    raid_config{raid_layout::stripe, 4}
};

byte_buffer model(std::size_t bytes, unsigned seed)
{
    std::mt19937 rng(seed);
    byte_buffer result(bytes);
    for (auto& b : result)
    {
        b = static_cast<std::uint8_t>(rng());
    }
    return result;
}

void damage(v9_rig& rig, std::uint32_t band, unsigned stripe, unsigned mask)
{
    for (unsigned m = 0; m < rig.media.size(); ++m)
    {
        if ((mask >> m) & 1U)
        {
            rig.media[m]->corrupt(band * band_bytes + std::uint64_t{stripe} * unit + 73);
        }
    }
}

void step(stripe_array& a)
{
    std::this_thread::sleep_for(a.maintenance_delay());
    a.step_maintenance(unit);
}

scrub_report finish(stripe_array& a)
{
    for (unsigned i = 0; i < 256 && a.maintenance_status(); ++i)
    {
        step(a);
    }
    check(!a.maintenance_status() && !a.poisoned(), "scrub repair did not finish");
    return a.maintenance_report();
}

void erasures(raid_config config)
{
    v9_rig base(config, 5, 16_MiB, geometry);
    const auto expected = model(3ULL * config.data_members() * unit + unit, 43);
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
        damage(live, source, 1, mask);
        const auto count = static_cast<unsigned>(std::popcount(mask));
        const bool possible = config.layout == raid_layout::raid10 ? !(mask & (mask >> 2)) : count <= config.parity();
        a->begin_maintenance(scrub, fast);
        const auto report = finish(*a);
        check(
            report.complete && report.errors == count && report.stripes == 3 && report.resolved() == possible,
            "one outcome per damaged shard"
        );
        check(
            (source != a->zone_bands()[0]) == possible && report.repaired_zones == static_cast<unsigned>(possible)
                && report.repaired_shards == (possible ? count : 0) && report.unrepairable == (possible ? 0 : count),
            "relocate only verified bands"
        );
        if (!possible)
        {
            check(a->scrub_media().unrepairable == count, "unrecoverable source unchanged");
            for (const auto& dev : live.media)
            {
                check(
                    std::ranges::count_if(dev->zones, [](const auto& z) { return z.wp != 0; }) == 1,
                    "no scratch written for a rejected band"
                );
            }
            continue;
        }
        a.reset();
        live.restart();
        a = live.open();
        const auto promoted = a->zone_bands();
        check(
            a->scrub_media().clean() && a->read(0, expected.size() / unit) == expected,
            "all copies and tail verify on cold assembly"
        );
        a->begin_maintenance(scrub, fast);
        check(finish(*a).clean() && a->zone_bands() == promoted, "a repeated repair leaves clean bands alone");
    }
}

void mixed_bands()
{
    // One spare, rotating parity. Zone zero has both a repairable erasure
    // and a lost stripe. The following bands must still make progress.
    v9_rig rig(configs[1], 6, 16_MiB, geometry);
    const auto data = model(22ULL * 3 * unit, 13);
    std::vector<std::uint32_t> before;
    {
        stripe_array array(rig.metadata.create(), rig.devices, 5, unit, true);
        for (unsigned z = 0; z < 5; ++z)
        {
            array.append(z, data, true);
        }
        before = array.zone_bands();
        damage(rig, before[0], 0, 1);
        damage(rig, before[0], 1, 3);
        for (unsigned z = 1; z < 5; ++z)
        {
            for (unsigned s = 0; s < 22; ++s)
            {
                damage(rig, before[z], s, 1U << ((s + 3) % 4));
            }
        }
        array.begin_maintenance(scrub, fast);
        for (unsigned n = 0; n < 256 && array.maintenance_status()->zone < 4; ++n)
        {
            step(array);
        }
        check(array.maintenance_status()->zone == 4, "durable progress through a full report");
    }
    rig.restart();
    auto a = rig.open();
    check(a->maintenance_report().repaired_shards == 66, "repair totals survive a restart beyond the detail cap");
    const auto r = finish(*a);
    check(
        r.complete && !r.resolved() && r.findings.size() == scrub_report::limit && r.errors == 91 && r.unrepairable == 2
            && r.repaired_shards == 88 && r.repaired_zones == 4
            && r.counts[static_cast<std::size_t>(damage_kind::parity)] == 89,
        "rotating parity and exact counts beyond the cap"
    );
    check(a->zone_bands()[0] == before[0] && a->scrub_media().errors == 3, "leave the whole lost band alone");
    for (unsigned z = 1; z < 5; ++z)
    {
        check(a->read(a->report_zones()[z].start, data.size() / unit) == data, "all repaired bands match");
    }
}

void interrupted_copy(raid_config config, bool destination)
{
    v9_rig rig(config, 5, 16_MiB, geometry);
    auto a = rig.create(4, unit);
    const auto expected = model(3 * a->stripe_bytes(), 227);
    a->append(0, expected, true);
    const auto source = a->zone_bands()[0];
    damage(rig, source, 1, 1);
    a->begin_maintenance(scrub, fast);
    for (unsigned n = 0; n < 5; ++n)
    {
        step(*a);
    }
    const auto& zones = rig.media[0]->zones;
    const auto spare = std::ranges::find_if(zones, [](const auto& z) { return z.wp == unit; });
    check(spare != zones.end() && a->zone_bands()[0] == source, "only the first stripe is copied");
    if (destination)
    {
        step(*a);
        step(*a);
        check(spare->wp == 3 * unit, "damage scratch after the band flush");
        damage(rig, static_cast<std::uint32_t>(spare - zones.begin()), 0, 1);
    }
    else
    {
        // The second stripe became unreadable after the successful preflight.
        damage(rig, source, 1, 6);
    }
    const auto report = finish(*a);
    check(
        report.failed_zones == 1 && !report.resolved() && !report.repaired_zones && a->zone_bands()[0] == source,
        "a second failure cannot promote scratch"
    );
    if (!destination)
    {
        check(report.unrepairable == 3, "new source failures reported");
        damage(rig, source, 1, 6);
    }
    a->begin_maintenance(scrub, fast);
    check(
        finish(*a).resolved() && a->read(0, expected.size() / unit) == expected && a->scrub_media().clean(),
        "retry after abandoning a damaged copy"
    );
}

void bounded_steps(raid_config config)
{
    v9_rig rig(config, 5, 16_MiB, geometry);
    const auto io = std::make_shared<native_io_counts>();
    for (auto& dev : rig.devices)
    {
        dev = std::make_shared<counted_zoned_device>(dev, io);
    }
    auto a = rig.create(4, unit);
    const auto expected = model(3 * a->stripe_bytes(), 57);
    a->append(0, expected, true);
    const auto source = a->zone_bands()[0];
    damage(rig, source, 0, 1);
    for (bool reject : {true, false})
    {
        a->begin_maintenance(scrub, fast);
        std::size_t copied = 0;
        for (unsigned n = 0; n < 128 && a->maintenance_status(); ++n)
        {
            *io = {};
            if (reject)
            {
                // Corrupt only reads of the flushed destination.
                io->trace_read = [&](auto offset, auto) { io->bad_shard = offset / band_bytes != source; };
            }
            step(*a);
            check(
                io->written <= config.members * unit && io->written + io->read <= 3ULL * config.members * unit
                    && io->largest <= unit && io->commands <= config.members,
                "one relocation quantum per step"
            );
            copied += io->written;
        }
        const auto r = a->maintenance_report();
        check(
            r.complete && r.resolved() != reject && r.failed_zones == static_cast<unsigned>(reject),
            "readback failure leaves the source available for retry"
        );
        if (reject)
        {
            check(copied && a->zone_bands()[0] == source, "failed readback prevents publication");
        }
        else
        {
            check(
                copied == 3ULL * config.members * unit && a->read(0, expected.size() / unit) == expected,
                "successful repair writes exactly one band"
            );
        }
    }
}

void pacing()
{
    using namespace std::chrono_literals;
    v9_rig rig(configs[1], 5, 16_MiB, geometry);
    auto a = rig.create(4, unit);
    const auto data = model(3 * a->stripe_bytes(), 17);
    a->append(0, data, true);
    damage(rig, a->zone_bands()[0], 1, 8);
    a->begin_maintenance(scrub, 100);
    a->pause_maintenance(true);
    a.reset();
    rig.restart();
    a = rig.open();
    check(
        a->maintenance_status()->repair_kib_per_second == 100 && a->maintenance_status()->paused,
        "rate and pause survive restart"
    );
    a->pause_maintenance(false);
    const auto start = std::chrono::steady_clock::now();
    a->step_maintenance();
    a->step_maintenance();
    check(a->maintenance_delay() > 0ns, "no burst immediately after reopening");
    check(a->read(0, data.size() / unit) == data, "foreground read while throttled");
    check(finish(*a).repaired_shards == 1, "paced parity repair");
    check(std::chrono::steady_clock::now() - start >= 120ms, "all three copied units charged to rate");
}

void invalidation()
{
    v9_rig rig(configs[1], 5, 16_MiB, geometry);
    auto a = rig.create(4, unit);
    auto data = model(3 * a->stripe_bytes(), 17);
    a->append(0, data, true);
    damage(rig, a->zone_bands()[0], 0, 1);
    a->begin_maintenance(scrub, fast);
    a->step_maintenance();
    step(*a);
    step(*a);
    const auto more = model(a->stripe_bytes(), 48);
    a->append(0, more, true);
    data.insert(data.end(), more.begin(), more.end());
    const auto report = finish(*a);
    check(
        report.resolved() && report.repaired_shards == 1 && report.stripes == 4,
        "restart a changed source with one spare"
    );
    check(a->read(0, data.size() / unit) == data && a->scrub_media().clean(), "foreground append survives repair");
}

using file_model = std::map<std::string, byte_buffer>;

void verify_files(stripe_array& a, const file_model& expected)
{
    const shora_fs fs(a, "files", shora_fs::mode::check);
    check(fs.entry_count() == expected.size(), "no lost or extra files");
    for (const auto& [name, data] : expected)
    {
        const auto file = fs.lookup(name);
        check(file && file->size == data.size() && fs.read(file->ino, 0, data.size()) == data, "all file bytes");
    }
}

void verify_cut(v9_rig& cold, std::uint32_t source, const file_model& expected)
{
    {
        auto ro = cold.open(false);
        verify_files(*ro, expected);
        const auto job = ro->maintenance_status();
        const bool promoted = ro->zone_bands()[0] != source;
        if (job)
        {
            check(
                job->repair_kib_per_second == fast && promoted == (job->zone > 0)
                    && ro->maintenance_report().repaired_zones == static_cast<unsigned>(promoted),
                "published repair progress matches ownership"
            );
        }
        if (promoted)
        {
            const auto r = ro->scrub_media();
            check(
                !r.counts[static_cast<std::size_t>(damage_kind::data_shard)]
                    && !r.counts[static_cast<std::size_t>(damage_kind::parity)],
                "no damaged promoted shard"
            );
        }
        else
        {
            for (const auto& dev : cold.media)
            {
                check(dev->zones[source].wp == 2 * unit, "old source was never reset before publication");
            }
        }
    }
    cold.restart();
    auto store = checkpoint_store::assemble(cold.metadata.devices);
    if (!store.healthy())
    {
        store.begin_repair();
        complete_maintenance(store, checkpoint_store::bank_size);
    }
    stripe_array reopened(std::move(store), cold.devices);
    if (!reopened.maintenance_status())
    {
        reopened.begin_maintenance(scrub, fast);
    }
    const auto resumed = finish(reopened);
    check(resumed.resolved() && reopened.scrub_media().clean(), "repair resumes or repeats");
    verify_files(reopened, expected);
}

void check_caches(v9_rig& live, std::size_t site, const auto& verify)
{
    // Exhaust independent whole-member persist/drop combinations.
    // Also let each data and metadata cache retain a different subset.
    for (unsigned mask = 0; mask <= 16; ++mask)
    {
        auto cold = live.fork(mask == 16 ? power_cut_policy::random_subset : power_cut_policy::drop_all, site + 1);
        for (unsigned m = 0; m < live.media.size(); ++m)
        {
            if ((mask >> m) & 1U)
            {
                live.metadata.simulated[m]->cut_into(*cold.metadata.media[m], power_cut_policy::persist_all, 0);
                live.simulated[m]->data.cut_into(*cold.media[m], power_cut_policy::persist_all, 0);
            }
        }
        verify(cold);
    }
}

void break_pages(v9_rig& rig, std::string_view magic, unsigned copies)
{
    for (unsigned m = 0; m < copies; ++m)
    {
        bool found = false;
        for (const auto& [key, page] : rig.metadata.media[m]->pages)
        {
            const std::string_view bytes(reinterpret_cast<const char*>(page->data()), 64);
            if (bytes.find(magic) != std::string_view::npos)
            {
                rig.metadata.media[m]->corrupt(key * unit + 137);
                found = true;
            }
        }
        check(found, "metadata fault reached");
    }
}

void break_log(v9_rig& rig, stripe_array& a, raid_config config, unsigned copies)
{
    const auto layout = a.journal_layout();
    a.append(4, byte_buffer(unit, 75), true);
    a.append(5, byte_buffer(unit, 77), true);
    for (unsigned copy = 0; copy < copies; ++copy)
    {
        const auto m = value_or_throw(journal_format::replica_slot(layout.next_lsn, copy, journal_replicas(config)));
        rig.metadata.media[m]->corrupt(
            checkpoint_store::media_size + layout.region_offset + journal_format::header_bytes + 1
        );
    }
}

void check_metadata(const scrub_report& r)
{
    check(r.resolved() && !r.interrupted && r.errors == r.repaired_metadata, "metadata repairs accounted for");
    for (auto kind :
         {damage_kind::index_page, damage_kind::tail_copy, damage_kind::checkpoint_copy, damage_kind::journal_copy})
    {
        check(r.counts[static_cast<std::size_t>(kind)] > 0, "each metadata kind reported");
    }
}

void unchanged_map(raid_config config)
{
    // A normal checkpoint retains unchanged map chunks. Damage enough
    // of them to exceed the bounded detail list and reopen mid-job.
    v9_rig rig(config, 2504, 128_MiB, geometry);
    auto a = rig.create(2500, unit);
    break_pages(rig, "tauSHORA-native-page", 3);
    const auto observed = a->scrub_media();
    check(observed.errors > scrub_report::limit && !observed.unrepairable, "map exceeds detail budget");
    a->begin_maintenance(scrub, fast);
    a.reset();
    rig.restart();
    a = rig.open();
    const auto report = finish(*a);
    check(
        report.resolved() && report.repaired_metadata == observed.errors
            && report.findings.size() == scrub_report::limit && a->scrub_media().clean(),
        "all damaged map pages replaced across restart"
    );
}

void prepared_root(raid_config config)
{
    v9_rig rig(config, 8, 32_MiB, geometry);
    array_options options;
    options.format_version = 8;
    options.journal_bytes = 4_MiB;
    {
        stripe_array a(rig.metadata.create(), rig.devices, 6, unit, false, options);
        a.checkpoint();
        const auto offset = a.journal_layout().epoch % 2 * checkpoint_store::bank_size;
        rig.metadata.media[0]->corrupt(offset + checkpoint_store::page_size + 37);
    }
    rig.restart();
    stripe_array::start_repair(checkpoint_store::assemble(rig.metadata.devices), rig.devices, fast);
    auto a = rig.open();
    const auto r = finish(*a);
    check(
        r.resolved() && r.repaired_metadata == 1 && r.findings.at(0).kind == damage_kind::checkpoint_copy
            && a->scrub_media().clean(),
        "repair prepared checkpoint shard"
    );
}

// The drive can acknowledge a write with a flipped bit. Damage a
// replacement page, then (independently) the certificate itself.
void damaged_publication(const v9_rig& base, const byte_buffer& expected)
{
    std::optional<std::size_t> page;
    std::optional<std::size_t> certificate;
    for (unsigned pass = 0; pass < 3; ++pass)
    {
        v9_rig live(base);
        auto a = live.open();
        a->begin_maintenance(scrub, fast);
        break_pages(live, "tauSHORA-tail", 3);
        const auto sequence = a->journal_layout().epoch;
        step(*a);
        auto& dev = *live.metadata.simulated.back();
        if (!pass)
        {
            dev.observe_write = [&](std::uint64_t offset, std::size_t)
            {
                auto& event = offset >= checkpoint_store::media_size ? page : certificate;
                event = live.metadata.scheduler->events - 1;
            };
            step(*a);
            check(page && certificate && *page < *certificate, "new pages precede certification");
            continue;
        }
        dev.silent = v9_device::damage{pass == 1 ? *page : *certificate, 137};
        rejects([&] { step(*a); });
        const auto report = a->maintenance_report();
        check(!report.resolved() && !report.repaired_metadata, "silent damage earns no repair credit");
        a.reset();
        live.restart();
        auto ro = live.open(false);
        check(ro->read(0, expected.size() / unit) == expected, "old or new tail survives failed publication");
        if (pass == 1)
        {
            check(
                ro->journal_layout().epoch == sequence && ro->scrub_media().errors == 3,
                "failed page leaves the last good tail referenced"
            );
        }
    }
}

void missing_sources(raid_config config)
{
    v9_rig base(config, 8, 32_MiB, geometry);
    const auto expected = model(2ULL * config.data_members() * unit + unit, 545);
    {
        auto a = base.create(6, unit);
        a->append(0, expected, true);
        a->checkpoint();
    }
    damaged_publication(base, expected);
    for (auto kind : {damage_kind::checkpoint_copy, damage_kind::journal_copy, damage_kind::index_page})
    {
        v9_rig live(base);
        auto a = live.open();
        if (kind == damage_kind::journal_copy)
        {
            break_log(live, *a, config, journal_replicas(config).replicas);
        }
        else if (kind == damage_kind::checkpoint_copy)
        {
            for (auto& member : live.metadata.media)
            {
                member->corrupt(a->journal_layout().epoch % 2 * checkpoint_store::bank_size);
            }
        }
        else
        {
            break_pages(live, "tauSHORA-native-page", config.members);
        }
        const auto before = live.metadata.scheduler->events;
        rejects([&] { a->begin_maintenance(scrub, fast); });
        check(
            live.metadata.scheduler->events == before && !a->maintenance_status()
                && a->maintenance_report().unrepairable,
            "unverified history cannot start a repair"
        );
    }
    for (const auto* magic : {"tauSHORA-tail", "tauSHORA-index-page"})
    {
        v9_rig live(base);
        auto a = live.open();
        a->begin_maintenance(scrub, fast);
        step(*a);
        break_pages(live, magic, config.members);
        const auto report = finish(*a);
        check(
            !report.resolved() && report.unrepairable >= config.members && !report.repaired_metadata,
            "losing the last source cannot authorize a rewrite from the cache"
        );
        check(a->scrub_media().unrepairable >= config.members, "lost replicas remain visible");
    }
    // Writes still succeed. The failed member cannot verify the new
    // pages and the old certificate must remain authoritative.
    v9_rig live(base);
    auto a = live.open();
    a->begin_maintenance(scrub, fast);
    const auto sequence = a->journal_layout().epoch;
    live.metadata.simulated[0]->fail_reads = true;
    step(*a);
    rejects([&] { step(*a); });
    check(!a->maintenance_report().resolved(), "readback failed");
    a.reset();
    live.restart();
    auto ro = live.open(false);
    check(
        ro->journal_layout().epoch == sequence && ro->read(0, expected.size() / unit) == expected,
        "unverified replacement was never selected"
    );
}

// Only leaves hold data checksums. Damage to a parent stops the walk
// before it reaches them.
void break_leaves(v9_rig& rig, unsigned copies)
{
    for (unsigned m = 0; m < copies; ++m)
    {
        for (const auto& [key, page] : rig.metadata.media[m]->pages)
        {
            const std::string_view bytes(reinterpret_cast<const char*>(page->data()), 64);
            if (bytes.find("tauSHORA-index-page") == std::string_view::npos)
            {
                continue;
            }
            const auto payload = try_or_none([&] { return unframe(*page); });
            if (!payload)
            {
                // Still damaged by an earlier step.
                continue;
            }
            decoder d{*payload};
            (void)d.string();
            (void)d.u32();
            (void)d.string();
            (void)d.string();
            (void)d.u32();
            (void)d.u64();
            if (!d.u8())
            {
                rig.metadata.media[m]->corrupt(key * unit + 137);
            }
        }
    }
}

// Foreground writes share index nodes with the damaged pages. A repair
// starts from the durable copy and must leave the pending edits alone.
void newer_edits(raid_config config)
{
    v9_rig rig(config, 8, 32_MiB, geometry);
    auto a = rig.create(6, unit);
    const auto stripe = a->stripe_bytes();
    std::map<std::uint32_t, byte_buffer> expected;
    const auto write = [&](std::uint32_t zone, unsigned seed, bool fua)
    {
        const auto data = model(stripe, seed);
        a->append(zone, data, fua);
        auto& bytes = expected[zone];
        bytes.insert(bytes.end(), data.begin(), data.end());
    };
    const auto verify = [&]
    {
        for (const auto& [zone, bytes] : expected)
        {
            const auto start = a->report_zones().at(zone).start;
            check(a->read(start, bytes.size() / unit) == bytes, "repair kept newer edits");
        }
        check(!a->scrub_media().unrepairable, "every page keeps a source");
    };
    for (unsigned zone = 0; zone < 6; ++zone)
    {
        write(zone, zone, true);
    }
    a->checkpoint();
    a->begin_maintenance(scrub, fast);
    unsigned overlaps = 0;
    for (unsigned i = 0; i < 1024 && a->maintenance_status(); ++i)
    {
        // The indexes are walked with the last zone. A foreground
        // checkpoint also replaces pages, so damage them again just
        // before each step until the walk has met them.
        if (a->maintenance_status()->zone < 5 || overlaps == 2)
        {
            step(*a);
            continue;
        }
        break_leaves(rig, 3);
        for (unsigned zone = 0; zone < 5; ++zone)
        {
            write(zone, 100 + 5 * i + zone, false);
        }
        const auto before = a->maintenance_report().repaired_metadata;
        step(*a);
        overlaps += a->maintenance_report().repaired_metadata != before;
    }
    const auto report = a->maintenance_report();
    const auto pages = report.counts.at(static_cast<std::size_t>(damage_kind::index_page));
    check(
        !a->maintenance_status() && report.resolved() && overlaps == 2 && report.repaired_metadata == pages,
        "index pages repaired under writes"
    );
    verify();
    a->flush();
    a.reset();
    rig.restart();
    a = rig.open();
    verify();
}

// Two valid copies of one map page disagree. Neither may replace the
// other. The CRC-32C polynomial itself changes bits but no checksum.
void conflicting_map(raid_config config)
{
    v9_rig rig(config, 8, 32_MiB, geometry);
    auto a = rig.create(6, unit);
    a->checkpoint();
    auto& media = *rig.metadata.media[0];
    std::vector<std::uint64_t> found;
    for (const auto& [key, page] : media.pages)
    {
        const std::string_view bytes(reinterpret_cast<const char*>(page->data()), 64);
        if (bytes.find("tauSHORA-native-page") != std::string_view::npos)
        {
            found.push_back(key * unit);
        }
    }
    check(!found.empty(), "map pages reached");
    for (auto offset : found)
    {
        auto page = media.read(offset, unit);
        const auto sum = crc32c(page);
        constexpr std::array<std::uint8_t, 5> polynomial{0xf1, 0x76, 0xec, 0x05, 0x01};
        for (std::size_t i = 0; i < polynomial.size(); ++i)
        {
            page[2048 + i] ^= polynomial[i];
        }
        check(crc32c(page) == sum, "checksum preserved");
        media.overwrite(offset, page);
    }
    rejects([&] { a->begin_maintenance(scrub, fast); });
    const auto report = a->maintenance_report();
    check(
        !a->maintenance_status() && report.unrepairable && !report.repaired_metadata,
        "conflicting map copies are never repaired"
    );
}

// The final walk is the last chance to notice that no good map copy is
// left. Then the job must fail instead of certifying its cached image.
void source_lost_at_end(raid_config config)
{
    v9_rig base(config, 8, 32_MiB, geometry);
    {
        auto a = base.create(6, unit);
        a->append(0, model(a->stripe_bytes(), 9), true);
        a->checkpoint();
    }
    unsigned steps = 0;
    for (const bool lose : {false, true})
    {
        v9_rig live(base);
        auto a = live.open();
        a->begin_maintenance(scrub, fast);
        if (!lose)
        {
            for (; a->maintenance_status(); ++steps)
            {
                step(*a);
            }
            check(steps > 1 && a->maintenance_report().clean(), "reference scrub");
            continue;
        }
        for (unsigned i = 1; i < steps; ++i)
        {
            step(*a);
        }
        check(a->maintenance_status().has_value(), "one step left");
        break_pages(live, "tauSHORA-native-page", config.members);
        try
        {
            step(*a);
            check(false, "a lost map cannot be certified");
        }
        catch (const error& e)
        {
            check(e.code == errc::corrupt, "lost map reported");
        }
        const auto report = a->maintenance_report();
        check(!report.resolved() && !report.repaired_metadata, "lost map earns no repair credit");
    }
}

// The checkpoint that starts a job also replaces damaged map pages. A
// bad write there leaves the old root and must not count as a repair.
void damaged_start(raid_config config)
{
    v9_rig base(config, 8, 32_MiB, geometry);
    base.create(6, unit)->checkpoint();
    std::optional<std::size_t> event;
    for (const bool fail : {false, true})
    {
        v9_rig live(base);
        auto a = live.open();
        break_pages(live, "tauSHORA-native-page", 1);
        auto& dev = *live.metadata.simulated.back();
        if (!fail)
        {
            dev.observe_write = [&](std::uint64_t, std::size_t) { event = live.metadata.scheduler->events - 1; };
            a->begin_maintenance(scrub, fast);
            check(event && a->maintenance_report().repaired_metadata, "map page replaced at start");
            continue;
        }
        dev.silent = v9_device::damage{*event, 137};
        rejects([&] { a->begin_maintenance(scrub, fast); });
        const auto report = a->maintenance_report();
        check(report.errors && !report.repaired_metadata, "failed start earns no repair credit");
    }
}

void verify_metadata_cut(v9_rig& cold, const file_model& expected)
{
    {
        const auto ro = cold.open(false);
        verify_files(*ro, expected);
        for (unsigned z = 4; z < 6; ++z)
        {
            check(
                ro->read(ro->report_zones().at(z).start, 1) == byte_buffer(unit, z == 4 ? 75 : 77),
                "replayed tails after crash"
            );
        }
    }
    cold.restart();
    auto store = checkpoint_store::assemble(cold.metadata.devices);
    if (!store.healthy() || store.maintenance())
    {
        if (!store.maintenance())
        {
            store.begin_repair();
        }
        complete_maintenance(store, checkpoint_store::bank_size);
    }
    stripe_array a(std::move(store), cold.devices);
    if (!a.maintenance_status())
    {
        a.begin_maintenance(scrub, fast);
    }
    check(finish(a).resolved() && a.scrub_media().clean(), "metadata repair resumes or repeats");
    verify_files(a, expected);
}
} // namespace

void metadata_repair_tests()
{
    for (auto config : configs)
    {
        if (!config.parity())
        {
            continue;
        }
        unchanged_map(config);
        prepared_root(config);
        missing_sources(config);
        newer_edits(config);
        conflicting_map(config);
        source_lost_at_end(config);
        damaged_start(config);
        v9_rig rig(config, 8, 32_MiB, geometry);
        auto a = rig.create(6, unit);
        const auto expected = model(2 * a->stripe_bytes() + unit, 327);
        a->append(0, expected, true);
        a->checkpoint();
        break_log(rig, *a, config, journal_replicas(config).replicas - 1);
        rig.metadata.media[0]->corrupt(a->journal_layout().epoch % 2 * checkpoint_store::bank_size);
        break_pages(rig, "tauSHORA-native-page", 3);
        a->begin_maintenance(scrub, fast);
        break_pages(rig, "tauSHORA-index-page", 3);
        break_pages(rig, "tauSHORA-tail", 3);
        check_metadata(finish(*a));
        check(
            a->scrub_media().clean() && a->read(0, expected.size() / unit) == expected,
            "only good replica preserved"
        );
        a->begin_maintenance(scrub, fast);
        check(finish(*a).clean(), "metadata repair is idempotent");
    }
}

void metadata_repair_cuts(unsigned layout)
{
    const auto config = configs.at(layout);
    v9_rig base(config, 8, 32_MiB, geometry);
    const file_model expected{
        {"alpha", model(config.data_members() * unit, 153)},
        {"beta", model((config.data_members() + 1) * unit, 299)}
    };
    {
        auto a = base.create(6, unit);
        a->create_volume("files", 4);
        {
            shora_fs fs(*a, "files", shora_fs::mode::format, 128, 3);
            for (const auto& [name, data] : expected)
            {
                fs.write(fs.create(name).ino, 0, data);
            }
            fs.sync();
        }
        a->checkpoint();
        break_log(base, *a, config, 1);
        base.metadata.media[0]->corrupt(a->journal_layout().epoch % 2 * checkpoint_store::bank_size);
        break_pages(base, "tauSHORA-native-page", 1);
        break_pages(base, "tauSHORA-index-page", 1);
        break_pages(base, "tauSHORA-tail", 1);
    }
    const auto repair = [](v9_rig& live)
    {
        stripe_array::start_repair(checkpoint_store::assemble(live.metadata.devices), live.devices, fast);
        auto a = live.open();
        check_metadata(finish(*a));
        check(a->scrub_media().clean(), "clean after offline repair");
    };
    v9_rig reference(base);
    repair(reference);
    const auto last = reference.metadata.scheduler->events;
    check(last > 0, "metadata publication writes");
    for (std::size_t site = 0; site < last; ++site)
    {
        for (auto fault : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn})
        {
            v9_rig live(base);
            live.metadata.scheduler->plan = fault_plan{site, fault, 511};
            bool cut = false;
            try
            {
                repair(live);
            }
            catch (const power_cut_event&)
            {
                cut = true;
            }
            check(cut, "metadata repair cut reached");
            check_caches(live, site, [&](v9_rig& cold) { verify_metadata_cut(cold, expected); });
        }
    }
    std::cout << "  " << 3ULL * 17 * last << " metadata recoveries across " << last << " events " << config.name()
              << '\n';
}

void scrub_repair_tests()
{
    for (auto config : configs)
    {
        erasures(config);
        if (config.parity())
        {
            bounded_steps(config);
            interrupted_copy(config, false);
            interrupted_copy(config, true);
        }
    }
    mixed_bands();
    pacing();
    invalidation();
}

void scrub_repair_cuts(unsigned layout, bool background)
{
    const auto config = configs.at(layout);
    v9_rig base(config, 5, 16_MiB, geometry);
    const file_model expected{
        {"alpha", model(config.data_members() * unit, 153)},
        {"beta", model((config.data_members() + 1) * unit, 299)}
    };
    std::uint32_t source = 0;
    {
        auto a = base.create(4, unit);
        a->create_volume("files", 4);
        {
            shora_fs fs(*a, "files", shora_fs::mode::format, 128, 3);
            for (const auto& [name, data] : expected)
            {
                fs.write(fs.create(name).ino, 0, data);
            }
            fs.sync();
        }
        a->checkpoint();
        source = a->zone_bands()[0];
        // Erase one half of each mirror pair, one data shard, or data plus Q.
        damage(base, source, 0, layout == 0 ? 3U : layout == 1 ? 1U : 9U);
    }
    const auto repair = [&](stripe_array& a)
    {
        if (!background)
        {
            a.begin_maintenance(scrub, fast);
            check(finish(a).repaired_zones == 1, "fault-free repair");
            return;
        }
        verify_files(a, expected);
        check(a.read_stats().repair_depth == 1, "reads queue one band");
        for (unsigned n = 0; n < 64 && a.read_repair_pending(); ++n)
        {
            a.tick();
            std::this_thread::sleep_for(std::chrono::microseconds(300));
        }
        check(!a.read_repair_pending() && a.read_stats().repairs[0].repaired == 1, "read repair finished");
    };
    v9_rig reference(base);
    auto control = reference.open();
    const auto first = reference.metadata.scheduler->events;
    repair(*control);
    const auto last = reference.metadata.scheduler->events;
    check(first < last && !reference.media[0]->zones[source].wp, "includes reclamation after publication");

    for (auto site = first; site < last; ++site)
    {
        for (auto fault : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn})
        {
            v9_rig live(base);
            auto a = live.open();
            live.metadata.scheduler->plan = fault_plan{site, fault, 511};
            bool cut = false;
            try
            {
                repair(*a);
            }
            catch (const power_cut_event&)
            {
                cut = true;
            }
            check(cut, "repair cut reached");
            check_caches(live, site, [&](v9_rig& cold) { verify_cut(cold, source, expected); });
        }
    }
    std::cout << "  " << 3ULL * 17 * (last - first) << " repair recoveries across " << last - first << " events "
              << config.name() << '\n';
}

void scrub_repair_files(bool background)
{
    for (auto config : configs)
    {
        if (!config.parity())
        {
            continue;
        }
        v9_rig rig(config, 9, 32_MiB, geometry);
        auto a = rig.create(7, unit);
        a->create_volume("files", 7);
        file_model files;
        {
            shora_fs fs(*a, "files", shora_fs::mode::format, 256, 3);
            const auto stable = fs.create("stable").ino;
            const auto changing = fs.create("changing").ino;
            const auto other = fs.create("other").ino;
            files["stable"] = model(a->stripe_bytes() * geometry.capacity_blocks, 7);
            files["changing"] = model(8 * a->stripe_bytes(), 109);
            files["other"] = model(4 * a->stripe_bytes(), 131);
            fs.write(stable, 0, files.at("stable"));
            fs.write(changing, 0, files.at("changing"));
            fs.write(other, 0, files.at("other"));
            fs.sync();
            const auto old = a->zone_bands()[0];
            damage(rig, old, 2, 1);
            fs_jobs jobs(fs);
            if (background)
            {
                check(fs.read(stable, 0, files.at("stable").size()) == files.at("stable"), "read and queue");
                check(a->read_stats().repair_depth == 1, "one live file repair");
                a->step_read_repair();
                a->step_read_repair();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                a->step_read_repair();
            }
            else
            {
                jobs.begin_scrub(fast);
                check(!jobs.step() && jobs.status().repair_kib_per_second == fast, "mounted repair");
                check(!jobs.step(unit), "reserve repair spare");
                std::this_thread::sleep_for(a->maintenance_delay());
                check(!jobs.step(unit), "first stripe copied");
            }
            check(
                std::ranges::any_of(rig.media[0]->zones, [](const auto& z) { return z.wp == unit; }),
                "partial copy before GC"
            );
            const auto patch = model(unit, 383);
            fs.write(changing, unit, patch);
            std::ranges::copy(patch, files.at("changing").begin() + unit);
            fs.sync();
            check(fs.collect() && fs.stats().relocated, "GC between repair quanta");
            if (!background)
            {
                fs.sync();
                a->checkpoint();
                break_pages(rig, "tauSHORA-index-page", 1);
            }
            const auto pending = [&]
            { return background ? a->read_repair_pending() : jobs.status().type != fs_job_status::kind::idle; };
            for (unsigned n = 0; n < 256 && pending(); ++n)
            {
                if (background)
                {
                    std::this_thread::sleep_for(std::chrono::microseconds(300));
                    a->step_read_repair();
                }
                else
                {
                    std::this_thread::sleep_for(a->maintenance_delay());
                    jobs.step(unit);
                }
                if (n < 4)
                {
                    const auto next = model(unit, 91 + n);
                    fs.write(other, n * unit, next);
                    std::ranges::copy(next, std::span(files.at("other")).subspan(n * unit).begin());
                }
            }
            fs.sync();
            check(!pending() && a->zone_bands()[0] != old, "repair published during collection and writes");
            if (background)
            {
                check(a->read_stats().repairs[0].repaired == 1, "background copy credited");
            }
            else
            {
                const auto report = a->maintenance_report();
                check(
                    report.resolved() && report.repaired_zones == 1 && report.repaired_metadata,
                    "completed mixed scrub"
                );
                check(fs.affected_files(report).ranges.at(0).ino == stable, "repair finding still names its owner");
            }
        }
        a.reset();
        rig.restart();
        auto ro = rig.open(false);
        check(ro->scrub_media().clean(), "all cold shards after collection");
        verify_files(*ro, files);
    }
}
} // namespace tau::shora::test
