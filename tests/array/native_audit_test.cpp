#include <tau/shora/fs/shora_fs.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

namespace tau::shora::test
{
namespace
{
constexpr auto aux = checkpoint_store::media_size;
constexpr physical_geometry geometry{4096, 32, 28, 0, 0};
constexpr raid_config parity{raid_layout::raid5, 4};

native_media_audit inspect(v9_rig& rig, bool repair = false)
{
    return stripe_array::audit_media(checkpoint_store::assemble(rig.metadata.devices, repair), rig.devices, repair);
}

struct sample
{
    v9_rig rig;
    byte_buffer data;
    std::uint64_t physical{}, root{}, map{}, index{}, journal{};
    std::size_t journal_slot{};

    explicit sample(raid_config config = parity, unsigned format = 9, bool patch = false)
        : rig(config, 8, 16_MiB, geometry)
    {
        {
            array_options options;
            options.format_version = format;
            options.journal_bytes = 4_MiB;
            stripe_array a(rig.metadata.create(), rig.devices, 4, 4096, false, options);
            data.resize(a.stripe_bytes() * 2 + (a.stripe_bytes() > 4096 ? 4096 : 0));
            for (std::size_t i = 0; i < data.size(); ++i)
            {
                data[i] = static_cast<std::uint8_t>((i * 19) ^ (i / 4096));
            }
            a.append(0, data, true);
            a.checkpoint();
            physical = a.zone_bands().at(0) * geometry.zone_blocks * geometry.block_size;
            if (patch)
            {
                auto layout = a.journal_layout();
                journal = aux + layout.region_offset;
                journal_slot = layout.next_lsn % config.members;
                const byte_buffer extra(4096, 0x91);
                a.append(0, extra, true);
                data.insert(data.end(), extra.begin(), extra.end());
            }
        }
        rig.restart();
        const auto store = checkpoint_store::assemble(rig.metadata.devices, false);
        root = store.sequence() % 2 * checkpoint_store::bank_size;
        if (format == 9)
        {
            decoder d{store.payload()};
            d.pos = 31;
            map = aux + d.u64();
            d.pos = 63;
            map += d.u32() * 4_KiB;
        }
        for (const auto& [key, page] : rig.metadata.media[0]->pages)
        {
            const std::string_view bytes(reinterpret_cast<const char*>(page->data()), page->size());
            if (bytes.find("tauSHORA-index-page") != std::string_view::npos)
            {
                index = key * 4_KiB;
                break;
            }
        }
        check(index >= aux, "audit sample has a committed checksum index");
    }

    void damage()
    {
        rig.metadata.media[1]->corrupt(map + 103);
        rig.metadata.media[2]->corrupt(index + 137);
        rig.metadata.media[3]->corrupt(aux + 181);
        rig.media[0]->corrupt(physical + 314);
    }

    void verify(v9_rig& after) const
    {
        auto opened = after.open(false);
        check(opened->read(0, data.size() / 4096) == data, "offline repair preserves every acknowledged byte");
        opened->scrub();
    }
};

void data_repair()
{
    for (const auto config : std::array<raid_config, 5>{
             parity,
             raid_config{raid_layout::raid6, 4},
             raid_config{raid_layout::raid10, 4},
             raid_config{raid_layout::mirror, 2},
             raid_config{raid_layout::stripe, 4}
         })
    {
        for (const auto version : {8, 9})
        {
            sample s(config, version);
            auto& rig = s.rig;
            check(
                inspect(rig, true).clean() && !rig.metadata.scheduler->events,
                "repair of healthy media writes nothing"
            );
            rig.media[0]->corrupt(s.physical + 73);
            rig.media[config.members - 1]->corrupt(s.physical + 4096 + 112);
            if (config.layout == raid_layout::raid6 || config.layout == raid_layout::raid10)
            {
                rig.media[1]->corrupt(s.physical + 81);
            }
            const auto first = inspect(rig);
            check(
                !first.clean() && first.shard_errors >= 2 && first.zones == 4 && first.stripes == 2 && first.index_pages
                    && (first.map_pages > 0) == (version == 9) && !rig.metadata.scheduler->events,
                "diagnose sealed data and parity without writes"
            );
            const auto fixed = inspect(rig, true);
            if (!config.parity())
            {
                check(
                    !fixed.clean() && fixed.uncorrectable == 2 && !rig.metadata.scheduler->events,
                    "RAID0 cannot reconstruct missing data"
                );
                continue;
            }
            check(fixed.clean() && fixed.verified && fixed.repaired_zones == 1, "rebuild one damaged zone once");
            rig.restart();
            s.verify(rig);
        }
    }
}

void replicas()
{
    sample s(parity, 9, true);
    auto& rig = s.rig;
    s.damage();
    rig.metadata.media[0]->corrupt(s.root);
    rig.metadata.media[s.journal_slot]->corrupt(s.journal + 104);
    const auto report = inspect(rig);
    check(
        !report.clean() && report.checkpoint_errors && report.replica_errors == 3 && report.tails == 1
            && report.journal_errors && report.shard_errors == 1 && !report.uncorrectable
            && !rig.metadata.scheduler->events,
        "audit sees damaged root, metadata, journal and one shard"
    );
    const auto fixed = inspect(rig, true);
    check(
        fixed.clean() && fixed.verified && fixed.repaired_replicas == 3 && fixed.repaired_zones == 1,
        "repair root, metadata and shard together"
    );
    rig.restart();
    check(inspect(rig, true).clean() && !rig.metadata.scheduler->events, "repeated offline repair is idempotent");
    s.verify(rig);
}

void pointers()
{
    for (const auto config : {parity, raid_config{raid_layout::stripe, 4}})
    {
        sample s(config);
        auto& rig = s.rig;
        auto& physical = rig.media[1]->zones.at(s.physical / geometry.zone_blocks / geometry.block_size);
        // Deliberately leave the old bytes intact and checksum-valid.
        physical.wp -= 4096;
        auto report = inspect(rig, true);
        check(report.pointer_errors == 1 && report.shard_errors == 1, "audit excludes stale bytes beyond WP");
        if (config.parity())
        {
            check(report.clean() && report.repaired_zones == 1, "relocate a short physical zone");
            rig.restart();
            s.verify(rig);
        }
        else
        {
            check(
                !report.clean() && report.uncorrectable && !rig.metadata.scheduler->events,
                "RAID0 cannot use uncommitted bytes to fill a hole"
            );
        }
    }
}

void prepared_root()
{
    sample s(parity, 8);
    auto& rig = s.rig;
    // An empty publication is stored in the non-inline checkpoint form.
    {
        auto a = rig.open();
        a->checkpoint();
    }
    rig.restart();
    const auto bank = checkpoint_store::assemble(rig.metadata.devices, false).sequence() % 2;
    rig.metadata.media[1]->corrupt(bank * checkpoint_store::bank_size + checkpoint_store::page_size + 37);
    check(inspect(rig).checkpoint_errors && !rig.metadata.scheduler->events, "audit finds degraded prepared root");
    check(inspect(rig, true).verified, "restore a prepared root shard");
    rig.restart();
    s.verify(rig);
}

void format_three()
{
    v9_rig rig({raid_layout::raid10, 4}, 9, 32_MiB, geometry);
    byte_buffer data(64_KiB, 0xf7);
    for (std::size_t i = 0; i < data.size(); i += 4096)
    {
        data[i] = static_cast<std::uint8_t>(i / 4096);
    }
    {
        auto a = rig.create(6, 4096);
        a->create_volume("files", 6);
        {
            shora_fs fs(*a, "files", shora_fs::mode::format, 0, 3);
            fs.write(fs.create("saved").ino, 0, data);
            fs.sync();
        }
        a->close();
    }
    rig.restart();
    // Damage every durable index page on one member, including retired
    // generations. Only pages reachable from a current root are repairable.
    std::size_t images = 0;
    auto& metadata = *rig.metadata.media[1];
    for (const auto& [key, page] : metadata.pages)
    {
        const std::string_view bytes(reinterpret_cast<const char*>(page->data()), page->size());
        if (bytes.find("tauSHORA-index-page") != std::string_view::npos)
        {
            metadata.corrupt(key * 4_KiB + 161);
            ++images;
        }
    }
    check(!rig.media[2]->pages.empty(), "Format 3 writes sealed data");
    rig.media[2]->corrupt(rig.media[2]->pages.begin()->first * 4_KiB + 64);
    auto report = inspect(rig, true);
    check(
        report.clean() && report.verified && report.index_pages >= 2 && report.repaired_replicas == report.index_pages
            && report.index_pages <= images && report.repaired_zones == 1,
        "restore Format 3 metadata and data"
    );
    rig.restart();
    auto a = rig.open(false);
    a->scrub();
    shora_fs fs(*a, "files", shora_fs::mode::check);
    check(fs.read(2, 0, data.size()) == data, "Format 3 survives reachability-based repair");
}

void refusals()
{
    sample s(parity, 9, true);
    auto& rig = s.rig;
    for (const auto at : {s.map + 104, s.index + 104, std::uint64_t{aux + 104}, s.root})
    {
        v9_rig lost(rig);
        for (auto& member : lost.metadata.media)
        {
            member->corrupt(at);
        }
        rejects([&] { (void)inspect(lost, true); });
        check(!lost.metadata.scheduler->events, "no repair from guessed or older sources");
    }
    {
        sample mixed(parity);
        for (auto& member : mixed.rig.metadata.media)
        {
            member->corrupt(mixed.root);
        }
        mixed.rig.metadata.media.front()->overwrite(mixed.root, byte_buffer(checkpoint_store::page_size));
        rejects([&] { (void)inspect(mixed.rig, true); });
        check(!mixed.rig.metadata.scheduler->events, "a blank header cannot excuse damaged peers");
    }
    {
        v9_rig header(rig);
        header.metadata.media[(s.journal_slot + 1) % 4]->corrupt(s.journal);
        auto report = inspect(header, true);
        check(
            report.clean() && report.journal_errors && report.verified,
            "a surviving journal copy authorizes repair of the peer header"
        );
        header.restart();
        s.verify(header);
    }
    for (const auto offset : {0, 16, 32, 40, 104})
    {
        v9_rig lost(rig);
        for (auto& member : lost.metadata.media)
        {
            member->corrupt(s.journal + offset);
        }
        auto report = inspect(lost, true);
        check(
            !report.clean() && report.journal_errors && report.uncorrectable && !lost.metadata.scheduler->events,
            "reject ambiguous end of journal"
        );
    }
    {
        v9_rig erased(rig);
        for (auto& member : erased.metadata.media)
        {
            member->overwrite(s.root, byte_buffer(checkpoint_store::page_size));
        }
        bool refused = false;
        try
        {
            const auto report = inspect(erased, true);
            refused = !report.clean() && report.uncorrectable;
        }
        catch (const error&)
        {
            refused = true;
        }
        check(refused && !erased.metadata.scheduler->events, "newer journal prevents erased-root rollback");
    }
    {
        v9_rig missing(rig);
        missing.restart({1});
        check(inspect(missing).missing_members == 1, "degraded inspection reports missing members");
        rejects([&] { (void)inspect(missing, true); });
        check(!missing.metadata.scheduler->events, "degraded repair does not write");
    }
    {
        v9_rig busy(rig);
        auto writer = busy.open();
        auto events = busy.metadata.scheduler->events;
        rejects([&] { (void)inspect(busy, true); });
        check(events == busy.metadata.scheduler->events, "concurrent repair refused");
        writer->begin_maintenance(stripe_maintenance_kind::scrub);
        writer.reset();
        busy.restart();
        rejects([&] { (void)inspect(busy, true); });
        check(!busy.metadata.scheduler->events, "cannot run alongside durable maintenance");
    }
    {
        v9_rig busy(rig);
        auto writer = busy.open();
        writer->begin_replacement({{1, busy.add_replacement(1)}});
        writer.reset();
        busy.restart();
        rejects([&] { (void)inspect(busy, true); });
        check(!busy.metadata.scheduler->events, "cannot run alongside active enrollment");
    }
    {
        v9_rig busy(rig);
        auto held = busy.devices[1]->try_acquire_writer();
        check(held != nullptr, "test acquired separate data writer");
        rejects([&] { (void)inspect(busy, true); });
        check(!busy.metadata.scheduler->events, "cannot repair alongside a data-only writer");
    }
    {
        v9_rig busy(rig);
        auto stale = checkpoint_store::assemble(busy.metadata.devices, false);
        busy.open()->append(1, byte_buffer(4096, 31), true);
        rejects([&] { (void)stripe_array::audit_media(std::move(stale), busy.devices); });
    }
    s.damage();
    rig.media[1]->corrupt(s.physical + 101);
    auto report = inspect(rig, true);
    check(
        !report.clean() && report.uncorrectable == 1 && report.replica_errors == 3 && !report.repaired_replicas
            && !rig.metadata.scheduler->events,
        "preflight checks all stripes before metadata repair"
    );
}

void repair_cuts()
{
    constexpr std::array faults{
        fault_kind::crash_before,
        fault_kind::crash_after,
        fault_kind::io_error,
        fault_kind::torn,
        fault_kind::dropped
    };
    constexpr std::array policies{
        power_cut_policy::drop_all,
        power_cut_policy::persist_all,
        power_cut_policy::prefix,
        power_cut_policy::random_subset
    };
    sample s(parity, 9, true);
    s.damage();
    s.rig.metadata.media[1]->corrupt(s.root);
    v9_rig reference(s.rig);
    const auto success = inspect(reference, true);
    const auto sites = reference.metadata.scheduler->events;
    check(success.verified && sites > 0, "repair exercises durable operations");
    for (std::size_t site = 0; site < sites; ++site)
    {
        v9_rig live(s.rig);
        auto& scheduler = *live.metadata.scheduler;
        const auto fault = faults[site % faults.size()];
        scheduler.plan = fault_plan{site, fault, 512};
        bool cut = false;
        try
        {
            (void)inspect(live, true);
        }
        catch (const power_cut_event&)
        {
            cut = true;
        }
        catch (const error& e)
        {
            if (fault != fault_kind::io_error || e.code != errc::io)
            {
                throw;
            }
            cut = true;
        }
        check(cut, "repair fault point reached");
        auto cold = live.fork(policies[site % policies.size()], site + 1);
        // No repair restart may be required just to read a previously
        // acknowledged payload, even after interrupted metadata repair.
        check(
            cold.open(false)->read(0, s.data.size() / 4096) == s.data,
            "interrupted repair preserved acknowledged data"
        );
        auto result = inspect(cold, true);
        check(result.clean(), "repair can restart after an interruption");
        cold.restart();
        s.verify(cold);
    }
    std::cout << "  native offline repair cuts=" << sites << '\n';
}
} // namespace

void native_audit_tests()
{
    data_repair();
    replicas();
    pointers();
    prepared_root();
    format_three();
    refusals();
    repair_cuts();
}
} // namespace tau::shora::test
