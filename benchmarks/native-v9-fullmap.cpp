// Full-domain v9 map and replay with sparse, volatile-cache-aware members.
// Unlike the dense checksum benchmark, these are real native arrays.
#include "../tests/support/v9.hpp"

#include <bit>
#include <charconv>
#include <chrono>
#include <iostream>
#include <numeric>
#include <set>

#include <sys/resource.h>

using namespace tau::shora;
using namespace tau::shora::test;

namespace
{
constexpr auto sector = hc620_geometry.block_size;
constexpr auto unit = 64_KiB;
using timer = std::chrono::steady_clock;

double elapsed(timer::time_point start)
{
    return std::chrono::duration<double>(timer::now() - start).count();
}

long peak_kib()
{
    rusage usage{};
    check(getrusage(RUSAGE_SELF, &usage) == 0, "cannot measure peak RSS");
    return usage.ru_maxrss;
}

array_options options()
{
    array_options opt;
    opt.journal_bytes = 32_MiB;
    opt.staging = false;
    return opt;
}

std::string owner(std::uint32_t i)
{
    auto id = std::to_string(i);
    return std::string(128 - id.size(), '0') + id;
}

struct trial
{
    raid_config layout;
    std::uint64_t stripe = unit * layout.data_members();
    std::uint64_t capacity = hc620_geometry.zone_blocks * layout.data_members();
    std::uint64_t stride = std::bit_ceil(capacity);

    byte_buffer record(std::uint32_t zone) const;
    void damaged_directory(v9_rig& rig, std::uint32_t zones) const;
    void ownership(std::uint32_t zones) const;
    void reset_cuts(const v9_rig& source, std::span<const std::uint32_t> order, std::size_t writes) const;
    void replay(std::uint32_t zones) const;
    void allocated(std::uint32_t zones) const;
};

byte_buffer trial::record(std::uint32_t zone) const
{
    // Each data unit carries a distinct logical address. The rest of
    // the stripe is zero, but submitted and verified in its entirety.
    byte_buffer data(stripe);
    for (unsigned i = 0; i < layout.data_members(); ++i)
    {
        data[i * unit] = static_cast<std::uint8_t>(zone);
        data[i * unit + 1] = static_cast<std::uint8_t>(zone >> 8);
        data[i * unit + 2] = static_cast<std::uint8_t>(i + 1);
    }
    return data;
}

// Select an actual referenced page near the end of the ownership table.
void trial::damaged_directory(v9_rig& rig, std::uint32_t zones) const
{
    auto store = checkpoint_store::assemble(rig.metadata.devices, false);
    decoder d{store.payload()};
    check(d.string() == "tauSHORA-native" && d.u32() == 9 && d.u32() == 1 && d.u32() == zones + 4, "wrong map root");
    const auto base = d.u64();
    check(d.u64() == store.membership_epoch(), "wrong membership");
    const auto bytes = d.u32();
    const auto pages = d.u32();
    check(bytes >= zones * (37 + 140) && pages == (bytes + 3999) / 4000, "incomplete ownership map");
    // RFC 0042. Header, zone rows, count, then one 140-byte owner
    // record per zone. Target the page with the last volume name.
    const auto target = (67 + 37 * zones + 4 + 140 * (zones - 1) + 4) / 4000;
    std::uint32_t slot = UINT32_MAX;
    for (std::uint32_t page = 0; page < pages; ++page)
    {
        check(d.u64() <= store.sequence(), "future map page");
        const auto address = d.u32();
        check(address / 2 == page, "map slot pair mismatch");
        if (page == target)
        {
            slot = address;
        }
        d.u32();
    }
    d.end();
    check(slot != UINT32_MAX, "last owner page missing");
    const auto offset = checkpoint_store::media_size + base + slot * 4_KiB + 96;
    // The reader spreads 128-page windows across the members.
    const auto first = target / 128 % layout.members;
    rig.metadata.media[first]->corrupt(offset);
    {
        auto a = rig.open(false);
        check(
            a->volume_ids().size() == zones
                && a->read_volume(owner(zones - 1), 0, stripe / sector) == record(zones - 1),
            "single damaged replica lost the last owner"
        );
    }
    for (unsigned i = 0; i < layout.members; ++i)
    {
        if (i != first)
        {
            rig.metadata.media[i]->corrupt(offset);
        }
    }
    try
    {
        rig.open(false);
        check(false, "missing map page was silently substituted");
    }
    catch (const error& e)
    {
        check(e.code == errc::unavailable, "unexpected missing map page error");
    }
    check(!rig.metadata.scheduler->events, "cold checks modified damaged media");
    std::cout << "map_bytes=" << bytes << " map_pages=" << pages << " fallback=ok all_bad=rejected\n";
}

void trial::ownership(std::uint32_t zones) const
{
    v9_rig rig(layout, zones + 4);
    const auto start = timer::now();
    const auto stripes = std::min(zones, 128U);
    std::vector<bool> sealed(zones);
    std::vector<std::uint32_t> bands;
    {
        auto a = rig.create(zones, unit, options());
        std::map<std::string, std::uint32_t> owners;
        for (std::uint32_t i = 0; i < zones; ++i)
        {
            owners.emplace(owner(i), 1);
        }
        a->initialize_volumes(owners);
        for (std::uint32_t i = 0; i < stripes; ++i)
        {
            const auto z = i * (zones - 1) / (stripes - 1);
            sealed[z] = true;
            check(a->append_volume(owner(z), 0, record(z)) == 0, "owner write offset");
        }
        a->checkpoint();
        bands = a->zone_bands();
    }
    rig.restart();
    std::uint64_t issued = UINT64_MAX;
    auto opt = options();
    opt.test_hook = [&](std::string_view point, std::uint64_t value)
    {
        if (point == "read.issued")
        {
            issued = value;
        }
        return false;
    };
    const auto cold = timer::now();
    {
        auto a = rig.open(false, opt);
        const auto open = elapsed(cold);
        const auto ids = a->volume_ids();
        const auto reports = a->report_zones();
        check(ids.size() == zones && reports.size() == zones && a->zone_bands() == bands, "cold map changed");
        std::set<std::uint32_t> unique;
        const byte_buffer zero(sector);
        for (std::uint32_t z = 0; z < zones; ++z)
        {
            check(ids[z] == owner(z), "wrong owner directory");
            const auto& r = reports[z];
            const auto local = a->report_volume(ids[z]);
            const auto wp = sealed[z] ? stripe / sector : 0;
            check(
                r.start == stride * z && r.wp == r.start + wp && r.capacity == capacity && !r.generation
                    && r.state == (sealed[z] ? zone_state::closed : zone_state::empty) && local.size() == 1
                    && local.front().wp == wp && local.front().state == r.state,
                "owner zone mismatch"
            );
            check(
                sealed[z] ? bands[z] < zones + 4 && unique.insert(bands[z]).second : bands[z] == UINT32_MAX,
                "unexpected allocation"
            );
            // Zeroes alone cannot distinguish two unallocated extents.
            issued = UINT64_MAX;
            const auto data = a->read_volume(ids[z], 0, sealed[z] ? stripe / sector : 1);
            check(issued == z && data == (sealed[z] ? record(z) : zero), "misdirected volume read");
        }
        check(
            unique.size() == stripes
                && require_value(a->checksum_stats(), errc::corrupt, "missing checksum index").entries == stripes,
            "wrong checksum count"
        );
        check(!rig.metadata.scheduler->events, "read-only owner verification wrote media");
        std::cout << "owners=" << zones << " verified_routes=" << ids.size() << " sealed=" << stripes
                  << " open_s=" << open << " total_s=" << elapsed(start) << " peak_kib=" << peak_kib() << '\n';
    }
    damaged_directory(rig, zones);
}

// Interrupt an unacknowledged multi-group reset at its first and last
// member FUA. Either intact generation is acceptable, never a mixed map.
void trial::reset_cuts(const v9_rig& source, std::span<const std::uint32_t> order, std::size_t writes) const
{
    const auto zones = static_cast<std::uint32_t>(order.size());
    check(writes > 0 && writes <= layout.members, "unexpected journal placement");
    for (const auto cut : std::set<std::size_t>{0, writes - 1})
    {
        v9_rig live(source);
        {
            auto a = live.open(true);
            auto lease = a->acquire_volume("all");
            auto& scheduler = *live.metadata.scheduler;
            const auto point = scheduler.events + cut;
            scheduler.plan = fault_plan{point, fault_kind::torn, 511};
            try
            {
                a->reset_volume_zones("all", order, lease);
                check(false, "journal FUA fault did not fire");
            }
            catch (const power_cut_event&)
            {
                check(scheduler.trace.at(point).find(":fua:") != std::string::npos, "unexpected journal fault point");
            }
        }
        auto cold = live.fork(power_cut_policy::drop_all);
        auto a = cold.open(false);
        const auto reports = a->report_volume("all");
        const auto bands = a->zone_bands();
        check(reports.size() == zones && bands.size() == zones, "wrong interrupted reset domain");
        const auto generation = reports.front().generation;
        check(generation <= 1, "invented reset generation");
        for (std::uint32_t z = 0; z < zones; ++z)
        {
            const auto& r = reports[z];
            const bool written = z == 0 || z == zones / 2 || z == zones - 1;
            const bool old = !generation && written;
            check(
                r.generation == generation && r.start == stride * z && r.wp == r.start + (old ? stripe / sector : 0)
                    && r.state == (old ? zone_state::closed : zone_state::empty)
                    && (old ? bands[z] < zones + 4 : bands[z] == UINT32_MAX),
                "interrupted reset recovered mixed generations"
            );
            if (written)
            {
                check(
                    a->read_volume("all", r.start, stripe / sector) == (old ? record(z) : byte_buffer(stripe)),
                    "interrupted reset lost data"
                );
            }
        }
        check(!cold.metadata.scheduler->events, "interrupted replay wrote media");
        std::cout << " cut_" << cut << "_generation=" << generation;
    }
}

void trial::replay(std::uint32_t zones) const
{
    v9_rig rig(layout, zones + 4);
    std::uint64_t epoch = 0;
    {
        auto a = rig.create(zones, unit, options());
        a->create_volume("all", zones);
        auto lease = a->acquire_volume("all");
        for (const auto z : {0U, zones / 2, zones - 1})
        {
            a->append_volume("all", z, record(z), lease);
        }
        a->checkpoint();
        epoch = a->journal_layout().epoch;
        const auto before = a->concurrency_stats();
        std::vector<std::uint32_t> reverse(zones);
        std::iota(reverse.rbegin(), reverse.rend(), 0U);
        auto source = rig.fork(power_cut_policy::drop_all);
        const auto start = rig.metadata.scheduler->events;
        a->reset_volume_zones("all", reverse, lease);
        const auto stats = a->concurrency_stats();
        check(
            a->journal_layout().epoch == epoch && stats.journal_transactions == before.journal_transactions + 1,
            "reset did not leave a single replayable transaction"
        );
        std::cout << "reset_zones=" << zones << " journal_groups=" << stats.journal_groups - before.journal_groups;
        const auto& trace = rig.metadata.scheduler->trace;
        auto writes = std::size_t{0};
        while (start + writes < trace.size() && trace[start + writes].find(":fua:") != std::string::npos)
        {
            ++writes;
        }
        reset_cuts(source, reverse, writes);
    }
    const auto verify = [&](v9_rig& image, bool folded)
    {
        auto a = image.open(false);
        check(folded ? a->journal_layout().epoch > epoch : a->journal_layout().epoch == epoch, "wrong reset epoch");
        const auto reports = a->report_volume("all");
        const auto bands = a->zone_bands();
        check(reports.size() == zones && bands.size() == zones, "wrong replay domain");
        for (std::uint32_t z = 0; z < zones; ++z)
        {
            const auto& r = reports[z];
            check(
                r.generation == 1 && r.start == stride * z && r.wp == r.start && r.state == zone_state::empty
                    && bands[z] == UINT32_MAX,
                "partial reset replay"
            );
        }
        for (const auto z : {0U, zones / 2, zones - 1})
        {
            check(a->read_volume("all", stride * z, stripe / sector) == byte_buffer(stripe), "stale data after reset");
        }
        check(!image.metadata.scheduler->events, "read-only replay wrote media");
    };
    rig.restart();
    const auto cold = timer::now();
    verify(rig, false);
    std::cout << " replay_verify_s=" << elapsed(cold);
    rig.metadata.scheduler->plan = fault_plan{0, fault_kind::torn, 511};
    try
    {
        rig.open(true);
        check(false, "writable recovery missed injected fault");
    }
    catch (const power_cut_event&)
    {
        const auto& first = rig.metadata.scheduler->trace.front();
        check(first.find(":write:") != std::string::npos, "wrong recovery tear point");
    }
    auto retry = rig.fork(power_cut_policy::drop_all);
    verify(retry, false);
    retry.open(true).reset();
    retry.restart();
    verify(retry, true);
    std::cout << " torn_retry=ok folded=ok peak_kib=" << peak_kib() << '\n';
}

// This domain exercises a fully assigned band allocator. Write one
// complete stripe per zone, then issue FINISH to free active-zone slots.
void trial::allocated(std::uint32_t zones) const
{
    v9_rig rig(layout, zones + 4);
    const auto start = timer::now();
    std::vector<std::uint32_t> bands;
    const byte_buffer tail(sector, 0xb9);
    std::uint64_t epoch = 0;
    {
        auto a = rig.create(zones, unit, options());
        a->create_volume("all", zones);
        for (std::uint32_t i = 0; i < zones; ++i)
        {
            const auto z = zones - 1 - i;
            check(a->append_volume("all", z, record(z)) == stride * z, "dense allocation offset");
            if (z)
            {
                a->manage_volume("all", z, zone_op::finish);
            }
        }
        a->checkpoint();
        bands = a->zone_bands();
        epoch = a->journal_layout().epoch;
        a->append_volume("all", 0, tail, {}, true);
        check(a->journal_layout().epoch == epoch, "FUA tail was not left in journal");
    }
    const auto build = elapsed(start);
    for (bool missing : {false, true})
    {
        if (missing && layout.layout == raid_layout::stripe)
        {
            continue;
        }
        if (missing)
        {
            rig.restart({0});
        }
        else
        {
            rig.restart();
        }
        const auto cold = timer::now();
        auto a = rig.open(false);
        const auto open = elapsed(cold);
        const auto reports = a->report_volume("all");
        check(a->zone_bands() == bands && reports.size() == zones && bands.size() == zones, "cold allocation changed");
        check(
            a->journal_layout().epoch == epoch
                && require_value(a->checksum_stats(), errc::corrupt, "missing checksum index").entries == zones,
            "lost stripe checksums"
        );
        std::set<std::uint32_t> used;
        for (std::uint32_t z = 0; z < zones; ++z)
        {
            const auto& r = reports[z];
            const auto band = bands[z];
            check(band < zones + 4 && used.insert(band).second, "duplicate or missing band");
            check(
                r.start == stride * z && r.wp == r.start + (z ? capacity : (stripe + sector) / sector)
                    && r.state == (z ? zone_state::full : zone_state::closed),
                "wrong dense write pointer"
            );
            for (const auto& d : rig.devices)
            {
                check(d->report_zone(band).wp == (z ? 256_MiB : unit), "wrong member write pointer");
            }
            check(a->read_volume("all", r.start, stripe / sector) == record(z), "wrong sealed stripe");
        }
        for (std::uint32_t band = 0; band < zones + 4; ++band)
        {
            if (!used.contains(band))
            {
                for (const auto& d : rig.devices)
                {
                    const auto spare = d->report_zone(band);
                    check(!spare.wp && spare.state == zone_state::empty, "a spare band was consumed");
                }
            }
        }
        check(zones + 4 <= 1024 || a->journal_layout().reserved_spares == 4, "v9 reserve changed");
        check(a->read_volume("all", stripe / sector, 1) == tail, "lost journal tail");
        check(!rig.metadata.scheduler->events, "read-only allocation verification wrote media");
        std::cout << "allocated=" << used.size() << " physical=" << zones + 4 << " missing=" << missing
                  << " fill_s=" << build << " open_s=" << open << " verify_including_open_s=" << elapsed(cold)
                  << " peak_kib=" << peak_kib() << '\n';
    }
}

std::uint32_t count(std::string_view arg)
{
    std::uint32_t n = 0;
    const auto parsed = std::from_chars(arg.begin(), arg.end(), n);
    require(
        parsed.ec == std::errc{} && parsed.ptr == arg.end() && n >= 3 && n <= hc620_logical,
        errc::invalid,
        "invalid logical zone count"
    );
    return n;
}
} // namespace

int main(int argc, char** argv)
try
{
    if (argc != 3 && argc != 4)
    {
        std::cerr << "usage: shora_native_v9_fullmap MAP_ZONES(3..51628) ALLOCATED_ZONES(3..51628) "
                     "[raid0|raid10|raid5|raid6]\n";
        return 2;
    }
    std::cout << std::unitbuf;
    const auto zones = count(argv[1]);
    const auto bands = count(argv[2]);
    bool ran = false;
    for (const auto kind : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        const trial test{{kind, 4}};
        if (argc == 4 && std::string_view(argv[3]) != test.layout.name())
        {
            continue;
        }
        std::cout << "layout=" << test.layout.name() << '\n';
        test.ownership(zones);
        test.replay(zones);
        test.allocated(bands);
        ran = true;
    }
    require(ran, errc::invalid, "invalid RAID layout");
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
