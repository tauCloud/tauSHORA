#include <tau/shora/array/stripe_array.hpp>
#include "stripe_internal.hpp"

// The recovery remap job (RFC 0023 4.6 step 6, 5.4, S1-13).
//
// A zone whose members' pointers do not match its band (stripes submitted but not committed before a crash,
// or a pointer moved behind the array's back) needs its sealed stripes copied to a spare band before its next
// stripes. The job copies one zone at a time, in quanta of rebuild's budget, and holds the jobs lock (L3d) only
// for a quantum: remap, rebuild and maintenance quanta never overlap, and every member or band change of a
// job happens between two quanta, where the next quantum notices it and restarts the zone. Reads are never
// blocked: the old band stays valid below `sealed` and stays the zone's until the copy is verified and
// installed, and reads snapshot and pin it (6.2). Writes and zone operations to such a zone wait outside their
// operation, so a job draining requests never waits for them.
namespace tau::shora
{
using namespace std::chrono_literals;

void stripe_array::rearm_remap(bool ended)
{
    {
        const std::scoped_lock lock(sync_->pending);
        sync_->remap_rearm = true;
        sync_->remap_epoch += ended ? 1 : 0;
    }
    sync_->changed.notify_all();
}

void stripe_array::mark_remap(std::uint32_t index)
{
    auto& r = zones_[index];
    if (!r.needs_remap)
    {
        r.needs_remap = true;
        r.remap_failed = false;
        r.remap_cancel = false;
        const std::scoped_lock lock(sync_->pending);
        ++sync_->remaps;
    }
    rearm_remap(false); // the commit thread runs the job
}

void stripe_array::unmark_remap(std::uint32_t index)
{
    auto& r = zones_[index];
    if (!r.needs_remap)
    {
        return;
    }
    {
        const std::scoped_lock lock(sync_->pending);
        sync_->remaps -= r.remap_failed ? 0 : 1;
        sync_->remap_boost = sync_->remap_boost == index ? UINT32_MAX : sync_->remap_boost;
    }
    r.needs_remap = false;
    r.remap_failed = false;
    r.remap_cancel = false;
    rearm_remap(true);
}

void stripe_array::fail_remap(std::uint32_t index, errc code)
{
    auto& r = zones_[index];
    if (r.needs_remap && !r.remap_failed)
    {
        r.remap_failed = true;
        r.remap_error = code;
        const std::scoped_lock lock(sync_->pending);
        --sync_->remaps;
        sync_->remap_boost = sync_->remap_boost == index ? UINT32_MAX : sync_->remap_boost;
    }
    rearm_remap(true);
}

void stripe_array::find_remaps()
{
    // 4.6 step 6: one zone report per member. A zone that is not full and whose band some member holds at
    // another pointer (ahead: stripes submitted but not committed; behind: lost shards; or finished) needs a
    // remap before its next stripes. A full zone is never written again.
    std::vector<std::map<std::uint32_t, physical_zone>> reports;
    reports.reserve(devices_.size());
    for (const auto& d : devices_)
    {
        reports.push_back(d->nonempty_zones());
    }
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        auto& r = zones_[i];
        const std::scoped_lock lock(*r.lock);
        const auto& z = r.current;
        if (z.band == no_band || z.state == zone_state::full)
        {
            continue;
        }
        const auto expected = checked_mul(stripe_count(z), unit_);
        bool aligned = true;
        for (std::uint32_t m = 0; aligned && m < reports.size(); ++m)
        {
            // A rebuild target holds nothing of a zone it has not received yet: rebuild copies it (J5c).
            if (pending_target(i, m))
            {
                continue;
            }
            const auto found = reports[m].find(z.band);
            aligned = found == reports[m].end()
                          ? expected == 0
                          : found->second.wp == expected && found->second.state != zone_state::full;
        }
        if (!aligned)
        {
            mark_remap(i);
        }
    }
}

bool stripe_array::remap_pending(std::uint32_t index) const
{
    const std::shared_lock state(sync_->state);
    require_live();
    require(index < zone_count_, errc::bounds, "native zone out of bounds");
    const std::scoped_lock lock(*zones_[index].lock);
    // An array that cannot write runs no job: the request fails its admission instead of waiting.
    return zones_[index].needs_remap && !zones_[index].remap_failed && can_write();
}

std::uint32_t stripe_array::pending_remaps() const
{
    const std::scoped_lock lock(sync_->pending);
    return sync_->remaps;
}

std::vector<std::uint32_t> stripe_array::remap_zones() const
{
    const std::shared_lock state(sync_->state);
    std::vector<std::uint32_t> zones;
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        const std::scoped_lock lock(*zones_[i].lock);
        if (zones_[i].needs_remap && !zones_[i].remap_failed)
        {
            zones.push_back(i);
        }
    }
    return zones;
}

void stripe_array::abandon_remap()
{
    auto& job = sync_->remap;
    if (job.zone == no_band)
    {
        return;
    }
    const auto index = job.zone;
    const auto spare = job.spare;
    job = {};
    // Never durably owned, so free at once; the next allocation of it resets what the copy wrote (B1).
    if (spare != no_band && bands_.live_owner(spare) == band_allocator::scratch_owner)
    {
        value_or_throw(bands_.transfer(spare, band_allocator::scratch_owner, band_allocator::no_owner));
    }
    clear_busy(index);
}

bool stripe_array::remap_step(std::size_t max_bytes, std::uint32_t preferred)
{
    require_mutable();
    auto& job = sync_->remap;
    const bool writable = can_write();
    {
        // The commit thread backs off to staging_interval (or a section's re-arm) while nothing can be installed.
        const std::scoped_lock lock(sync_->pending);
        sync_->remap_blocked = !writable;
    }
    if (!writable)
    {
        // The zone and its spare go back, and the requests waiting for it fail their admission; with no job in
        // progress nobody needs waking.
        if (job.zone != no_band)
        {
            abandon_remap();
            {
                const std::scoped_lock lock(sync_->pending);
                ++sync_->remap_epoch;
            }
            sync_->changed.notify_all();
        }
        return false;
    }
    std::uint32_t index = job.zone;
    try
    {
        if (index != no_band)
        {
            // A job between two quanta may have moved the zone's band (maintenance, repair) or changed the
            // members (replacement), or a reset or finish wants the mark dropped: the zone starts over, or ends.
            bool valid = job.devices == devices_ && bands_.live_owner(job.spare) == band_allocator::scratch_owner;
            bool cancel = false;
            {
                const std::shared_lock state(sync_->state);
                const auto& r = zones_[index];
                const std::scoped_lock lock(*r.lock);
                cancel = r.remap_cancel;
                valid = valid && !cancel && r.busy && r.needs_remap && r.current.band == job.band
                        && r.current.generation == job.generation && r.current.sealed == job.stripes;
            }
            if (!valid)
            {
                abandon_remap();
                if (cancel)
                {
                    const std::shared_lock state(sync_->state);
                    const std::scoped_lock lock(*zones_[index].lock);
                    unmark_remap(index);
                }
                return true;
            }
        }
        else
        {
            // The boosted zone first, then in zone order; a zone some request holds busy waits for it.
            zone_mapping z;
            {
                const std::shared_lock state(sync_->state);
                std::uint32_t boost = UINT32_MAX;
                {
                    const std::scoped_lock lock(sync_->pending);
                    boost = sync_->remap_boost;
                }
                auto take = [&](std::uint32_t i)
                {
                    if (i >= zone_count_)
                    {
                        return false;
                    }
                    auto& r = zones_[i];
                    const std::scoped_lock lock(*r.lock);
                    // Requests wait before admission, so a zone that needs a remap has nothing in flight.
                    if (!r.needs_remap || r.remap_failed || r.busy || r.first != nullptr)
                    {
                        return false;
                    }
                    if (r.remap_cancel)
                    {
                        unmark_remap(i); // a reset or finish needs no copy
                        return false;
                    }
                    r.busy = true;
                    z = band_view(r.current, r.current.band);
                    index = i;
                    return true;
                };
                if (!take(preferred) && !take(boost))
                {
                    for (std::uint32_t i = 0; i < zone_count_ && !take(i); ++i)
                    {
                    }
                }
            }
            if (index == no_band)
            {
                return false;
            }
            job = {};
            job.zone = index;
            job.band = z.band;
            job.generation = z.generation;
            job.stripes = stripe_count(z);
            if (!remap_start(z))
            {
                return true;
            }
        }
        // A copy or verify failure ends the zone, not the array: the spare was never durably owned, and the
        // zone keeps serving reads from its old band (finding 1 of the S1-13 review).
        if (!remap_copy(max_bytes))
        {
            return true;
        }
        // Copied and verified: install band_after under L5 and commit it now, so the old band is released
        // durably and the next zone finds it free (5.4); reclaim then resets it. A failure here poisons.
        {
            const std::scoped_lock commit(sync_->commit);
            std::unique_lock state(sync_->state);
            require_live();
            install_band(index, job.spare, band_allocator::scratch_owner);
            {
                const std::scoped_lock lock(*zones_[index].lock);
                unmark_remap(index);
            }
            {
                const std::scoped_lock lock(sync_->pending);
                ++sync_->stats.remaps;
            }
            job = {};
            commit_captured(state, false);
        }
        reclaim();
        clear_busy(index);
        rearm_remap(true);
        return true;
    }
    catch (...)
    {
        poison();
        if (job.zone != no_band)
        {
            job = {};
            clear_busy(index);
        }
        sync_->changed.notify_all();
        throw;
    }
}

bool stripe_array::remap_start(const zone_mapping& z)
{
    auto& job = sync_->remap;
    const auto index = job.zone;
    // Reclaims of other bands and the allocation take their normal path: a failure poisons (remap_step), and
    // no_space on the spare breaks the reserved-spare rule (5.4), so it surfaces as one.
    {
        reclaim();
        if (band_aligned(z))
        {
            // A job moved the zone to a band that matches its members meanwhile.
            job = {};
            {
                const std::shared_lock state(sync_->state);
                const std::scoped_lock lock(*zones_[index].lock);
                unmark_remap(index);
            }
            clear_busy(index);
            return false;
        }
        // A remap may take the last spare (5.4). Speculative maintenance scratch gives way, as it did to a
        // foreground remap: the spares and the active-zone headroom (3.3) are the remap's first. A spare a
        // reclaim is resetting right now is free again once that one reset ends.
        drop_scratch();
        auto spare = bands_.allocate(band_allocator::purpose::spare, band_allocator::scratch_owner);
        if (!spare)
        {
            reclaim();
            spare = bands_.allocate(band_allocator::purpose::spare, band_allocator::scratch_owner);
        }
        while (!spare && spare.code() == errc::no_space && bands_.claimed() != 0)
        {
            require_live(); // A failed reset leaves its band pinned until reassembly.
            std::this_thread::yield();
            spare = bands_.allocate(band_allocator::purpose::spare, band_allocator::scratch_owner);
        }
        job.spare = value_or_throw(spare);
        job.devices = devices_;
    }
    try
    {
        // Resetting the spare is this zone's first write to it: a failure fails the zone only.
        const band_pin target(bands_, job.spare);
        reset_stale(job.spare);
        return true;
    }
    catch (const error& e)
    {
        fail_job(e.code);
        return false;
    }
}

bool stripe_array::remap_copy(std::size_t max_bytes)
{
    auto& job = sync_->remap;
    const auto index = job.zone;
    zone_mapping original;
    original.logical = index;
    original.sealed = job.stripes;
    original.generation = job.generation;
    original.band = job.band;
    const auto end = std::min(job.stripes, job.cursor + std::max<std::size_t>(1, max_bytes / unit_));
    if (job.cursor == job.stripes)
    {
        return true;
    }
    try
    {
        // Reads of the old band hold L4 shared like any read (6.2); the spare is written with no lock.
        const band_pin source(bands_, job.band);
        const band_pin target(bands_, job.spare);
        if (!job.verifying)
        {
            std::vector<std::vector<byte_buffer>> shards;
            {
                const std::shared_lock state(sync_->state);
                for (auto stripe = job.cursor; stripe < end; ++stripe)
                {
                    shards.push_back(physical_shards(stripe, read_stripe(original, stripe)));
                }
            }
            for (auto stripe = job.cursor; stripe < end; ++stripe)
            {
                write_stripe(job.spare, stripe, shards[stripe - job.cursor]);
            }
            manage_band(devices_, job.spare, zone_op::close);
            test_point("remap.copied", index);
        }
        else
        {
            const std::shared_lock state(sync_->state);
            const auto copy = band_view(original, job.spare);
            for (auto stripe = job.cursor; stripe < end; ++stripe)
            {
                require(
                    read_stripe(copy, stripe, true) == read_stripe(original, stripe),
                    errc::corrupt,
                    "native remap verification failed"
                );
            }
        }
    }
    catch (const error& e)
    {
        fail_job(e.code);
        return false;
    }
    job.cursor = end;
    if (job.cursor < job.stripes || !job.verifying)
    {
        if (job.cursor == job.stripes)
        {
            job.verifying = true;
            job.cursor = 0;
        }
        return false;
    }
    return true;
}

void stripe_array::fail_job(errc code)
{
    const auto index = sync_->remap.zone;
    {
        const std::shared_lock state(sync_->state);
        const std::scoped_lock lock(*zones_[index].lock);
        fail_remap(index, code);
    }
    abandon_remap();
}

bool stripe_array::remap_background()
{
    // Never waits for L3d: a job holding it may be draining requests that wait for this thread's commits.
    std::unique_lock jobs(sync_->jobs, std::try_to_lock);
    if (!jobs.owns_lock())
    {
        return false;
    }
    {
        const std::scoped_lock lock(sync_->pending);
        if (sync_->remaps == 0 || poisoned_)
        {
            return false;
        }
    }
    // The open question of 13: the job shares rebuild's budget, one quantum of its default size at a time.
    return remap_step(1_MiB, UINT32_MAX);
}

bool stripe_array::remap_quantum() noexcept
{
    try
    {
        return remap_background();
    }
    catch (...)
    {
        poison();
        return false;
    }
}

bool stripe_array::step_remap(std::size_t max_bytes)
{
    require(max_bytes >= unit_ && max_bytes <= 16_MiB, errc::bounds, "invalid native remap byte budget");
    // The caller's own writes complete before it waits for L3d, as for any job.
    while (owns_tickets() && progress(true))
    {
    }
    {
        const std::scoped_lock jobs(sync_->jobs);
        (void)remap_step(max_bytes, UINT32_MAX);
    }
    return pending_remaps() == 0;
}

void stripe_array::await_remap(std::uint32_t index)
{
    auto& s = *sync_;
    bool counted = false;
    for (;;)
    {
        std::uint64_t seen = 0;
        bool threaded = false;
        {
            const std::scoped_lock lock(s.pending);
            require_live();
            seen = s.remap_epoch;
            threaded = s.threaded && !s.stop;
            if (threaded && s.remap_boost != index)
            {
                // The zone goes to the front of the job (5.4); the commit thread tries at once.
                s.remap_boost = index;
                s.remap_rearm = true;
                s.changed.notify_all();
            }
        }
        if (!remap_pending(index))
        {
            return;
        }
        if (!counted)
        {
            counted = true;
            const std::scoped_lock lock(s.pending);
            ++s.stats.remap_waits;
        }
        // Its own writes complete first: a job may be draining them, and the remap job never waits for them.
        if (owns_tickets() && progress(true))
        {
            continue;
        }
        if (!threaded)
        {
            // Inline mode, or after the commit thread stopped: the job runs on the calling thread (7.4).
            const std::scoped_lock jobs(s.jobs);
            while (remap_pending(index))
            {
                if (!remap_step(1_MiB, index))
                {
                    // A request holds the zone busy only until it sees that the zone needs a remap.
                    require(can_write(), errc::read_only, "native array is read-only");
                    std::this_thread::yield();
                }
            }
            return;
        }
        // Bounded, as a backstop: every end of a remap, failure or abandon bumps the epoch.
        std::unique_lock lock(s.pending);
        s.changed.wait_for(lock, 100ms, [&] { return s.remap_epoch != seen || poisoned_ || s.stop; });
    }
}
} // namespace tau::shora
