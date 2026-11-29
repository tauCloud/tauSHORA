#include <tau/shora/array/stripe_array.hpp>

#include <algorithm>
#include <set>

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
    std::scoped_lock lock(mutex_);
    return maintenance_;
}

void stripe_array::begin_maintenance(stripe_maintenance_kind kind)
{
    std::scoped_lock lock(mutex_);
    require(kind <= stripe_maintenance_kind::rebalance, errc::invalid, "unknown native maintenance kind");
    require(can_write(), errc::read_only, "native maintenance needs writable members");
    require(!rebuild_ && !maintenance_ && !store_.maintenance(), errc::resource, "another native job is active");
    store_.scrub();
    maintenance_ = stripe_maintenance{kind, store_.membership_epoch(), 0, false};
    try
    {
        publish(zones_);
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

void stripe_array::pause_maintenance(bool paused)
{
    std::scoped_lock lock(mutex_);
    require(can_write(), errc::read_only, "pause requires a writable native maintenance job");
    require_value(maintenance_, errc::read_only, "pause requires a writable native maintenance job").paused = paused;
    try
    {
        publish(zones_);
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

void stripe_array::cancel_maintenance()
{
    std::scoped_lock lock(mutex_);
    require(maintenance_ && can_write(), errc::read_only, "cancel requires a writable native maintenance job");
    maintenance_.reset();
    maintenance_scan_.reset();
    try
    {
        publish(zones_);
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
    // Scratch is now an orphan. Normal bounded reclamation or foreground
    // remapping reclaims it; cancellation never undoes a committed relocation.
}

bool stripe_array::step_maintenance(std::size_t max_bytes)
{
    std::scoped_lock lock(mutex_);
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
        const auto& source = zones_[index];
        if (maintenance_scan_
            && (maintenance_scan_->zone != index || maintenance_scan_->band != source.band
                || maintenance_scan_->generation != source.generation
                || maintenance_scan_->stripes != stripe_count(source)))
        {
            maintenance_scan_.reset();
        }
        if (reclaim(true))
        {
            return false;
        }
        if (!maintenance_scan_)
        {
            maintenance_scan_ = maintenance_scan{index, source.band, no_band, source.generation, stripe_count(source)};
            if (job.kind == stripe_maintenance_kind::rebalance && stripe_count(source) != 0)
            {
                std::set<std::uint32_t> owned;
                for (const auto& z : zones_)
                {
                    if (z.band != no_band)
                    {
                        owned.insert(z.band);
                    }
                }
                std::uint32_t spare = 0;
                while (owned.contains(spare))
                {
                    ++spare;
                }
                require(spare < physical_zones_, errc::no_space, "no native maintenance scratch band");
                maintenance_scan_->scratch = spare;
            }
        }
        auto& scan = *maintenance_scan_;
        const auto end = std::min(scan.stripes, scan.cursor + max_bytes / unit_);
        if (scan.scratch != no_band && !scan.verifying)
        {
            for (; scan.cursor < end; ++scan.cursor)
            {
                write_stripe(
                    scan.scratch,
                    scan.cursor,
                    physical_shards(scan.cursor, read_stripe(source, scan.cursor, true))
                );
            }
            for (const auto& d : devices_)
            {
                d->manage_zone(scan.scratch, zone_op::close);
            }
            if (scan.cursor == scan.stripes)
            {
                scan.verifying = true;
                scan.cursor = 0;
            }
            return false;
        }
        auto checked = source;
        if (scan.scratch != no_band)
        {
            checked.band = scan.scratch;
        }
        for (; scan.cursor < end; ++scan.cursor)
        {
            (void)read_stripe(checked, scan.cursor, true);
        }
        if (scan.cursor < scan.stripes)
        {
            return false;
        }
        if (!source.tail.empty())
        {
            (void)
                recover_tail(index, source, static_cast<std::uint32_t>(source.tail.size()), crc32c(source.tail), true);
        }
        const bool finished = index + 1 == zones_.size();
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
        auto next = zones_;
        if (scan.scratch != no_band)
        {
            next[index].band = scan.scratch;
        }
        if (finished)
        {
            store_.scrub();
            maintenance_.reset(); // Ends the lifetime of job.
        }
        else
        {
            ++job.zone;
        }
        maintenance_scan_.reset();
        publish(std::move(next));
        return finished;
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}
} // namespace tau::shora
