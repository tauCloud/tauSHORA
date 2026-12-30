#include <tau/shora/array/stripe_array.hpp>
#include "stripe_internal.hpp"

#include <algorithm>

namespace tau::shora
{
byte_buffer stripe_array::encode_maintenance() const
{
    const auto& job = require_value(maintenance_, errc::invalid, "no native maintenance job");
    encoder e;
    e.string("tauSHORA-native-maintenance");
    e.u32(5);
    e.u8(static_cast<std::uint8_t>(job.kind));
    e.u64(job.epoch);
    e.u32(job.zone);
    e.u8(job.paused);
    if (job.kind == stripe_maintenance_kind::scrub)
    {
        // Only completed zones and certified metadata replacements.
        // A reset or crash discards any in-flight observations.
        const auto& report = maintenance_report_;
        e.u32(job.repair_kib_per_second);
        e.u64(report.repaired_zones);
        e.u64(report.repaired_shards);
        e.u64(report.repaired_metadata);
        e.u64(report.failed_zones);
        e.u64(report.interrupted);
        e.u8(report.complete);
        e.u64(report.stripes);
        e.u64(report.unrepairable);
        for (auto count : report.counts)
        {
            e.u64(count);
        }
        for (const auto& f : report.findings)
        {
            e.u8(static_cast<std::uint8_t>(f.kind));
            e.u32(f.member);
            e.u8(f.repairable);
            e.u64(f.object);
            e.u32(f.zone);
            e.u32(f.stripe);
            e.u64(f.generation);
            e.u64(f.first);
            e.u64(f.length);
        }
    }
    require(e.bytes.size() <= 4_KiB, errc::bounds, "oversized maintenance annotation");
    return e.bytes;
}

void stripe_array::decode_maintenance(decoder& d)
{
    require(
        d.string() == "tauSHORA-native-maintenance" && d.u32() == 5,
        errc::unsupported,
        "unknown native maintenance annotation"
    );
    stripe_maintenance job;
    job.kind = static_cast<stripe_maintenance_kind>(d.u8());
    job.epoch = d.u64();
    job.zone = d.u32();
    auto paused = d.u8();
    require(paused <= 1, errc::corrupt, "invalid native maintenance pause state");
    job.paused = paused;
    if (job.kind == stripe_maintenance_kind::scrub)
    {
        auto& report = maintenance_report_;
        job.repair_kib_per_second = d.u32();
        report.repaired_zones = d.u64();
        report.repaired_shards = d.u64();
        report.repaired_metadata = d.u64();
        report.failed_zones = d.u64();
        report.interrupted = d.u64();
        const auto complete = d.u8();
        require(complete <= 1, errc::corrupt, "invalid scrub coverage");
        report.complete = complete;
        report.stripes = d.u64();
        report.unrepairable = d.u64();
        for (auto& count : report.counts)
        {
            count = d.u64();
            report.errors = checked_add(report.errors, count);
        }
        const auto shards = checked_add(report.counts[0], report.counts[1]);
        require(
            report.interrupted <= report.counts[static_cast<std::size_t>(damage_kind::journal_copy)]
                && report.unrepairable <= report.errors && report.repaired_shards <= shards
                && report.repaired_metadata <= report.errors - shards - report.interrupted
                && report.repaired_metadata + report.repaired_shards <= report.errors - report.unrepairable
                && report.repaired_zones <= job.zone && report.failed_zones <= job.zone - report.repaired_zones
                && (job.repair_kib_per_second
                    || (!report.repaired_zones && !report.repaired_shards && !report.failed_zones
                        && !report.repaired_metadata)),
            errc::corrupt,
            "invalid scrub counters"
        );
        while (report.findings.size() < std::min<std::uint64_t>(report.errors, scrub_report::limit))
        {
            const auto kind = static_cast<damage_kind>(d.u8());
            const auto member = d.u32();
            const auto repairable = d.u8();
            require(
                kind <= damage_kind::tail_copy && (member == no_band || member < store_.config().members)
                    && repairable <= 1,
                errc::corrupt,
                "invalid scrub finding"
            );
            scrub_finding f{kind, member, repairable != 0, d.u64(), d.u32(), d.u32(), d.u64(), d.u64(), d.u64()};
            require(
                (f.zone == no_band || f.zone < zone_count_) && f.length <= UINT64_MAX - f.first,
                errc::corrupt,
                "invalid scrub location"
            );
            report.findings.push_back(f);
        }
    }
    maintenance_ = job;
}

std::optional<stripe_maintenance> stripe_array::maintenance_status() const
{
    const std::shared_lock state(sync_->state);
    return maintenance_;
}

scrub_report stripe_array::maintenance_report() const
{
    const std::shared_lock state(sync_->state);
    auto report = maintenance_report_;
    report.complete &= !maintenance_ && !poisoned_;
    return report;
}

void stripe_array::start_repair(
    checkpoint_store store,
    std::vector<std::shared_ptr<zoned_device>> devices,
    std::uint32_t kib_per_second
)
{
    require(kib_per_second, errc::invalid, "repair needs a positive rate");
    // Take all leases and verify history before J4 can retire the old log.
    native_media_audit history;
    stripe_array array(audit_tag{history, true}, std::move(store), std::move(devices));
    require(!history.uncorrectable, errc::corrupt, "uncertain journal history");
    auto& target = array.store_;
    scrub_report initial;
    if (!target.healthy() || target.maintenance())
    {
        if (!target.maintenance())
        {
            target.scrub_copies(initial);
            require(!initial.unrepairable, errc::corrupt, "cannot verify checkpoint source");
            target.begin_repair();
        }
        while (!target.step_maintenance(checkpoint_store::bank_size))
        {
        }
        target.scrub();
    }
    array.start_maintenance(stripe_maintenance_kind::scrub, kib_per_second, std::move(initial));
    array.close();
}

void stripe_array::begin_maintenance(stripe_maintenance_kind kind, std::uint32_t repair_kib_per_second)
{
    start_maintenance(kind, repair_kib_per_second, {});
}

void stripe_array::start_maintenance(stripe_maintenance_kind kind, std::uint32_t rate, scrub_report initial)
{
    const exclusive_section section(*this, true);
    require_mutable();
    require(kind <= stripe_maintenance_kind::rebalance, errc::invalid, "unknown native maintenance kind");
    require(!rate || kind == stripe_maintenance_kind::scrub, errc::invalid, "repair requires scrub");
    require(can_write(), errc::read_only, "native maintenance needs writable members");
    require(!rebuild_ && !maintenance_ && !store_.maintenance(), errc::resource, "another native job is active");
    std::vector<std::uint8_t> refresh;
    if (kind == stripe_maintenance_kind::scrub)
    {
        // Check the current epoch before publishing the job retires it.
        scrub_metadata(initial, rate ? &refresh : nullptr);
        if (rate)
        {
            if (initial.unrepairable || !initial.complete)
            {
                initial.complete = false;
                maintenance_report_ = std::move(initial);
                throw error(errc::corrupt, "no verified metadata source for repair");
            }
            // These counts become visible with the replacement certificate.
            initial.repaired_metadata = initial.errors - initial.interrupted;
        }
    }
    else
    {
        initial.complete = false;
        store_.scrub();
    }
    // An operator job takes the single spare from speculative read repair.
    drop_scratch();
    sync_->job_reconciled = false;
    maintenance_ = stripe_maintenance{kind, store_.membership_epoch(), 0, false, rate};
    repair_due_ = {};
    {
        const std::scoped_lock lock(sync_->pending);
        if (!checkpoint_budget_locked(zone_count_).fits())
        {
            maintenance_.reset();
            throw error(errc::no_space, "no checkpoint room for maintenance");
        }
    }
    maintenance_report_ = std::move(initial);
    try
    {
        publish(refresh);
    }
    catch (...)
    {
        maintenance_report_.repaired_metadata = 0;
        poison();
        throw;
    }
}

void stripe_array::pause_maintenance(bool paused)
{
    const exclusive_section section(*this);
    require_mutable();
    require(can_write(), errc::read_only, "pause requires a writable native maintenance job");
    require_value(maintenance_, errc::read_only, "pause requires a writable native maintenance job").paused = paused;
    try
    {
        publish();
    }
    catch (...)
    {
        poison();
        throw;
    }
}

void stripe_array::cancel_maintenance()
{
    const exclusive_section section(*this, true);
    require_mutable();
    require(maintenance_ && can_write(), errc::read_only, "cancel requires a writable native maintenance job");
    maintenance_.reset();
    maintenance_report_.complete = false;
    drop_scratch();
    try
    {
        publish();
    }
    catch (...)
    {
        poison();
        throw;
    }
    // Scratch is now an orphan. Normal bounded reclamation or foreground
    // remapping reclaims it; cancellation never undoes a committed relocation.
}

std::chrono::nanoseconds stripe_array::maintenance_delay() const
{
    const std::shared_lock state(sync_->state);
    if (!maintenance_ || maintenance_->paused || !maintenance_->repair_kib_per_second || poisoned_ || closed_)
    {
        return {};
    }
    return std::max(
        std::chrono::nanoseconds::zero(),
        std::chrono::ceil<std::chrono::nanoseconds>(repair_due_ - std::chrono::steady_clock::now())
    );
}

void stripe_array::pace_repair(std::uint32_t kib_per_second)
{
    // No saved credit across pauses, zone changes or restarts. Charge the
    // next unit before copying it, including the first unit of a band.
    const auto rate = std::uint64_t{kib_per_second} * 1024;
    const auto ns = (std::uint64_t{unit_} * 1'000'000'000 + rate - 1) / rate;
    repair_due_ = std::chrono::steady_clock::now() + std::chrono::nanoseconds(ns);
}

void stripe_array::abandon_repair(maintenance_scan& scan)
{
    value_or_throw(bands_.transfer(scan.scratch, band_allocator::scratch_owner, band_allocator::no_owner));
    scan.scratch = no_band;
    ++scan.report.failed_zones;
    sync_->job_reconciled = false;
}

namespace
{
std::uint32_t member_mask(std::span<const std::uint32_t> missing)
{
    std::uint32_t mask = 0;
    for (auto member : missing)
    {
        mask |= 1U << member;
    }
    return mask;
}
} // namespace

void stripe_array::copy_repair_stripe(const zone_mapping& source, maintenance_scan& scan)
{
    // Recheck under the same pins as the write. The earlier scan only
    // justified reserving scratch; it never authorizes a later write.
    auto probe = probe_zone(source);
    std::vector<byte_buffer> shards;
    const auto stripe = scan.cursor++;
    scrub_stripe(source, stripe, probe, scan.report, &shards);
    if (!maintenance_ && !probe.missing.empty())
    {
        read_damage(source, stripe, member_mask(probe.missing));
    }
    if (shards.empty() || sync_->repairs.failing)
    {
        abandon_repair(scan);
        return;
    }
    try
    {
        write_stripe(scan.scratch, stripe, shards);
    }
    catch (const error& e)
    {
        // Automatic repair can encounter a persistently unreadable
        // destination. Only disposable scratch has been written here.
        if (e.code != errc::corrupt && (maintenance_ || (e.code != errc::io && e.code != errc::unavailable)))
        {
            throw;
        }
        // A failed readback is not damage to the mapped source.
        abandon_repair(scan);
    }
}

void stripe_array::install_repair(std::uint32_t index, const maintenance_scan& scan)
{
    install_band(index, scan.scratch, band_allocator::scratch_owner);
    const std::scoped_lock lock(*zones_[index].lock);
    zones_[index].ready_band = no_band;
    zones_[index].finished_band = no_band;
    unmark_remap(index);
    sync_->job_reconciled = false;
}

bool stripe_array::step_maintenance(std::size_t max_bytes)
{
    if (maintenance_delay().count() > 0 && max_bytes >= unit_ && max_bytes <= 16_MiB)
    {
        return false;
    }
    bool blocked = false;
    const bool finished = try_step_maintenance(max_bytes, blocked);
    bool threaded = false;
    {
        const std::scoped_lock lock(sync_->pending);
        threaded = sync_->threaded && !sync_->stop;
    }
    if (blocked && !threaded)
    {
        // Inline mode: nothing else advances the remap job that blocks the relocation, so this caller does,
        // one quantum of the same budget, once the section has ended (S1-13).
        (void)step_remap(max_bytes);
    }
    return finished;
}

bool stripe_array::try_step_maintenance(std::size_t max_bytes, bool& blocked)
{
    const exclusive_section section(*this, true, exclusive_section::staged_batches::unless_paused);
    require_mutable();
    auto& job = require_value(maintenance_, errc::invalid, "no native maintenance job");
    require(can_write(), errc::read_only, "native maintenance needs writable members");
    require(max_bytes >= unit_ && max_bytes <= 16_MiB, errc::bounds, "invalid native maintenance byte budget");
    if (job.paused)
    {
        return false;
    }
    return advance_maintenance(job, max_bytes, blocked, false);
}

// A read repair borrows only the volatile band cursor. Its publication
// carries no maintenance suffix and cannot advance an operator job.
bool stripe_array::advance_maintenance(stripe_maintenance& job, std::size_t max_bytes, bool& blocked, bool background)
{
    scrub_report empty;
    auto& previous = background ? empty : maintenance_report_;
    const auto confirmed_metadata = maintenance_report_.repaired_metadata;
    try
    {
        auto index = job.zone;
        const auto& source = mapping(index);
        if (maintenance_scan_
            && (maintenance_scan_->zone != index || maintenance_scan_->band != source.band
                || maintenance_scan_->generation != source.generation
                || maintenance_scan_->stripes != stripe_count(source)))
        {
            drop_scratch();
            sync_->job_reconciled = false;
        }
        // Reconcile once per assembly or job. A v9 member can have tens
        // of thousands of bands. Do not rescan all of them between data
        // quanta. Foreground operations reconcile their own releases.
        if (format_version_ != native_format_version_v9 || !sync_->job_reconciled)
        {
            if (reclaim(true))
            {
                return false;
            }
            sync_->job_reconciled = true;
        }
        if (!maintenance_scan_)
        {
            maintenance_scan_ = maintenance_scan{index, source.band, no_band, source.generation, stripe_count(source)};
            maintenance_scan_->report = previous;
            if (job.kind == stripe_maintenance_kind::rebalance && stripe_count(source) != 0)
            {
                // Scratch is never durably owned before the relocation commits (B1). A remap has priority on the
                // spares and the active-zone headroom (3.3, 5.4): the relocation waits while the job holds a zone.
                if (sync_->remap.zone != no_band)
                {
                    maintenance_scan_.reset();
                    blocked = true;
                    return false;
                }
                maintenance_scan_->scratch =
                    value_or_throw(bands_.allocate(band_allocator::purpose::spare, band_allocator::scratch_owner));
            }
        }
        auto& scan = *maintenance_scan_;
        const bool repair = job.repair_kib_per_second != 0;
        if (repair && sync_->repairs.failing && scan.scratch != no_band)
        {
            drop_scratch();
            sync_->job_reconciled = false;
            return false;
        }
        const auto end = std::min(scan.stripes, scan.cursor + max_bytes / unit_);
        if (scan.scratch != no_band && !scan.verifying)
        {
            const band_pin from(bands_, source.band);
            const band_pin to(bands_, scan.scratch);
            if (repair)
            {
                if (std::chrono::steady_clock::now() < repair_due_)
                {
                    return false;
                }
                copy_repair_stripe(source, scan);
                if (scan.scratch == no_band)
                {
                    return false;
                }
            }
            else
            {
                for (; scan.cursor < end; ++scan.cursor)
                {
                    write_stripe(
                        scan.scratch,
                        scan.cursor,
                        physical_shards(scan.cursor, read_stripe(source, scan.cursor, true))
                    );
                }
            }
            manage_band(devices_, scan.scratch, zone_op::close);
            if (scan.cursor == scan.stripes)
            {
                scan.verifying = true;
                scan.cursor = 0;
            }
            else if (repair)
            {
                pace_repair(job.repair_kib_per_second);
            }
            return false;
        }
        const auto checked = band_view(source, scan.scratch != no_band ? scan.scratch : source.band);
        const bool scrub = job.kind == stripe_maintenance_kind::scrub;
        const auto scan_tree = [&]
        {
            auto tree = indexes_.upper_bound(scan.last_scrubbed_index);
            if (tree == indexes_.end())
            {
                return false;
            }
            const auto pages = std::max<std::size_t>(1, max_bytes / paged_index::page_size);
            auto& index_tree = *tree->second.tree;
            paged_index::page_visit damaged;
            if (index_tree.scrub_pages(scan.index_cursor, pages, &scan.report, repair ? &damaged : nullptr))
            {
                scan.last_scrubbed_index = tree->first;
            }
            else if (damaged.ref.present())
            {
                // Discard the tentative walk. Only the path rechecked in
                // this step is part of the durable report. A concurrent
                // foreground checkpoint can change the root between steps.
                scrub_report copies;
                if (index_tree.stage_repair(damaged, copies))
                {
                    scan.index_cursor = {};
                    for (auto* out : {&maintenance_report_, &scan.report})
                    {
                        for (const auto& finding : copies.findings)
                        {
                            out->add(finding);
                        }
                        const auto extra = copies.errors - copies.findings.size();
                        out->errors += extra;
                        out->counts[static_cast<std::size_t>(damage_kind::index_page)] += extra;
                        out->repaired_metadata += copies.errors;
                    }
                    publish();
                }
            }
            return true;
        };
        // Do not leave a verified replacement waiting on the final index walk.
        if (!background && repair && scan.verifying && !scan.cursor && index + 1 == zone_count_ && scan_tree())
        {
            return false;
        }
        const bool reading = scan.cursor < end;
        auto probe = scrub && reading ? probe_zone(checked) : stripe_probe{};
        for (; scan.cursor < end; ++scan.cursor)
        {
            if (repair && scan.verifying)
            {
                // No degraded acceptance on the destination. Its errors are
                // not findings about live file ranges.
                scrub_report destination;
                scrub_stripe(checked, scan.cursor, probe, destination);
                if (!destination.clean())
                {
                    abandon_repair(scan);
                    scan.cursor = scan.stripes;
                    return false;
                }
            }
            else if (scrub)
            {
                scrub_stripe(checked, scan.cursor, probe, scan.report);
                if (background && !probe.missing.empty())
                {
                    read_damage(source, scan.cursor, member_mask(probe.missing));
                    if (sync_->repairs.failing)
                    {
                        return false;
                    }
                }
            }
            else
            {
                (void)read_stripe(checked, scan.cursor, true);
            }
        }
        if (scan.cursor < scan.stripes)
        {
            return false;
        }
        const auto shard_errors = [&](damage_kind kind)
        {
            const auto k = static_cast<std::size_t>(kind);
            return scan.report.counts[k] - previous.counts[k];
        };
        const auto damaged = shard_errors(damage_kind::data_shard) + shard_errors(damage_kind::parity);
        if (repair && !sync_->repairs.failing && scan.scratch == no_band && damaged
            && scan.report.unrepairable == previous.unrepairable && scan.report.failed_zones == previous.failed_zones)
        {
            if (reading)
            {
                return false; // Reserve and reset scratch in a separate quantum.
            }
            if (sync_->remap.zone != no_band)
            {
                blocked = true;
                return false;
            }
            auto spare = bands_.allocate(band_allocator::purpose::spare, band_allocator::scratch_owner);
            if (!spare && spare.code() == errc::no_space)
            {
                // A reader can still pin the last released band.
                sync_->job_reconciled = false;
                return false;
            }
            scan.scratch = value_or_throw(spare);
            reset_stale(scan.scratch);
            scan.cursor = 0;
            // Count the fresh copy pass once, including any newly failed
            // source shards. The preliminary pass is still tentative.
            scan.report = previous;
            pace_repair(job.repair_kib_per_second);
            return false;
        }
        if (background)
        {
            using outcome = concurrency::repair_queue::outcome;
            auto& q = sync_->repairs;
            if (q.failing)
            {
                // A logged reader can suspend repair during verification.
                // The next turn discards scratch and records the flag.
                return false;
            }
            auto result =
                scan.report.unrepairable || scan.report.failed_zones ? outcome::unrepairable : outcome::dropped;
            if (scan.scratch != no_band)
            {
                install_repair(index, scan);
                publish();
                result = outcome::repaired;
                q.cleanup = true;
            }
            maintenance_scan_.reset();
            q.retire(result);
            return true;
        }
        if (format_version_ == native_format_version_v9 && scan.scratch == no_band)
        {
            // Publish a bounded empty run together. Leave the final zone
            // for the paged-index scrub cursor when further steps are needed.
            const auto stop = std::min(zone_count_ - 1, index + 1024);
            while (index + 1 < stop)
            {
                const auto& r = zones_[index + 1];
                if (r.current.band != no_band || r.current.sealed || !r.current.tail().empty() || r.tail_changed
                    || r.referenced.length)
                {
                    break;
                }
                ++index;
            }
        }
        const bool finished = index + 1 == zone_count_;
        if (finished && scrub && !scan.verifying && scan_tree())
        {
            return false;
        }
        // Check the latest referenced tail once, even when the final tree
        // walk took several quanta. Empty-zone batching can advance index.
        if (const auto& ref = zones_[scan.zone].referenced; ref.length)
        {
            const auto before = scan.report.errors;
            const auto tail = recover_tail(scan.zone, ref, true, scrub ? &scan.report : nullptr);
            if (repair && !tail.empty() && scan.report.errors != before)
            {
                auto& zone = zones_[scan.zone];
                if (!zone.tail_changed)
                {
                    require(zone.current.tail() == tail, errc::corrupt, "tail differs from its verified source");
                    zone.change_tail();
                }
                // A newer staged tail (including a seal or reset) already
                // retires the reference. Never restore old bytes over it.
                scan.report.repaired_metadata += scan.report.errors - before;
            }
        }
        if (scrub)
        {
            if (scan.scratch != no_band)
            {
                ++scan.report.repaired_zones;
                scan.report.repaired_shards += damaged;
            }
            maintenance_report_ = std::move(scan.report);
        }
        if (scan.scratch != no_band)
        {
            // The source band stays durably owned until this publication commits (B1).
            install_repair(index, scan);
        }
        std::vector<std::uint8_t> refresh;
        if (finished)
        {
            if (scrub)
            {
                auto& report = maintenance_report_;
                const auto before = report.errors;
                const auto lost = report.unrepairable;
                scrub_metadata(report, repair ? &refresh : nullptr);
                if (repair)
                {
                    require(report.unrepairable == lost, errc::corrupt, "lost metadata source during scrub");
                    report.repaired_metadata += report.errors - before;
                }
            }
            else
            {
                store_.scrub();
                if (format_version_ == native_format_version_v9)
                {
                    scrub_map_pages();
                }
            }
            maintenance_.reset(); // Ends the lifetime of job.
        }
        else
        {
            job.zone = index + 1;
        }
        maintenance_scan_.reset();
        publish(refresh, repair);
        return finished;
    }
    catch (...)
    {
        // A failed readback can leave the certificate outcome uncertain.
        // Only recovery can give credit for this step in that case.
        maintenance_report_.repaired_metadata = confirmed_metadata;
        poison();
        throw;
    }
}
} // namespace tau::shora
