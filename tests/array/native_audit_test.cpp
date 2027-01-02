#include <tau/shora/fs/jobs.hpp>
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

void batched_replicas()
{
    v9_rig rig({raid_layout::raid10, 4}, 9, 32_MiB, geometry);
    {
        auto array = rig.create(6, 4096);
        array->create_volume("v", 6);
        {
            auto lease = array->acquire_volume("v");
            array->create_index("v", "map", 8192, 512, lease);
            std::vector<paged_index::index_change> changes;
            changes.reserve(128);
            for (unsigned i = 0; i < 128; ++i)
            {
                changes.push_back({i * 64ULL, paged_index::index_payload{}});
            }
            array->index_apply("v", "map", changes, {}, lease);
        }
        array->checkpoint();
        array->close();
    }
    rig.restart();
    auto warm = rig.open(false);
    std::array<std::uint64_t, 4> start{};
    std::array<std::size_t, 4> length{};
    for (unsigned m = 0; m < 4; ++m)
    {
        rig.metadata.simulated[m]->before_read = [&, m](auto at, auto n)
        {
            if (n >= 32 * 4_KiB && n > length[m])
            {
                const auto raw = rig.metadata.media[m]->read(at, 4_KiB);
                const std::string_view page(reinterpret_cast<const char*>(raw.data()), raw.size());
                if (page.find("tauSHORA-index-page") != std::string_view::npos)
                {
                    start[m] = at;
                    length[m] = n;
                }
            }
        };
    }
    check(warm->scrub_media().clean(), "warm scrub reads every index replica");
    for (unsigned m = 0; m < 4; ++m)
    {
        rig.metadata.simulated[m]->before_read = {};
        check(length[m] && start[m] == start[0] && length[m] == length[0], "coalesced leaf run on every member");
    }
    const auto first = start[0];
    const auto middle = first + length[0] / 8_KiB * 4_KiB;
    const auto last = first + length[0] - 4_KiB;
    bool failed_run = false;
    bool retried = false;
    rig.metadata.simulated[2]->before_read = [&](auto at, auto n)
    {
        if (at <= middle && middle < at + n)
        {
            failed_run |= n > 4_KiB;
            retried |= n == 4_KiB;
            throw error(errc::io, "unreadable sector");
        }
    };
    const auto io = warm->scrub_media();
    check(
        failed_run && retried && io.complete && io.errors == 1 && io.findings[0].object == middle - aux
            && io.findings[0].member == 2 && io.findings[0].repairable,
        "isolate a failed transfer to a single replica"
    );
    rig.metadata.simulated[2]->before_read = [&](auto at, auto n)
    {
        if (at == first && n > 4_KiB)
        {
            throw error(errc::io, "only the combined request failed");
        }
    };
    check(warm->scrub_media().clean(), "successful page retries clear a failed run");
    rig.metadata.simulated[2]->before_read = {};
    const std::array offsets{first, middle, last};
    for (unsigned i = 0; i < offsets.size(); ++i)
    {
        rig.metadata.media[i]->corrupt(offsets[i] + 176);
    }
    const auto bad = warm->scrub_media();
    check(bad.complete && bad.errors == 3 && !bad.unrepairable, "detect damage through a warm cache");
    for (unsigned i = 0; i < offsets.size(); ++i)
    {
        const auto& f = bad.findings.at(i);
        check(
            f.kind == damage_kind::index_page && f.object == offsets[i] - aux && f.member == i,
            "run endpoints and interior"
        );
    }
    warm.reset();
    rig.restart();
    std::array<bool, 4> batched{};
    for (unsigned m = 0; m < 4; ++m)
    {
        rig.metadata.simulated[m]->before_read = [&, m](auto at, auto n)
        { batched[m] |= at == first && n == length[m]; };
    }
    check(
        inspect(rig).replica_errors == 3 && std::ranges::all_of(batched, [](bool b) { return b; }),
        "cold native audit batches all copies"
    );
    rig.restart();
    const auto fixed = inspect(rig, true);
    check(fixed.clean() && fixed.verified && fixed.repaired_replicas == 3, "repair only the damaged pages");
    rig.restart();

    // The frame includes its own CRC, so two different well-formed
    // leaves of the same length can pass the parent's full-page CRC.
    auto& media = *rig.metadata.media[1];
    const auto original = media.read(middle, 4_KiB);
    auto payload = unframe(original);
    payload.at(payload.size() - 64UL * 32) ^= 1;
    auto changed = frame(payload);
    changed.resize(4_KiB);
    check(crc32c(changed) == crc32c(original), "conflicting leaf passes the parent CRC");
    media.overwrite(middle, changed);
    const auto conflict = rig.open(false)->scrub_media();
    check(conflict.unrepairable && conflict.findings[0].object == middle - aux, "report conflicting valid leaves");
    try
    {
        inspect(rig, true);
        check(false, "must refuse repair of conflicting leaves");
    }
    catch (const error& e)
    {
        check(e.code == errc::corrupt, "conflicting replicas are corruption");
    }
    check(
        media.read(middle, 4_KiB) == changed && rig.metadata.media[0]->read(middle, 4_KiB) == original,
        "keep both conflicting replicas"
    );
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

void unreadable_shard()
{
    sample s;
    bool failed_run = false;
    bool retried = false;
    const auto second = s.physical + 4_KiB;
    s.rig.simulated[1]->data.before_read = [&](auto at, auto n)
    {
        if (at <= second && second < at + n)
        {
            failed_run |= n > 4_KiB;
            retried |= n == 4_KiB;
            throw error(errc::io, "unreadable second stripe");
        }
    };
    const auto report = s.rig.open(false)->scrub_media();
    check(
        failed_run && retried && report.complete && report.errors == 1 && report.findings[0].repairable
            && report.findings[0].stripe == 1 && report.findings[0].member == 1,
        "isolate unreadable shard in a run"
    );
    const auto audit = inspect(s.rig);
    check(audit.shard_errors == 1 && !audit.uncorrectable, "native audit isolates the same unreadable shard");
}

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

namespace
{
bool found(const scrub_report& report, damage_kind kind, std::uint32_t member, bool repairable)
{
    return std::ranges::any_of(
        report.findings,
        [&](const auto& f) { return f.kind == kind && f.member == member && f.repairable == repairable; }
    );
}

void report_damage(raid_config config)
{
    sample s(config, 9, true);
    auto& rig = s.rig;
    auto a = rig.open(false);
    check(a->scrub_media().clean(), "uncorrupted read-only replay");
    const auto journal =
        value_or_throw(journal_format::replica_slot(a->journal_layout().next_lsn, 0, journal_replicas(config)));
    // Damage the selected root, one map, one checksum page, the referenced
    // tail, the journal and two independent stripes after a warm read.
    s.damage();
    rig.metadata.media[0]->corrupt(s.root);
    rig.metadata.media[journal]->corrupt(s.journal + 104);
    rig.media[3]->corrupt(s.physical + 4096 + 19);
    const auto report = a->scrub_media();
    const bool redundant = config.parity() != 0;
    const bool pq = config.layout == raid_layout::raid5 || config.layout == raid_layout::raid6;
    check(
        report.errors == 7 && report.stripes == s.data.size() / a->stripe_bytes(),
        "all damaged copies across both stripes"
    );
    check(found(report, damage_kind::checkpoint_copy, 0, true), "checkpoint slot");
    check(
        found(report, damage_kind::index_page, 1, true) && found(report, damage_kind::index_page, 2, true),
        "map and checksum replicas"
    );
    check(found(report, damage_kind::journal_copy, journal, redundant), "journal LSN and slot");
    check(found(report, damage_kind::tail_copy, 3, true), "tail slot");
    check(
        found(report, damage_kind::data_shard, 0, redundant)
            && found(report, pq ? damage_kind::parity : damage_kind::data_shard, 3, redundant),
        "layout-aware data and parity slots"
    );
    check(!rig.metadata.scheduler->events && !a->poisoned(), "scrub writes nothing and remains usable");
    if (redundant)
    {
        check(report.complete && a->read(0, s.data.size() / 4096) == s.data, "verified degraded payload");
    }
    // Leave all copies of a referenced tail unreadable, without losing
    // the independent page and shard diagnoses.
    for (unsigned m = 0; m < 3; ++m)
    {
        rig.metadata.media[m]->corrupt(aux + 181);
    }
    auto lost = a->scrub_media();
    check(lost.errors == 10 && found(lost, damage_kind::tail_copy, 3, false), "no tail source on disk");
}

// Before a checkpoint replaces a replayed log, one short copy of its last
// transaction is what a power cut leaves. The same loss any earlier is damage.
void report_interrupted_journal(raid_config config)
{
    namespace jf = journal_format;
    v9_rig rig(config, 8, 16_MiB, geometry);
    const auto replicas = journal_replicas(config);
    constexpr unsigned transactions = 6;
    std::uint64_t first = 0;
    std::vector<std::uint64_t> offsets;
    {
        auto a = rig.create(4, 4096);
        a->checkpoint();
        const auto layout = a->journal_layout();
        first = layout.next_lsn;
        offsets.assign(config.members, aux + layout.region_offset);
        for (unsigned n = 0; n < transactions; ++n)
        {
            a->append(0, byte_buffer(4096, 81), true);
        }
    }
    rig.restart();
    for (unsigned n = 0; n < transactions; ++n)
    {
        for (unsigned copy = 0; copy < replicas.replicas; ++copy)
        {
            const auto m = value_or_throw(jf::replica_slot(first + n, copy, replicas));
            const auto header = jf::decode_header(rig.metadata.media[m]->read(offsets[m], jf::block_bytes));
            check(header && header->lsn == first + n && header->txn_end(), "one group per transaction");
            v9_rig bad(rig);
            bad.metadata.media[m]->corrupt(offsets[m] + jf::header_bytes + 1);
            offsets[m] += jf::group_bytes(header->payload_bytes);
            auto a = bad.open(false);
            const auto report = a->scrub_media();
            const bool last = n + 1 == transactions;
            check(
                report.errors == 1 && report.complete && found(report, damage_kind::journal_copy, m, true),
                "one damaged journal copy"
            );
            check(report.interrupted == last && report.clean() == last, "only the last transaction can be interrupted");
            if (last)
            {
                a->scrub();
            }
            else
            {
                rejects([&] { a->scrub(); });
            }
        }
    }
}

void report_erasures(raid_config config)
{
    sample s(config);
    auto a = s.rig.open(false);
    for (unsigned mask = 1; mask < 16; ++mask)
    {
        auto flip = [&]
        {
            for (unsigned m = 0; m < 4; ++m)
            {
                if ((mask >> m) & 1)
                {
                    s.rig.media[m]->corrupt(s.physical + 47);
                }
            }
        };
        flip();
        const auto report = a->scrub_media();
        const auto losses = static_cast<unsigned>(std::popcount(mask));
        const bool good = config.layout == raid_layout::raid10 ? (mask & (mask >> 2)) == 0 : losses <= config.parity();
        check(
            report.complete && report.errors == losses && report.stripes == 2
                && report.unrepairable == (good ? 0 : losses),
            "every four-member erasure pattern"
        );
        for (const auto& f : report.findings)
        {
            check(f.zone == 0 && !f.stripe && ((mask >> f.member) & 1) && f.repairable == good, "shard location");
        }
        flip();
    }
}

void report_metadata_loss(raid_config config)
{
    sample s(config);
    auto a = s.rig.open(false);
    for (auto& media : s.rig.metadata.media)
    {
        media->corrupt(s.root);
        media->corrupt(s.map + 73);
        media->corrupt(s.index + 105);
    }
    const auto report = a->scrub_media();
    check(!report.complete && report.stripes == 2, "lost checksum pages prevent full verification");
    for (unsigned m = 0; m < 4; ++m)
    {
        check(found(report, damage_kind::checkpoint_copy, m, false), "lost checkpoint");
        check(found(report, damage_kind::index_page, m, false), "lost index");
    }
}

void report_journal_gap(raid_config config)
{
    namespace jf = journal_format;
    v9_rig rig(config, 8, 16_MiB, geometry);
    auto a = rig.create(4, 4096);
    a->append(0, byte_buffer(a->stripe_bytes(), 12), true);
    a->checkpoint();
    const auto layout = a->journal_layout();
    const auto replicas = journal_replicas(config);
    for (int n = 0; n < 6; ++n)
    {
        a->append(0, byte_buffer(4096, 81), true);
    }
    check(a->scrub_media().clean(), "six clean journal groups");
    std::vector<std::uint64_t> offsets(4, aux + layout.region_offset);
    for (unsigned group = 0; group < 6; ++group)
    {
        for (unsigned copy = 0; copy < replicas.replicas; ++copy)
        {
            const auto member = value_or_throw(jf::replica_slot(layout.next_lsn + group, copy, replicas));
            auto& media = *rig.metadata.media[member];
            auto& offset = offsets[member];
            const auto header = jf::decode_header(media.read(offset, jf::block_bytes));
            check(header && header->lsn == layout.next_lsn + group, "journal test placement");
            if (!group || (group == 4 && !copy))
            {
                media.corrupt(offset + 33);
            }
            offset += jf::group_bytes(header->payload_bytes);
        }
    }
    const auto report = a->scrub_media();
    check(
        report.errors == replicas.replicas + 1U && report.unrepairable == replicas.replicas + (replicas.replicas == 1)
            && report.findings.back().object == layout.next_lsn + 4,
        "find later damage after an entirely lost header"
    );
}

void report_rotation()
{
    v9_rig rig(parity, 8, 16_MiB, geometry);
    array_options options;
    options.format_version = 9;
    stripe_array a(rig.metadata.create(), rig.devices, 4, 4096, true, options);
    a.append(0, byte_buffer(3 * a.stripe_bytes(), 37), true);
    const auto base = a.zone_bands()[0] * geometry.zone_blocks * geometry.block_size;
    rig.media[0]->corrupt(base + 4096);
    rig.media[0]->corrupt(base + 8192);
    const auto report = a.scrub_media();
    check(
        report.errors == 2 && report.findings[0].kind == damage_kind::parity
            && report.findings[0].first == a.stripe_bytes() && report.findings[0].length == a.stripe_bytes()
            && report.findings[1].kind == damage_kind::data_shard
            && report.findings[1].first == 2 * a.stripe_bytes() + 8192,
        "rotating parity and logical shard byte offsets"
    );
}

void report_cuts(raid_config config)
{
    v9_rig base(config, 8, 16_MiB, geometry);
    {
        auto a = base.create(4, 4096);
        a->append(0, byte_buffer(a->stripe_bytes(), 23), true);
        a->append(1, byte_buffer(a->stripe_bytes(), 71), true);
        a->begin_maintenance(stripe_maintenance_kind::scrub);
        const auto band = a->zone_bands().front();
        base.media[0]->corrupt(band * geometry.zone_blocks * geometry.block_size + 123);
    }
    v9_rig control(base);
    auto job = control.open();
    const auto first = control.metadata.scheduler->events;
    job->step_maintenance(4096);
    const auto end = control.metadata.scheduler->events;
    check(end > first && job->maintenance_status()->zone == 1, "one zone checkpoint");
    for (auto site = first; site < end; ++site)
    {
        for (const auto fault : {fault_kind::crash_before, fault_kind::crash_after})
        {
            v9_rig live(base);
            auto a = live.open();
            live.metadata.scheduler->plan = fault_plan{site, fault, 512};
            bool cut = false;
            try
            {
                a->step_maintenance(4096);
            }
            catch (const power_cut_event&)
            {
                cut = true;
            }
            check(cut, "interrupted scrub progress publication");
            auto cold = live.fork(power_cut_policy::random_subset, site + 1);
            const auto ro = cold.open(false);
            const auto progress = ro->maintenance_status();
            const auto report = ro->maintenance_report();
            check(
                progress && progress->zone <= 1 && !report.complete && report.errors == progress->zone
                    && report.stripes == progress->zone,
                "frontier and findings advance together"
            );
            if (report.errors)
            {
                check(found(report, damage_kind::data_shard, 0, config.parity() != 0), "durable diagnosis");
            }
        }
    }
    std::cout << "  " << 2 * (end - first) << " scrub progress cuts " << config.name() << '\n';
}

void report_limit()
{
    v9_rig rig(parity, 8, 16_MiB, geometry);
    auto a = rig.create(4, 4096);
    for (unsigned z = 0; z < 3; ++z)
    {
        a->append(z, byte_buffer(a->stripe_bytes() * 26, 1), true);
        const auto base = a->zone_bands()[z] * geometry.zone_blocks * geometry.block_size;
        for (unsigned stripe = 0; stripe < 26; ++stripe)
        {
            rig.media[0]->corrupt(base + std::uint64_t{stripe} * 4096);
        }
    }
    const auto report = a->scrub_media();
    check(
        report.errors == 78 && report.findings.size() == scrub_report::limit && report.complete,
        "exhausting detail space does not stop the scan"
    );
    a->begin_maintenance(stripe_maintenance_kind::scrub);
    while (a->maintenance_status()->zone < 3)
    {
        a->step_maintenance(4096);
    }
    a.reset();
    rig.restart();
    a = rig.open();
    const auto partial = a->maintenance_report();
    check(
        !partial.complete && partial.errors == 78 && partial.findings.size() == scrub_report::limit,
        "a full sample and totals survive reopening"
    );
    while (!a->step_maintenance(4096))
    {
    }
    const auto resumed = a->maintenance_report();
    check(
        resumed.complete && resumed.errors == 78 && resumed.stripes == 78
            && resumed.findings.size() == scrub_report::limit,
        "zone checkpoint retains findings on restart"
    );
}

void report_files(raid_config config)
{
    v9_rig rig(config, 10, 24_MiB, geometry);
    auto array = rig.create(6, 4096);
    array->create_volume("other", 1);
    array->create_volume("files", 4);
    std::uint64_t id = 0;
    const byte_buffer data(array->stripe_bytes() * 3, 73);
    {
        shora_fs fs(*array, "files", shora_fs::mode::format, 128, 3);
        const auto dir = fs.mkdir("dir").ino;
        id = fs.create("file", dir).ino;
        fs.write(id, 8192, data);
        fs.sync();
        const auto bands = array->zone_bands();
        const auto band = *std::ranges::find_if(bands, [](auto b) { return b != UINT32_MAX; });
        rig.media[0]->corrupt(band * geometry.zone_blocks * geometry.block_size + 77);
        const auto report = array->scrub_media();
        const auto files = fs.affected_files(report);
        check(files.complete && files.total == 1 && files.ranges.front().path == "/dir/file", "mounted owner");
        const auto& r = files.ranges.front();
        check(r.ino == id && r.first == 8192 && r.end == 12288, "sparse byte interval");
        fs_jobs jobs(fs);
        check(!array->maintenance_report().complete, "no scrub result before starting");
        jobs.begin_scrub();
        while (!jobs.step(4096))
        {
            check(!array->maintenance_report().complete, "unfinished coverage");
        }
        const auto mounted = array->maintenance_report();
        check(
            jobs.status().writable && mounted.complete && mounted.errors == 1
                && fs.affected_files(mounted).ranges.front().ino == id,
            "mounted job retains file attribution"
        );
        auto stale = report;
        ++stale.findings.front().generation;
        check(!fs.affected_files(stale).total, "no attribution across zone reuse");
        if (config.parity())
        {
            check(fs.read(id, 8192, data.size()) == data, "all file bytes after reconstruction");
        }
    }
    array.reset();
    rig.restart();
    auto ro = rig.open(false);
    for (bool bounded : {false, true})
    {
        const auto owners = shora_fs::affected_files(*ro, "files", ro->scrub_media(), bounded);
        check(
            owners.complete && owners.total == 1 && owners.ranges.front().ino == id
                && owners.ranges.front().first == 8192,
            "checker attribution even for lost extents"
        );
    }
}
} // namespace

void native_scrub_tests()
{
    for (const auto config :
         {parity,
          raid_config{raid_layout::raid6, 4},
          raid_config{raid_layout::raid10, 4},
          raid_config{raid_layout::stripe, 4}})
    {
        report_damage(config);
        report_erasures(config);
        if (config.parity())
        {
            report_interrupted_journal(config);
        }
        report_files(config);
        report_metadata_loss(config);
        report_journal_gap(config);
        report_cuts(config);
    }
    report_rotation();
    report_limit();
}

void native_audit_tests()
{
    batched_replicas();
    unreadable_shard();
    data_repair();
    replicas();
    pointers();
    prepared_root();
    format_three();
    refusals();
    repair_cuts();
}
} // namespace tau::shora::test
