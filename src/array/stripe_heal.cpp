#include <tau/shora/array/stripe_array.hpp>
#include "stripe_internal.hpp"

namespace tau::shora
{
void stripe_array::concurrency::repair_queue::member::reject(location source)
{
    bool counted = false;
    for (auto& f : recent)
    {
        if (f.source == source)
        {
            counted |= f.rejected;
            f.rejected = true;
        }
    }
    if (!counted)
    {
        ++stats.unrepairable;
    }
}

void stripe_array::read_damage(const zone_mapping& source, std::size_t stripe, std::uint32_t members, bool lost) const
{
    if (!members)
    {
        return;
    }
    using repairs = concurrency::repair_queue;
    const repairs::location location{source.logical, source.band, source.generation};
    const auto now = std::chrono::steady_clock::now();
    // The read's operation keeps the roster stable. Never take a job or
    // commit lock here, including when the caller holds L4 shared.
    const bool enabled = (!leases_.empty() || sync_->repair_target) && !journal_loss_ && !rebuild_ && !closed_
                         && options_.read_repair_kib_per_second;
    auto& q = sync_->repair_target ? *sync_->repair_target : sync_->repairs;
    const std::scoped_lock lock(q.mutex);
    auto entries = std::span(q.queue).first(q.size);
    auto entry = std::ranges::find(entries, location, &repairs::entry::source);
    for (std::size_t m = 0; m < q.slots.size(); ++m)
    {
        const auto bit = 1U << m;
        if (!(members & bit))
        {
            continue;
        }
        auto& slot = q.slots[m];
        ++slot.stats.findings;
        // A rejected copy must not be retried on every read of a hot
        // sector. A later operator scrub can still qualify it afresh.
        auto& history = slot.recent;
        const auto current = [&](const auto& f)
        { return f.source.band != no_band && now - f.seen < options_.read_failure_window; };
        const bool rejected = std::ranges::any_of(
            history,
            [&](const auto& f) { return f.source == location && current(f) && f.rejected; }
        );
        auto* at =
            std::ranges::find_if(history, [&](const auto& f) { return f.source == location && f.stripe == stripe; });
        if (at == history.end())
        {
            at = std::ranges::min_element(history, {}, &repairs::finding::seen);
        }
        *at = {location, stripe, now, rejected};
        if (enabled && !(q.failing & bit) && std::ranges::all_of(history, current))
        {
            q.failing |= bit;
            q.pending = true;
        }
        if (lost)
        {
            slot.reject(location);
            continue;
        }
        if (entry != entries.end() && (entry->members & bit))
        {
            continue;
        }
        if (!enabled || rejected || q.failing || (entry == entries.end() && q.size == q.queue.size()))
        {
            ++slot.stats.dropped;
            continue;
        }
        if (entry == entries.end())
        {
            q.queue[q.size++] = {location, 0};
            entries = std::span(q.queue).first(q.size);
            entry = entries.end() - 1;
        }
        entry->members |= bit;
        ++slot.stats.queued;
        // The enclosing operation wakes the commit thread on exit.
        q.pending = true;
    }
}

void stripe_array::concurrency::repair_queue::retire(outcome result)
{
    const std::scoped_lock lock(mutex);
    const auto current = queue.front();
    for (std::size_t i = 0; i < slots.size(); ++i)
    {
        if (!(current.members & (1U << i)))
        {
            continue;
        }
        auto& slot = slots[i];
        if (result == outcome::repaired)
        {
            ++slot.stats.repaired;
        }
        else if (result == outcome::dropped)
        {
            ++slot.stats.dropped;
        }
        else
        {
            slot.reject(current.source);
        }
    }
    std::move(queue.begin() + 1, queue.begin() + static_cast<std::ptrdiff_t>(size), queue.begin());
    --size;
    pending = size || cleanup || failing != certified;
}

// The caller has closed admission and owns L3d and L4.
void stripe_array::concurrency::repair_queue::discard()
{
    while (size)
    {
        retire(outcome::dropped);
    }
}

bool stripe_array::read_repair_pending() const
{
    return sync_->repairs.pending;
}

void stripe_array::step_read_repair()
{
    auto& q = sync_->repairs;
    if (!q.pending)
    {
        return;
    }
    const exclusive_section section(*this, std::try_to_lock);
    if (!section.admitted || !q.pending || maintenance_ || rebuild_ || !can_write())
    {
        return;
    }
    try
    {
        if (sync_->retained != no_band)
        {
            close_retained_band();
            return;
        }
        if (q.failing)
        {
            if (maintenance_scan_)
            {
                drop_scratch();
                q.cleanup = true;
            }
            q.discard();
            if (q.failing != q.certified)
            {
                publish();
                return;
            }
        }
        if (q.cleanup)
        {
            if (reclaim(true))
            {
                return;
            }
            q.cleanup = false;
        }
        // A logged reader can still enqueue through its independent view.
        // Only this worker retires entries or changes the front location.
        {
            const std::scoped_lock lock(q.mutex);
            if (!q.size)
            {
                q.pending = q.failing != q.certified;
                return;
            }
        }
        const auto& key = q.queue.front().source;
        const auto& z = mapping(key.zone);
        if (z.band != key.band || z.generation != key.generation)
        {
            if (maintenance_scan_)
            {
                drop_scratch();
                q.cleanup = true;
            }
            q.retire(concurrency::repair_queue::outcome::dropped);
            return;
        }
        if (maintenance_scan_ && maintenance_scan_->scratch != no_band && !maintenance_scan_->verifying
            && std::chrono::steady_clock::now() < repair_due_)
        {
            return;
        }
        stripe_maintenance job{
            stripe_maintenance_kind::scrub,
            store_.membership_epoch(),
            key.zone,
            false,
            options_.read_repair_kib_per_second
        };
        bool blocked = false;
        advance_maintenance(job, max_io, blocked, true);
    }
    catch (...)
    {
        poison();
        throw;
    }
}

void stripe_array::clear_failing(std::uint32_t member)
{
    const exclusive_section section(*this);
    require_mutable();
    require(member < devices_.size(), errc::bounds, "invalid failing member slot");
    require(can_write() && !checkpoint_only_ && !rebuild_, errc::read_only, "clear needs writable members");
    auto& q = sync_->repairs;
    const auto bit = 1U << member;
    if (!(q.failing & bit))
    {
        return;
    }
    if (!maintenance_ && maintenance_scan_)
    {
        drop_scratch();
        q.cleanup = true;
    }
    q.discard();
    {
        const std::scoped_lock lock(q.mutex);
        q.slots[member].recent = {};
        q.failing &= ~bit;
    }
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
} // namespace tau::shora
