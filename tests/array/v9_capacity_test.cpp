// Capacity and recovery on the native path. No block devices or backing files.
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <bit>
#include <chrono>

#include <sys/resource.h>

namespace tau::shora::test
{
namespace
{
using timer = std::chrono::steady_clock;
constexpr auto sector = 4_KiB;
constexpr auto unit = 64_KiB;
constexpr auto member_zone = 256_MiB;
constexpr auto last = hc620_logical - 1;

double elapsed_ms(timer::time_point begin)
{
    return std::chrono::duration<double, std::milli>(timer::now() - begin).count();
}

template <class F>
void refused(const v9_rig& rig, F&& operation)
{
    const auto events = rig.metadata.scheduler->events;
    rejects(std::forward<F>(operation));
    check(events == rig.metadata.scheduler->events, "v9 refusal must precede writes, flushes or zone commands");
}

// Physical backing is independent of band placement. Exercise both ends of
// the final physical zone, including its last sector, without filling 14 TB.
void sparse_contract()
{
    v9_rig rig({raid_layout::raid10, 4});
    const auto top = hc620_physical * member_zone;
    const auto start = top - member_zone;
    const byte_buffer first(sector, 61);
    const byte_buffer second(sector, 143);
    auto& z = *rig.simulated[0];
    check(z.size() == top && z.is_zero(0, top), "full-scale sparse device starts empty");
    z.write(start, first);
    check(!z.is_zero(0, top) && z.read(start, sector) == first, "sparse scan sees unflushed data");
    auto dropped = rig.fork(power_cut_policy::drop_all);
    auto persisted = rig.fork(power_cut_policy::persist_all);
    check(dropped.devices[0]->read(start, sector) == byte_buffer(sector), "cut drops an unflushed member write");
    check(dropped.media[0]->zones.back().wp == sector, "member pointer may precede durable data");
    check(persisted.devices[0]->read(start, sector) == first, "alternate cut preserves volatile data");
    z.flush();
    persisted.media[0]->corrupt(start + 7);
    check(z.read(start, sector) == first, "forked durable pages have independent updates");
    // Model a partially used zone whose pointer is one sector from its end.
    rig.media[0]->zones.back().wp = member_zone - sector;
    z.write_fua(top - sector, second);
    check(
        z.report_zone(hc620_physical - 1).state == zone_state::full && z.read(top - sector, sector) == second,
        "physical last sector advances to full without wrapping"
    );
    refused(rig, [&] { z.write(top, first); });
    z.manage_zone(hc620_physical - 1, zone_op::reset);
    check(
        z.report_zone(hc620_physical - 1).wp == 0 && z.read(top - sector, sector) == second,
        "reset retains stale media bytes"
    );

    auto& cmr = *rig.metadata.simulated[0];
    constexpr auto end = hc620_cmr - sector;
    cmr.write(end, first);
    cmr.write_fua(end + 512, std::span(second).first(512));
    cmr.flush();
    auto merged = first;
    std::fill_n(merged.begin() + 512, 512, second.front());
    check(cmr.read(end, sector) == merged, "FUA supersedes only the overlapping CMR bytes");
    cmr.write(end, byte_buffer(sector));
    check(cmr.is_zero(0, hc620_cmr), "newer cached zero shadows stale CMR data");
    check(
        !rig.fork(power_cut_policy::drop_all).metadata.devices[0]->is_zero(0, hc620_cmr),
        "discarding a volatile zero exposes the earlier durable page"
    );
}

void check_v8_limits()
{
    v9_rig rig({raid_layout::raid10, 4});
    array_options options;
    options.journal_bytes = 4_MiB;
    refused(rig, [&] { stripe_array bad(rig.metadata.create(), rig.devices, 941, unit, false, options); });
    refused(rig, [&] { stripe_array bad(rig.metadata.create(), rig.devices, 1025, unit, false, options); });
    options.format_version = 10;
    refused(rig, [&] { stripe_array bad(rig.metadata.create(), rig.devices, 940, unit, false, options); });
    options.format_version = 8;
    {
        stripe_array v8(rig.metadata.create(), rig.devices, 940, unit, false, options);
        check(v8.format_version() == 8, "explicit v8 still creates a v8 array");
        v8.append(939, byte_buffer(sector, 18), true);
        refused(rig, [&] { v8.grow_pool(1); });
    }
    rig.restart();
    auto v8 = rig.open(false);
    check(
        v8->format_version() == 8 && v8->read(v8->report_zones().back().start, 1) == byte_buffer(sector, 18),
        "v8 replay stays compatible at its checkpoint limit"
    );
}

using samples = std::map<std::uint32_t, byte_buffer>;

void verify(const stripe_array& a, const samples& expected, std::uint32_t count)
{
    check(a.format_version() == 9 && a.logical_zone_limit() == hc620_logical, "v9 preserves the four-band reserve");
    check(a.report_volume("all").size() == count, "v9 volume zone count survives growth and assembly");
    const auto bands = a.zone_bands();
    std::set<std::uint32_t> owners;
    for (const auto& [zone, data] : expected)
    {
        const auto r = a.report_volume_zone("all", zone);
        check(r.wp - r.start == data.size() / sector, "sealed stripes and tail have the exact recovered WP");
        check(
            a.read_volume("all", r.start, static_cast<std::uint32_t>(data.size() / sector)) == data,
            "v9 preserves sealed data plus the partial stripe"
        );
        check(
            bands.at(zone) < hc620_physical && owners.insert(bands[zone]).second,
            "v9 sparse samples own distinct bands"
        );
    }
    const auto sums = a.checksum_stats();
    check(sums && sums->entries == expected.size(), "one protected checksum entry per sealed stripe");
}

std::uint64_t touched(const v9_rig& rig)
{
    std::uint64_t pages = 0;
    for (const auto& image : rig.metadata.media)
    {
        pages += image->pages.size();
    }
    return pages * v9_media::page_size;
}

// Optional heavier check. A complete last zone traverses every real stripe
// and checksum update, including the final key of the usable logical domain.
void fill_last(v9_rig& rig, const byte_buffer& prefix, std::size_t already_sealed)
{
    const auto begin = timer::now();
    auto a = rig.open();
    const auto r = a->report_volume_zone("all", last);
    const auto stripe = a->stripe_bytes();
    const auto chunk = (1_MiB / stripe) * stripe;
    const byte_buffer zeros(chunk);
    auto at = r.wp;
    const auto stop = r.start + r.capacity - stripe / sector;
    while (at < stop)
    {
        const auto n = std::min<std::uint64_t>(stop - at, chunk / sector);
        const auto wrote = a->append_volume("all", last, std::span(zeros).first(n * sector));
        require(wrote == at, errc::corrupt, "last logical zone write skipped sectors");
        at += n;
    }
    byte_buffer final(stripe);
    for (std::size_t i = 0; i < final.size(); ++i)
    {
        final[i] = static_cast<std::uint8_t>(1 + (i / sector * 13 + i % 211) % 251);
    }
    check(a->append_volume("all", last, final, {}, true) == stop, "FUA seals final usable stripe");
    refused(rig, [&] { a->append_volume("all", last, byte_buffer(sector, 1)); });
    a->checkpoint();
    a.reset();
    rig.restart();
    const auto cold = rig.open(false);
    const auto report = cold->report_volume_zone("all", last);
    check(report.state == zone_state::full && report.wp == r.start + r.capacity, "full zone survives checkpoint");
    check(
        cold->checksum_stats()->entries == already_sealed - 1 + member_zone / unit,
        "checksum tree covers the last stripe"
    );
    check(
        cold->read_volume("all", r.start, static_cast<std::uint32_t>(prefix.size() / sector)) == prefix,
        "old partial tail is sealed into the next stripe"
    );
    check(
        cold->read_volume("all", stop, static_cast<std::uint32_t>(stripe / sector)) == final,
        "last checksum path verifies every final shard"
    );
    rusage usage{};
    check(getrusage(RUSAGE_SELF, &usage) == 0, "query peak memory after final-zone fill");
    std::cout << "  v9-final-zone," << rig.metadata.config.name() << ',' << r.capacity * sector << ','
              << member_zone / unit << ',' << elapsed_ms(begin) << ',' << usage.ru_maxrss << '\n';
}

void full_geometry(raid_config config)
{
    v9_rig rig(config);
    const auto usable = member_zone * config.data_members();
    const auto stride = std::bit_ceil(usable) / sector;
    const auto logical = usable * hc620_logical;
    const auto stripe = unit * config.data_members();
    array_options options;
    options.journal_bytes = 128_MiB;
    options.dirty_page_limit = 16384;
    refused(rig, [&] { rig.create(hc620_logical + 1, unit, options); });
    v9_rig small(config, hc620_physical, 1_GiB);
    refused(small, [&] { small.create(hc620_logical, unit, options); });

    const auto started = timer::now();
    auto a = rig.create(940, unit, options);
    a->create_volume("all", 940);
    samples expected;
    auto sample = [&](std::uint32_t zone)
    {
        const auto r = a->report_volume_zone("all", zone);
        check(
            r.length == stride && r.start == zone * stride && r.capacity * sector == usable,
            "64-bit logical zone starts and layout-specific capacity"
        );
        auto& bytes = expected[zone];
        bytes.resize(stripe + sector);
        for (std::size_t i = 0; i < bytes.size(); ++i)
        {
            bytes[i] =
                static_cast<std::uint8_t>(1 + (static_cast<std::size_t>(zone) * 29 + i / unit * 11 + i % 239) % 251);
        }
        check(a->append_volume("all", zone, bytes) == r.start, "v9 append addresses the requested logical zone");
    };
    sample(0);
    sample(939);
    a->flush();
    auto grow = [&](std::uint32_t extra)
    {
        a->grow_pool(extra);
        a->grow_volume("all", extra);
    };
    grow(1);
    sample(940);
    grow(84);
    sample(1023);
    sample(1024);
    a->checkpoint();
    verify(*a, expected, 1025);
    grow(hc620_logical - 1025);
    sample(last);
    a->checkpoint();
    const auto epoch = a->journal_layout().epoch;
    const auto budget = a->checkpoint_budget();
    const auto cmr = a->metadata_bytes();
    check(a->journal_layout().reserved_spares == 4 && cmr <= hc620_cmr, "four spares and CMR reservation fit");
    check(
        budget.fits() && budget.map_required_bytes > checkpoint_store::max_payload
            && budget.required_bytes <= checkpoint_store::max_payload,
        "paged v9 directory fits the legacy root envelope"
    );
    check(
        a->checksum_stats()->total_pages >= (hc620_logical * (member_zone / unit) + 63) / 64,
        "checksum arena covers every stripe of the full growable volume"
    );
    refused(rig, [&] { a->grow_pool(1); });
    refused(rig, [&] { a->grow_pool(UINT32_MAX); });
    refused(rig, [&] { a->grow_volume("all", 1); });
    refused(rig, [&] { a->append_volume("all", hc620_logical, byte_buffer(sector, 44)); });
    refused(rig, [&] { a->append(hc620_logical, byte_buffer(sector, 54)); });
    refused(rig, [&] { a->read_volume("all", stride * hc620_logical, 1); });
    check(
        a->read_volume("all", last * stride + usable / sector - 1, 1) == byte_buffer(sector),
        "last usable logical sector is addressable"
    );
    // Leave an uncheckpointed tail extension in the HDD journal.
    const byte_buffer delta(sector, 206);
    a->append_volume("all", last, delta, {}, true);
    expected[last].insert(expected[last].end(), delta.begin(), delta.end());
    check(a->journal_layout().epoch == epoch, "last-zone FUA lands in the current journal");
    const auto build_ms = elapsed_ms(started);
    a.reset();
    rig.restart();
    const auto begin = timer::now();
    auto cold = rig.open(false);
    const auto recovery_ms = elapsed_ms(begin);
    std::uint64_t cmr_reads = 0;
    std::uint64_t data_reads = 0;
    for (std::uint32_t i = 0; i < config.members; ++i)
    {
        cmr_reads += rig.metadata.simulated[i]->read_bytes;
        data_reads += rig.simulated[i]->data.read_bytes;
    }
    check(rig.metadata.scheduler->events == 0, "cold read-only assembly emits no member mutations");
    check(cold->metadata_bytes() == cmr, "assembly retains exact CMR reservation");
    verify(*cold, expected, hc620_logical);
    const auto sums = cold->checksum_stats();
    const auto physical = touched(rig);
    cold.reset();
    auto writable = rig.open();
    writable->checkpoint();
    check(writable->journal_layout().epoch > epoch, "checkpoint rotates the journal epoch");
    writable.reset();
    rig.restart();
    auto reopened = rig.open(false);
    verify(*reopened, expected, hc620_logical);

    rusage usage{};
    check(getrusage(RUSAGE_SELF, &usage) == 0, "query peak process memory");
    std::cout << "  v9-capacity," << config.name() << ',' << logical << ',' << cmr << ',' << physical << ','
              << budget.required_bytes << ',' << budget.map_required_bytes << ',' << sums->total_pages << ','
              << sums->used_pages << ',' << sums->allocator_bytes << ',' << cmr_reads << ',' << data_reads << ','
              << build_ms << ',' << recovery_ms << ',' << usage.ru_maxrss << '\n';
    reopened.reset();
    if (const auto* dense = std::getenv("TAU_SHORA_V9_DENSE_LAST"); dense && std::string_view(dense) == "1")
    {
        fill_last(rig, expected.at(last), expected.size());
    }
}
} // namespace

void native_v9_capacity_tests()
{
    sparse_contract();
    check_v8_limits();
    for (const auto layout : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        full_geometry({layout, 4});
    }
}
} // namespace tau::shora::test
