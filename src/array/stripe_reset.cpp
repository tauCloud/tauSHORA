#include "stripe_internal.hpp"

namespace tau::shora
{
namespace
{
using timer = std::chrono::steady_clock;

std::uint64_t nanos(timer::duration elapsed)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
}
} // namespace

void stripe_array::wait_resets(std::uint64_t below)
{
    auto& s = *sync_;
    std::unique_lock lock(s.pending);
    auto& stats = s.stats;
    auto ready = [&] { return poisoned_ || s.reset_error || stats.resets_queued - stats.resets_done < below; };
    if (!ready())
    {
        ++stats.reset_waits;
        auto start = timer::now();
        ++s.reset_waiters;
        s.reset_changed.notify_all();
        s.reset_changed.wait(lock, ready);
        --s.reset_waiters;
        stats.reset_wait_ns += nanos(timer::now() - start);
    }
    if (s.reset_error)
    {
        std::rethrow_exception(s.reset_error);
    }
    require_live();
}

void stripe_array::drain_resets()
{
    wait_resets(1);
}

// Called under the batch's exclusive section, after durable owner publication.
// No allocation can slip between publication, the claim and queue insertion.
void stripe_array::queue_resets(std::span<const std::uint32_t> bands)
{
    auto& s = *sync_;
    if (bands.empty())
    {
        return;
    }
    if (!s.resetter.joinable())
    {
        s.resetter = std::thread([this] { reset_loop(); });
    }
    // Never merge distinct durable releases. Split a large release at the
    // configured depth so even a one-slot queue makes progress.
    while (!bands.empty())
    {
        const auto count = std::min<std::size_t>(
            {bands.size(), options_.deferred_reset_limit, options_.schedule_reclamation ? 4U : 1U}
        );
        wait_resets(options_.deferred_reset_limit - count + 1);
        auto group = bands.first(count);
        for (auto band : group)
        {
            require(bands_.claim(band), errc::corrupt, "released native band is still owned or pinned");
        }
        {
            const std::scoped_lock lock(s.pending);
            require_live();
            auto& stats = s.stats;
            s.resets.push_back({stats.resets_queued + 1, {group.begin(), group.end()}, timer::now()});
            stats.resets_queued += count;
            stats.reset_peak = std::max(stats.reset_peak, stats.resets_queued - stats.resets_done);
        }
        s.reset_changed.notify_all();
        bands = bands.subspan(count);
    }
}

// Keep a foreground cushion above persisted remap spares for eight
// groups after a real allocation stall. Otherwise, with at least two
// bands ready, allow one more target to arrive during evacuation.
// This only steers GC. The allocator still enforces the hard reserve.
std::size_t stripe_array::gc_band_budget(std::size_t limit) const
{
    if (!options_.schedule_reclamation || limit <= 1)
    {
        return limit;
    }
    const std::shared_lock state(sync_->state);
    const auto free = bands_.free_bands();
    const std::scoped_lock lock(sync_->pending);
    auto& stats = sync_->stats;
    auto pending = stats.resets_queued - stats.resets_done;
    if (!pending)
    {
        return limit;
    }
    const auto spare = journal_.reserved_spares;
    const auto ready = free > spare ? free - spare : 0;
    const auto protect = std::min<std::uint64_t>(pending, 2);
    const auto budget = stats.reset_groups < sync_->conserve_until ? (ready > protect ? ready - protect : 1)
                                                                   : (ready >= 2 ? ready + 1 : 1);
    const auto allowed = std::min<std::size_t>(limit, budget);
    stats.reserve_limits += allowed < limit;
    return allowed;
}

// First-band allocation still respects reserved spares. A quarantined band
// can temporarily be the only other choice. Sample before trying to allocate
// so a completion racing the failed attempt cannot cause a missed wakeup.
std::uint32_t stripe_array::allocate_band(std::uint32_t index)
{
    for (;;)
    {
        std::uint64_t pending = 0;
        if (options_.deferred_reset_limit)
        {
            const std::scoped_lock lock(sync_->pending);
            require_live();
            pending = sync_->stats.resets_queued - sync_->stats.resets_done;
        }
        auto band = bands_.allocate(band_allocator::purpose::zone, index);
        if (band || band.code() != errc::no_space || !pending)
        {
            return value_or_throw(band);
        }
        {
            const std::scoped_lock lock(sync_->pending);
            sync_->conserve_until = sync_->stats.reset_groups + 8;
        }
        wait_resets(pending);
    }
}

void stripe_array::reset_loop() noexcept
{
    auto& s = *sync_;
    try
    {
        for (;;)
        {
            concurrency::reset_job job{};
            {
                std::unique_lock lock(s.pending);
                auto stopped = [&] { return s.reset_stop || poisoned_; };
                s.reset_changed.wait(lock, [&] { return stopped() || !s.resets.empty(); });
                if (options_.pace_resets && !stopped())
                {
                    // Only wait on L8 state. An outstanding write can itself
                    // need a free band. A waiter, a second release or pressure
                    // on the reserve always takes priority over the grace.
                    auto urgent = [&]
                    {
                        return s.reset_waiters || s.resets.size() > 1
                               || s.stats.resets_queued - s.stats.resets_done >= options_.deferred_reset_limit
                               || s.stats.reset_groups < s.conserve_until;
                    };
                    const auto queued = s.resets.front().queued;
                    const auto start = timer::now();
                    const auto grace = queued + std::chrono::microseconds(250);
                    const auto deadline = queued + std::chrono::milliseconds(2);
                    if (!urgent() && start < deadline)
                    {
                        ++s.stats.reset_graces;
                        auto interrupt = [&] { return stopped() || urgent(); };
                        if (start < grace)
                        {
                            s.reset_changed.wait_until(lock, grace, interrupt);
                        }
                        if (!interrupt() && (s.publications || s.member_writes))
                        {
                            ++s.stats.reset_yields;
                            s.reset_changed.wait_until(
                                lock,
                                deadline,
                                [&] { return interrupt() || (!s.publications && !s.member_writes); }
                            );
                        }
                        s.stats.reset_delay_ns += nanos(timer::now() - start);
                    }
                    s.stats.reset_urgent += urgent();
                }
                else if (s.publications && !stopped())
                {
                    ++s.stats.reset_yields;
                    // Bound priority under a stream of independent FLUSHes.
                    s.reset_changed
                        .wait_for(lock, std::chrono::milliseconds(2), [&] { return stopped() || !s.publications; });
                }
                if (stopped())
                {
                    return;
                }
                require_live();
                job = std::move(s.resets.front());
                s.resets.pop_front();
            }
            test_point("reset.deferred", job.bands.front());
            auto start = timer::now();
            auto& engine = s.reset_io ? *s.reset_io : store_.io();
            io::batch batch(engine);
            if (s.reset_io && job.bands.size() > 1)
            {
                for (const auto& member : devices_)
                {
                    batch.add_resets(engine.queue_for(member), job.bands);
                }
            }
            else
            {
                // Preserve individual commands and simulator fault sites.
                for (auto band : job.bands)
                {
                    for (const auto& member : devices_)
                    {
                        batch.add(engine.queue_for(member), io::opcode::zone_reset, band);
                    }
                }
            }
            batch.run();
            const auto service = nanos(timer::now() - start);
            if (options_.reset_observer)
            {
                for (std::size_t i = 0; i < job.bands.size(); ++i)
                {
                    options_.reset_observer(
                        {job.ticket + i,
                         job.bands[i],
                         nanos(start - job.queued),
                         service,
                         job.ticket,
                         job.bands.size(),
                         start}
                    );
                }
            }
            for (auto band : job.bands)
            {
                bands_.unpin(band);
            }
            {
                const std::scoped_lock lock(s.pending);
                ++s.stats.reset_groups;
                s.stats.resets_done += job.bands.size();
                s.stats.reset_service_ns += service;
            }
            s.reset_changed.notify_all();
        }
    }
    catch (...)
    {
        // Keep this group and the remaining queue pinned. Only reassembly
        // may reconcile members after a partial or failed physical reset.
        {
            const std::scoped_lock lock(s.pending);
            poisoned_ = true;
            s.reset_error = std::current_exception();
            ++s.stats.resets_failed;
        }
        poison();
    }
}

// Destruction is not a clean close. Join an issued operation but leave
// outstanding unissued releases for writable recovery / reset_stale().
void stripe_array::stop_resets() noexcept
{
    auto& s = *sync_;
    if (s.resetter.joinable())
    {
        {
            const std::scoped_lock lock(s.pending);
            s.reset_stop = true;
        }
        s.reset_changed.notify_all();
        s.resetter.join();
    }
}
} // namespace tau::shora
