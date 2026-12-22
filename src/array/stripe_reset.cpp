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
    auto ready = [&] { return s.reset_error || stats.resets_queued - stats.resets_done < below; };
    if (!ready())
    {
        ++stats.reset_waits;
        auto start = timer::now();
        s.reset_changed.wait(lock, ready);
        stats.reset_wait_ns += nanos(timer::now() - start);
    }
    if (s.reset_error)
    {
        std::rethrow_exception(s.reset_error);
    }
}

void stripe_array::drain_resets()
{
    wait_resets(1);
}

// Called under the batch's exclusive section, after durable owner publication.
// No allocation can slip between publication, the claim and queue insertion.
void stripe_array::queue_reset(std::uint32_t band)
{
    auto& s = *sync_;
    wait_resets(options_.deferred_reset_limit);
    if (!s.resetter.joinable())
    {
        s.resetter = std::thread([this] { reset_loop(); });
    }
    require(bands_.claim(band), errc::corrupt, "released native band is still owned or pinned");
    {
        const std::scoped_lock lock(s.pending);
        require_live();
        auto& stats = s.stats;
        s.resets.push_back({stats.resets_queued + 1, band, timer::now()});
        ++stats.resets_queued;
        stats.reset_peak = std::max(stats.reset_peak, stats.resets_queued - stats.resets_done);
    }
    s.reset_changed.notify_all();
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
                s.reset_changed.wait(lock, [&] { return s.reset_stop || !s.resets.empty(); });
                if (s.reset_stop)
                {
                    return;
                }
                require_live();
                job = s.resets.front();
                s.resets.pop_front();
            }
            test_point("reset.deferred", job.band);
            auto start = timer::now();
            auto& engine = s.reset_io ? *s.reset_io : store_.io();
            io::batch batch(engine);
            for (const auto& member : devices_)
            {
                batch.add(engine.queue_for(member), io::opcode::zone_reset, job.band);
            }
            batch.run();
            const auto service = nanos(timer::now() - start);
            if (options_.reset_observer)
            {
                options_.reset_observer({job.ticket, job.band, nanos(start - job.queued), service});
            }
            bands_.unpin(job.band);
            {
                const std::scoped_lock lock(s.pending);
                ++s.stats.resets_done;
                s.stats.reset_service_ns += service;
            }
            s.reset_changed.notify_all();
        }
    }
    catch (...)
    {
        // Keep this band and the remaining queue pinned. Only reassembly
        // may reconcile members after a partial or failed physical reset.
        poison();
        {
            const std::scoped_lock lock(s.pending);
            s.reset_error = std::current_exception();
            ++s.stats.resets_failed;
        }
        s.reset_changed.notify_all();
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
