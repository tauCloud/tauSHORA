#include <tau/shora/fs/shora_fs.hpp>
#include <tau/shora/io/engine.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

namespace tau::shora::test
{
namespace
{
constexpr std::uint32_t sector = 4096;
constexpr physical_geometry small_geometry{sector, 32, 28, 0, 0};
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

array_options options()
{
    array_options o;
    o.format_version = 9;
    o.journal_bytes = 4_MiB;
    o.staging_interval = std::chrono::hours(1);
    o.commit_interval = std::chrono::hours(1);
    return o;
}

std::vector<std::set<std::uint32_t>> loss_sets(raid_config config)
{
    std::vector<std::set<std::uint32_t>> out{{}};
    if (config.parity())
    {
        for (unsigned i = 0; i < config.members; ++i)
        {
            out.push_back({i});
            if (config.layout == raid_layout::raid6)
            {
                for (unsigned j = i + 1; j < config.members; ++j)
                {
                    out.push_back({i, j});
                }
            }
        }
    }
    return out;
}

void unique_bands(const stripe_array& a, unsigned physical)
{
    std::set<std::uint32_t> assigned;
    check(
        std::ranges::all_of(
            a.zone_bands(),
            [&](const auto band) { return band == UINT32_MAX || (band < physical && assigned.insert(band).second); }
        ),
        "v9 duplicate or invalid band"
    );
}

// Model only application requests and returned durability promises. A cut
// may expose a prefix longer than the last barrier, never a mix of prefixes.
struct zone_image
{
    byte_buffer bytes;
    std::uint64_t generation = 0;
    bool operator==(const zone_image&) const = default;
};

using snapshot = std::array<zone_image, 2>;

struct witness
{
    std::vector<snapshot> allowed{{}};

    void barrier()
    {
        allowed.erase(allowed.begin(), std::prev(allowed.end()));
    }

    void append(stripe_array& a, unsigned zone, std::size_t bytes, std::uint8_t value, bool fua = false)
    {
        auto pending = allowed.back();
        byte_buffer part(bytes);
        for (std::size_t i = 0; i < bytes; ++i)
        {
            part[i] = static_cast<std::uint8_t>(value + i / sector);
        }
        pending[zone].bytes.insert(pending[zone].bytes.end(), part.begin(), part.end());
        allowed.push_back(std::move(pending));
        a.append(zone, part, fua);
        if (fua || per_request_durability)
        {
            barrier();
        }
    }

    void reset(stripe_array& a, unsigned zone)
    {
        auto pending = allowed.back();
        ++pending[zone].generation;
        pending[zone].bytes.clear();
        allowed.push_back(std::move(pending));
        a.manage(zone, zone_op::reset);
        barrier();
    }

    void verify(const stripe_array& a) const
    {
        check(a.format_version() == 9 && !a.journal_loss(), "v9 replay without acknowledged gaps");
        unique_bands(a, 6);
        const auto reports = a.report_zones();
        snapshot actual;
        for (unsigned zone = 0; zone < actual.size(); ++zone)
        {
            const auto& report = reports.at(zone);
            const auto count = static_cast<std::uint32_t>(report.wp - report.start);
            check(count < report.capacity, "v9 recovered write pointer outside trace");
            check(
                report.state == (count ? zone_state::closed : zone_state::empty),
                "v9 open state did not survive a cut"
            );
            actual[zone].generation = report.generation;
            actual[zone].bytes = a.read(report.start, count);
            check(a.read(report.wp, 1) == byte_buffer(sector), "v9 resurrected an unwritten sector");
        }
        check(std::ranges::find(allowed, actual) != allowed.end(), "v9 recovered a non-prefix or lost a barrier");
    }
};

// Check every durable shard against the independent layout encoder.
// Overwrite the caller's buffer between appends, including while a
// staged batch owns both complete stripes and a partial suffix.
void member_runs(raid_config config, bool staging, bool rotate = false, bool indexed = false)
{
    const auto unit = config.data_members() > 8 ? 32_KiB : 64_KiB;
    constexpr physical_geometry geometry{sector, 1024, 1024, 0, 0};
    v9_rig rig(config, 6, 32_MiB, geometry);
    auto o = options();
    o.staging = staging;
    o.zone_batch_bytes = 4_MiB;
    if (indexed)
    {
        o.io = std::make_shared<io::engine>(io::backend::threads);
    }
    stripe_array a(rig.metadata.create(), rig.devices, 2, unit, rotate, o);
    std::shared_ptr<void> lease;
    if (indexed)
    {
        a.create_volume("v", 2);
        lease = a.acquire_volume("v");
        a.create_index("v", "edit", 16, 16, lease);
    }
    byte_buffer expected;
    byte_buffer input(1_MiB);
    for (const auto n : {4_KiB, 4_KiB, 1_MiB, 1_MiB, 64_KiB})
    {
        for (std::size_t i = 0; i < n; ++i)
        {
            const auto at = expected.size() + i;
            input[i] = static_cast<std::uint8_t>(at ^ (at / sector) ^ (at / unit * 37));
        }
        auto bytes = std::span(input).first(n);
        if (indexed)
        {
            // Both large writes consume a private joined prefix. The
            // original input is overwritten immediately on return.
            const stripe_array::index_update edit{"edit", {}, byte_buffer(8, 1), true, true};
            a.write_volume("v", expected.size() / sector, bytes, lease, &edit);
        }
        else
        {
            a.append(0, bytes);
        }
        expected.insert(expected.end(), bytes.begin(), bytes.end());
        std::ranges::fill(input, 0);
    }
    check(
        (a.concurrency_stats().staged != 0) == (staging && !per_request_durability),
        "unexpected member encoding path"
    );
    a.flush();
    const auto stripe = a.stripe_bytes();
    const auto band = a.zone_bands().front() * geometry.zone_blocks * sector;
    for (std::size_t i = 0; i < expected.size() / stripe; ++i)
    {
        const auto shards = encode_shards(config, std::span(expected).subspan(i * stripe, stripe));
        for (std::uint32_t j = 0; j < config.members; ++j)
        {
            const auto physical = rotate ? (j + i) % config.members : j;
            check(rig.media.at(physical)->read(band + i * unit, unit) == shards.at(j), "member run changed layout");
        }
    }
    a.scrub();
    auto cut = rig.fork(power_cut_policy::drop_all);
    auto cold = cut.open(false);
    for (std::size_t i = 0; i < expected.size(); i += 1_MiB)
    {
        const auto count = std::min<std::size_t>(1_MiB, expected.size() - i);
        const auto bytes = cold->read(i / sector, static_cast<std::uint32_t>(count / sector));
        check(std::ranges::equal(bytes, std::span(expected).subspan(i, count)), "wrong recovered member run");
    }
}

void workload(stripe_array& a, witness& model)
{
    const auto stripe = a.stripe_bytes();
    model.append(a, 0, sector, 11);
    a.flush();
    model.barrier();
    model.append(a, 0, stripe, 31);
    // Consume a pending tail, encode several whole stripes from the
    // request, then preserve its suffix across every publication cut.
    model.append(a, 0, 3 * stripe, 41);
    model.append(a, 1, sector, 51, true);
    a.checkpoint();
    model.reset(a, 0);
    model.append(a, 0, stripe * 2 + sector, 71);
    a.flush();
    model.barrier();
    a.checkpoint();
    model.reset(a, 1);
    model.append(a, 1, stripe + sector, 91, true);
    a.checkpoint();
}

// Replay every scheduler boundary of an actual publication. Rotate the
// volatile-device cut policy and the recoverable missing-member sets. The
// scratch device has its own scheduler and never participates in recovery.
std::size_t publication_cuts(raid_config config)
{
    v9_rig base(config, 6, 32_MiB, small_geometry);
    base.create(2, sector, options())->close();
    const auto losses = loss_sets(config);
    const auto exercise = [&](std::optional<fault_plan> plan, std::size_t seed)
    {
        v9_rig live(base);
        witness model;
        bool interrupted = false;
        auto& scheduler = *live.metadata.scheduler;
        std::size_t first = 0;
        {
            auto o = options();
            o.stripe_stage = std::make_shared<memory_device>(
                std::make_shared<media_image>("disposable", 32_KiB),
                std::make_shared<simulation_scheduler>()
            );
            auto a = live.open(true, o);
            first = scheduler.events;
            if (plan)
            {
                plan->event += first;
                scheduler.plan = *plan;
            }
            try
            {
                workload(*a, model);
            }
            catch (const power_cut_event&)
            {
                interrupted = true;
            }
            catch (const error& e)
            {
                if (!plan || plan->fault != fault_kind::io_error || e.code != errc::io)
                {
                    throw;
                }
                rejects([&] { a->flush(); });
                interrupted = true;
            }
            if (!plan && !per_request_durability)
            {
                check(a->concurrency_stats().stripe_stage_writes, "v9 trace must use partial stripe scratch");
            }
        }
        check(interrupted == plan.has_value(), "v9 publication fault missed its boundary");
        auto recovered = live.fork(policies[seed % policies.size()], seed + 17);
        if (plan)
        {
            recovered.restart(losses[seed % losses.size()]);
            model.verify(*recovered.open(false));
        }
        else
        {
            for (const auto& missing : losses)
            {
                recovered.restart(missing);
                model.verify(*recovered.open(false));
            }
        }
        return scheduler.events - first;
    };
    const auto sites = exercise({}, 0);
    check(sites > 0, "empty v9 publication trace");
    const auto passes = config.layout == raid_layout::raid6 ? faults.size() : 1;
    for (std::size_t pass = 0; pass < passes; ++pass)
    {
        for (std::size_t i = 0; i < sites; ++i)
        {
            const auto fault = faults[(pass + i) % faults.size()];
            exercise(fault_plan{i, fault, 511}, pass * sites + i);
        }
    }
    return sites * passes;
}

template <class Exercise, class Verify>
std::size_t replay_cuts(const v9_rig& base, Exercise exercise, Verify verify)
{
    std::size_t sites = 0;
    for (std::size_t i = 0; i <= sites; ++i)
    {
        v9_rig live(base);
        auto& scheduler = *live.metadata.scheduler;
        auto a = live.open();
        const auto first = scheduler.events;
        const auto kind = faults[i % faults.size()];
        if (i)
        {
            scheduler.plan = fault_plan{first + i - 1, kind, 1024};
        }
        bool acknowledged = false;
        bool interrupted = false;
        try
        {
            exercise(*a, acknowledged);
        }
        catch (const power_cut_event&)
        {
            interrupted = true;
        }
        catch (const error& e)
        {
            if (!i || kind != fault_kind::io_error || e.code != errc::io)
            {
                throw;
            }
            interrupted = true;
        }
        // A spare write error can fail just the affected zone. The remap
        // worker reports no remaining work but the zone was never installed.
        const bool isolated = i && kind == fault_kind::io_error && !acknowledged && scheduler.events >= first + i;
        check((interrupted || isolated) == (i != 0), "v9 recovery cut missed its site");
        if (!i)
        {
            sites = scheduler.events - first;
            check(sites && acknowledged, "v9 control did not reach its barrier");
        }
        a.reset();
        auto cold = live.fork(policies[i % policies.size()], i + 103);
        verify(cold, acknowledged, i);
    }
    return sites;
}

void drain_remaps(stripe_array& a)
{
    for (unsigned pass = 0; pass < 64; ++pass)
    {
        if (a.step_remap(sector))
        {
            return;
        }
    }
    throw std::runtime_error("v9 recovery remap did not converge");
}

checkpoint_store recover_certificate(v9_rig& cold)
{
    auto store = checkpoint_store::assemble(cold.metadata.devices);
    if (!store.maintenance() && !store.healthy())
    {
        // A cut between replicated certificate writes can leave a valid
        // read-only assembly. Reconcile the roster before resuming the job.
        store.begin_repair();
        complete_maintenance(store, 64_KiB);
    }
    return store;
}

std::size_t remap_cuts()
{
    v9_rig base({raid_layout::raid5, 4}, 6, 32_MiB, small_geometry);
    witness model;
    std::vector<std::uint32_t> bands;
    {
        auto a = base.create(2, sector, options());
        for (unsigned i = 0; i < 2; ++i)
        {
            model.append(*a, i, 2 * a->stripe_bytes() + sector, 17 + i * 32, true);
        }
        bands = a->zone_bands();
        a->close();
    }
    // A command past the durable WP and a lost shard behind it. The stale
    // bytes in the second shard are deliberately different from the source.
    const auto zone_bytes = small_geometry.zone_blocks * sector;
    base.devices[0]->write(bands[0] * zone_bytes + 2ULL * sector, byte_buffer(sector, 0xA3));
    base.devices[0]->flush();
    base.devices[1]->manage_zone(bands[1], zone_op::reset);
    base.devices[1]->write(bands[1] * zone_bytes, byte_buffer(sector, 0xBC));
    base.devices[1]->flush();
    const auto repair = [&](stripe_array& a, bool& done)
    {
        check(a.pending_remaps() == 2, "v9 did not quarantine WP drift in both directions");
        drain_remaps(a);
        done = a.concurrency_stats().remaps == 2;
        if (!done)
        {
            const auto after = a.zone_bands();
            bool failed = false;
            for (unsigned i = 0; i < bands.size(); ++i)
            {
                if (after[i] == bands[i])
                {
                    rejects([&] { a.append(i, byte_buffer(sector, 0xAB)); });
                    failed = true;
                }
            }
            check(failed, "v9 failed remap changed all source mappings");
        }
        a.checkpoint();
    };
    const auto verify = [&](v9_rig& cold, bool done, std::size_t)
    {
        model.verify(*cold.open(false));
        stripe_array a(recover_certificate(cold), cold.devices);
        if (done)
        {
            check(a.pending_remaps() == 0, "v9 acknowledged remap reverted on restart");
        }
        drain_remaps(a);
        model.verify(a);
        a.scrub();
    };
    return replay_cuts(base, repair, verify);
}

std::size_t filesystem_cuts()
{
    v9_rig base({raid_layout::raid10, 4}, 9, 32_MiB, small_geometry);
    using access = shora_fs::mode;
    const byte_buffer old(sector, 0x12);
    const byte_buffer stable(sector, 0x35);
    const byte_buffer replacement(sector, 0x56);
    {
        auto a = base.create(6, sector, options());
        a->create_volume("files", 6);
        {
            shora_fs fs(*a, "files", access::format, 0, 3);
            fs.write(fs.create("target").ino, 0, old);
            fs.write(fs.create("stable").ino, 0, stable);
            fs.sync();
        }
        a->close();
    }
    const auto write = [&](stripe_array& a, bool& synced)
    {
        shora_fs fs(a, "files", access::mount);
        fs.write(2, 0, replacement);
        fs.sync();
        synced = true;
        check(fs.collect() && fs.stats().relocated, "v9 filesystem cut fixture must move live data");
        a.checkpoint();
    };
    const auto verify = [&](v9_rig& cold, bool synced, std::size_t i)
    {
        if (i % 2)
        {
            cold.restart({static_cast<std::uint32_t>((i >> 1) % 4)});
        }
        auto a = cold.open(false);
        unique_bands(*a, 9);
        shora_fs fs(*a, "files", access::check);
        const auto target = fs.read(2, 0, sector);
        check(target == replacement || (!synced && target == old), "v9 GC lost an fsync or exposed a partial edit");
        check(fs.read(3, 0, sector) == stable, "v9 GC released a live source before switching the mapping");
    };
    return replay_cuts(base, write, verify);
}

std::size_t growth_cuts()
{
    // The new zone rows shift the existing volume directory into another
    // map page. Pool growth and claiming the new rows are separate commits.
    constexpr std::uint32_t original = 1024;
    constexpr std::uint32_t extra = 116;
    v9_rig base({raid_layout::raid5, 4}, original + extra + 4, 256_MiB, small_geometry);
    const byte_buffer data(4ULL * sector, 0x73);
    {
        auto a = base.create(original, sector, options());
        a->create_volume("owned", original);
        a->append_volume("owned", original - 1, data);
        a->close();
    }
    bool pool_ack = false;
    const auto grow = [&](stripe_array& a, bool& claimed)
    {
        pool_ack = false;
        a.grow_pool(extra);
        pool_ack = true;
        a.grow_volume("owned", extra);
        claimed = true;
    };
    const auto verify = [&](v9_rig& cold, bool claimed, std::size_t i)
    {
        if (i % 2)
        {
            cold.restart({static_cast<std::uint32_t>((i >> 1) % 4)});
        }
        auto a = cold.open(false);
        const auto total = a->report_zones().size();
        const auto owned = a->report_volume("owned");
        check(
            total == original + extra || (!pool_ack && total == original),
            "v9 partially published logical-zone growth"
        );
        check(
            owned.size() <= total && (owned.size() == original + extra || (!claimed && owned.size() == original)),
            "v9 partially published ownership of new zones"
        );
        check(a->read_volume("owned", owned[original - 1].start, 4) == data, "v9 growth moved the old durable tail");
        for (std::size_t zone = original; zone < owned.size(); ++zone)
        {
            check(
                owned[zone].wp == owned[zone].start && owned[zone].state == zone_state::empty,
                "v9 new zone inherited old data"
            );
        }
    };
    return replay_cuts(base, grow, verify);
}

struct directory_entry
{
    std::uint64_t generation, offset;
    byte_buffer image;
};

// Read actual references from the certified root. A stale page is a complete
// image previously valid at this exact physical address with its original CRC.
std::vector<directory_entry> directory(const v9_rig& rig)
{
    auto store = checkpoint_store::assemble(rig.metadata.devices, false);
    decoder d{store.payload()};
    check(d.string() == "tauSHORA-native" && d.u32() == 9 && d.u32() == 1, "v9 certified directory tag");
    check(d.u32() == rig.media.front()->zones.size(), "v9 certified directory geometry");
    const auto base = d.u64();
    d.u64(); // Membership.
    d.u32(); // Body length.
    const auto count = d.u32();
    check(count > 1 && count <= checkpoint_store::max_payload / 16, "v9 multi-page checkpoint fixture");
    std::vector<directory_entry> out;
    for (std::uint32_t page = 0; page < count; ++page)
    {
        const auto generation = d.u64();
        const auto slot = d.u32();
        const auto sum = d.u32();
        check(slot / 2 == page, "v9 map page escaped its two physical slots");
        const auto offset = base + std::uint64_t{slot} * sector;
        auto bytes = store.read_auxiliary(0, offset, sector);
        check(crc32c(bytes) == sum, "v9 root checksum does not name the persisted page");
        out.push_back({generation, checkpoint_store::media_size + offset, std::move(bytes)});
    }
    return out;
}

void stale_pages()
{
    constexpr auto logical = hc620_logical;
    v9_rig rig({raid_layout::raid6, 4});
    byte_buffer expected;
    std::uint32_t band = UINT32_MAX;
    std::vector<directory_entry> old;
    for (unsigned round = 0; round < 3; ++round)
    {
        auto a = round ? rig.open() : rig.create(logical, 64_KiB, options());
        const byte_buffer piece(a->stripe_bytes() + sector, static_cast<std::uint8_t>(round + 11));
        a->append(logical - 1, piece, true);
        expected.insert(expected.end(), piece.begin(), piece.end());
        band = a->zone_bands().back();
        a->close();
        a.reset();
        if (!round)
        {
            old = directory(rig);
        }
    }
    const auto current = directory(rig);
    // Each zone record is 37 bytes. The last usable zone lies in a later
    // read window, so the initial replica may differ from page zero's.
    const auto page = (67 + 37 * (logical - 1)) / 4000;
    const auto& changed = old.at(page);
    const auto& now = current.at(page);
    check(
        changed.offset == now.offset && now.generation > changed.generation && now.image != changed.image,
        "v9 fixture did not rotate a map page twice"
    );
    const auto verify = [&](v9_rig& candidate)
    {
        auto a = candidate.open(false);
        unique_bands(*a, hc620_physical);
        const auto last = a->report_zones().at(logical - 1);
        check((last.wp - last.start) * sector == expected.size(), "v9 stale last-zone write pointer");
        check(a->read(last.start, expected.size() / sector) == expected, "v9 stale last-zone data or tail");
    };
    v9_rig stale(rig);
    const auto first = (page / 128) % 4;
    stale.metadata.media[first]->overwrite(changed.offset, changed.image);
    stale.metadata.media[(first + 1) % 4]->overwrite(changed.offset, std::span(changed.image).first(511));
    verify(stale);
    for (auto& replica : stale.metadata.media)
    {
        replica->overwrite(changed.offset, changed.image);
    }
    rejects([&] { stale.open(false); });
    v9_rig torn(rig);
    for (auto& replica : torn.metadata.media)
    {
        replica->corrupt(changed.offset + sector - 1);
    }
    rejects([&] { torn.open(false); });

    // At the last HC620 zone a stale data shard must still be detected by
    // the checksum tree and reconstructed within the RAID6 fault budget.
    v9_rig damage(rig);
    const auto offset = std::uint64_t{band} * hc620_geometry.zone_blocks * sector;
    damage.media[0]->corrupt(offset);
    damage.media[1]->corrupt(offset);
    verify(damage);
    auto bad = damage.open();
    rejects([&] { bad->scrub(); });
    bad->repair_zone(logical - 1);
    bad->scrub();
    bad->close();
    bad.reset();
    damage.restart({2, 3});
    verify(damage);
}

void finish_replacement(stripe_array& a)
{
    for (unsigned i = 0; i < 512; ++i)
    {
        if (a.step_rebuild(64_KiB))
        {
            return;
        }
    }
    throw std::runtime_error("v9 rebuild did not converge");
}

std::size_t replacement_cuts()
{
    v9_rig base({raid_layout::raid5, 4}, 6, 32_MiB, small_geometry);
    witness model;
    {
        auto a = base.create(2, sector, options());
        model.append(*a, 0, 3 * a->stripe_bytes() + sector, 121, true);
        model.append(*a, 1, sector, 143, true);
        base.add_replacement(0);
        a->begin_replacement(base.replacements);
    }
    const auto rebuild = [](stripe_array& a, bool& done)
    {
        check(a.rebuild_status().has_value(), "v9 lost the enrolled rebuild marker");
        finish_replacement(a);
        done = true;
        a.checkpoint();
    };
    const auto verify = [&](v9_rig& cold, bool done, std::size_t)
    {
        {
            stripe_array a(recover_certificate(cold), cold.devices);
            model.verify(a);
            if (done)
            {
                check(a.redundancy_restored(), "v9 acknowledged rebuild completion reverted");
            }
            if (a.rebuild_status())
            {
                finish_replacement(a);
            }
            check(a.redundancy_restored(), "v9 rebuild failed to recover all member replicas");
            a.scrub();
        }
        // Discard the retired original and one other live member. The
        // replacement must supply both sealed data and its share of tails.
        cold.restart({0, 1});
        model.verify(*cold.open(false));
    };
    return replay_cuts(base, rebuild, verify);
}
} // namespace

void native_v9_recovery_tests()
{
    if (!per_request_durability)
    {
        member_runs({raid_layout::mirror, 2}, false, false, true);
        member_runs({raid_layout::raid10, 4}, false, false, true);
        member_runs({raid_layout::raid5, 4}, false, true, true);
        member_runs({raid_layout::raid6, 10}, false, false, true);
    }
    for (bool staging : {false, true})
    {
        member_runs({raid_layout::stripe, 4}, staging);
        member_runs({raid_layout::mirror, 2}, staging);
        member_runs({raid_layout::raid10, 10}, staging);
        member_runs({raid_layout::raid5, 4}, staging);
        member_runs({raid_layout::raid5, 10}, staging, true);
        member_runs({raid_layout::raid6, 4}, staging);
        member_runs({raid_layout::raid6, 10}, staging);
    }
    std::size_t cuts = 0;
    for (const auto layout : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        const raid_config config{layout, 4};
        const auto count = publication_cuts(config);
        std::cout << "  v9 " << config.name() << " publication cuts=" << count << '\n';
        cuts += count;
    }
    stale_pages();
    const auto remap = remap_cuts();
    const auto gc = filesystem_cuts();
    const auto growth = growth_cuts();
    const auto rebuild = replacement_cuts();
    std::cout << "  v9 recovery sites: publication=" << cuts << " remap=" << remap << " fsync/GC=" << gc
              << " growth=" << growth << " rebuild=" << rebuild << '\n';
}
} // namespace tau::shora::test
