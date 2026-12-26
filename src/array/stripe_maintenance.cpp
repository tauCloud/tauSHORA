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
    e.u32(1);
    e.u8(static_cast<std::uint8_t>(job.kind));
    e.u64(job.epoch);
    e.u32(job.zone);
    e.u8(job.paused);
    return e.bytes;
}

void stripe_array::decode_maintenance(decoder& d)
{
    require(
        d.string() == "tauSHORA-native-maintenance" && d.u32() == 1,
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
    maintenance_ = job;
}

std::optional<stripe_maintenance> stripe_array::maintenance_status() const
{
    const std::shared_lock state(sync_->state);
    return maintenance_;
}

void stripe_array::begin_maintenance(stripe_maintenance_kind kind)
{
    const exclusive_section section(*this, true);
    require_mutable();
    require(kind <= stripe_maintenance_kind::rebalance, errc::invalid, "unknown native maintenance kind");
    require(can_write(), errc::read_only, "native maintenance needs writable members");
    require(!rebuild_ && !maintenance_ && !store_.maintenance(), errc::resource, "another native job is active");
    store_.scrub();
    sync_->job_reconciled = false;
    maintenance_ = stripe_maintenance{kind, store_.membership_epoch(), 0, false};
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

bool stripe_array::step_maintenance(std::size_t max_bytes)
{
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
        const auto end = std::min(scan.stripes, scan.cursor + max_bytes / unit_);
        if (scan.scratch != no_band && !scan.verifying)
        {
            const band_pin from(bands_, source.band);
            const band_pin to(bands_, scan.scratch);
            for (; scan.cursor < end; ++scan.cursor)
            {
                write_stripe(
                    scan.scratch,
                    scan.cursor,
                    physical_shards(scan.cursor, read_stripe(source, scan.cursor, true))
                );
            }
            manage_band(devices_, scan.scratch, zone_op::close);
            if (scan.cursor == scan.stripes)
            {
                scan.verifying = true;
                scan.cursor = 0;
            }
            return false;
        }
        const auto checked = band_view(source, scan.scratch != no_band ? scan.scratch : source.band);
        for (; scan.cursor < end; ++scan.cursor)
        {
            (void)read_stripe(checked, scan.cursor, true);
        }
        if (scan.cursor < scan.stripes)
        {
            return false;
        }
        // The referenced record on every member (4.7.4); a tail changed since then reaches its slot
        // with the publication below.
        if (const auto& referenced = zones_[index].referenced; referenced.length)
        {
            (void)recover_tail(index, referenced, true);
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
        if (finished && job.kind == stripe_maintenance_kind::scrub)
        {
            auto tree = indexes_.upper_bound(scan.last_scrubbed_index);
            if (tree != indexes_.end())
            {
                const auto pages = std::max<std::size_t>(1, max_bytes / paged_index::page_size);
                if (tree->second.tree->scrub_pages(scan.index_cursor, pages))
                {
                    scan.last_scrubbed_index = tree->first;
                }
                return false;
            }
        }
        if (scan.scratch != no_band)
        {
            // The source band stays durably owned until this publication commits (B1).
            install_band(index, scan.scratch, band_allocator::scratch_owner);
            sync_->job_reconciled = false;
        }
        if (finished)
        {
            store_.scrub();
            if (format_version_ == native_format_version_v9)
            {
                scrub_map_pages();
            }
            maintenance_.reset(); // Ends the lifetime of job.
        }
        else
        {
            job.zone = index + 1;
        }
        maintenance_scan_.reset();
        publish();
        return finished;
    }
    catch (...)
    {
        poison();
        throw;
    }
}
} // namespace tau::shora
