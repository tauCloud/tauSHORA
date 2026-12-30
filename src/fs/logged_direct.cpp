#include <tau/shora/io/engine.hpp>
#include "logged_state.hpp"

namespace tau::shora
{
namespace
{
// The caller owns the request mutex, including on exceptional return.
template <class F>
void outside(std::mutex* mutex, F work)
{
    if (!mutex)
    {
        work();
        return;
    }
    mutex->unlock();
    try
    {
        work();
    }
    catch (...)
    {
        mutex->lock();
        throw;
    }
    mutex->lock();
}
} // namespace

void logged_session::enable_pipeline(std::mutex& guard, io::backend backend)
{
    auto& s = *state_;
    s.writable();
    require(!s.request_mutex && !s.pending_data, errc::invalid, "active log pipeline");
    s.array->store_.set_io(std::make_shared<io::engine>(backend));
    s.request_mutex = &guard;
}

void logged_session::state::reserve_queue(std::size_t images)
{
    valid(queued.requests.empty() && span_pages >= images);
    if (span_pages > images)
    {
        const auto zone = array->report_volume_zone(config.volume, destination / base->zone_length_);
        valid(zone.wp == destination);
        queued.next = destination + images * base->sectors_;
        queued.generation = zone.generation;
        queued.room = std::min<std::uint64_t>(16_MiB / page, span_pages - images);
    }
}

// The same single append stream funds packs and direct writes. Once
// the first eligible span fills, its open, active and tail slots can
// serve any remaining partial zone, then all but one empty zone.
void logged_session::state::plan_direct(transaction& tx, std::span<const std::uint8_t> bytes)
{
    auto at = aligned(tx.offset + page - 1);
    const auto end = aligned(tx.offset + tx.length);
    if (space.free_pages < (end - at) / page + soft_reserve || !span_pages)
    {
        throw retry("no space for direct append");
    }
    if (busy)
    {
        if ((end - at) / page > queued.room)
        {
            ++space.direct_retries;
            throw retry("direct append outside reserved span");
        }
        auto& run = tx.direct.emplace_back(shora_fs::extent{at, end - at, queued.next, queued.generation});
        run.extend(bytes.subspan(at - tx.offset, end - at));
        return;
    }
    const auto first = destination / base->zone_length_;
    auto add = [&](const stripe_zone_report& zone)
    {
        const auto length = std::min(end - at, (zone.capacity - (zone.wp - zone.start)) * array->block_size());
        if (length)
        {
            // Check every span before charging the frame. The exclusive
            // lease keeps these pointers stable until submission. Skipping
            // a partial zone could strand the active slot funding the rest.
            if (array->pending_remaps() && array->remap_pending(zone.logical))
            {
                ++space.direct_retries;
                throw retry("direct append waiting for recovery remap");
            }
            if (tx.direct.size() == direct_spans)
            {
                throw retry("too many direct spans");
            }
            auto& run = tx.direct.emplace_back(shora_fs::extent{at, length, zone.wp, zone.generation});
            run.extend(bytes.subspan(at - tx.offset, length));
            at += length;
        }
    };
    add(array->report_volume_zone(config.volume, first));
    if (at < end)
    {
        auto zones = array->report_volume(config.volume);
        std::ranges::stable_sort(zones, {}, [](const auto& z) { return z.state == zone_state::empty; });
        for (const auto& z : zones)
        {
            if (z.start / z.length != first && z.state != zone_state::full)
            {
                add(z);
            }
            if (at == end)
            {
                break;
            }
        }
    }
    valid(at == end);
}

// The exclusive volume lease and the nonempty record queue prevent
// logical reset. Hold physical pins even after a later edit hides all
// of the pages. An empty zone can acquire its first band at submission.
void logged_session::state::pin_direct(record& entry, const transaction& tx)
{
    for (std::size_t i = 0; i < tx.direct.size(); ++i)
    {
        const auto zone = tx.direct[i].lba / base->zone_length_;
        const auto index = array->volumes_.at(config.volume).at(zone);
        entry.pins[i] = band_pin(array->bands_, array->snapshot(index).band);
    }
}

void logged_session::state::append_direct(const transaction& tx, std::span<const std::uint8_t> bytes)
{
    // The pending frame owns ring space but has not reached a log
    // device. From this point onward no failure is a retryable refusal.
    const auto pages = records.back().direct_pages;
    valid(space.free_pages >= pages && capacity_pages >= space.free_pages);
    if (busy)
    {
        const auto& run = tx.direct.front();
        valid(tx.direct.size() == 1 && run.lba == queued.next && queued.room >= pages);
        const auto part = bytes.subspan(run.offset - tx.offset, run.length);
        queued.requests.emplace(space.visible, byte_buffer(part.begin(), part.end()));
        queued.next += pages * base->sectors_;
        queued.room -= pages;
        queued.pages += pages;
        capacity_pages -= pages;
        space.free_pages -= pages;
        return;
    }
    submitting = request_mutex != nullptr;
    try
    {
        outside(
            request_mutex,
            [&]
            {
                if (!pending_data && array->journal_layout().epoch != array->store_.sequence())
                {
                    array->recovery_checkpoint();
                }
                for (const auto& run : tx.direct)
                {
                    const auto part = bytes.subspan(run.offset - tx.offset, run.length);
                    if (!request_mutex || span_pages <= pages || !array->batch_bytes())
                    {
                        // Let the native wrapper handle reclamation at
                        // zone boundaries before choosing another span.
                        array->write_volume(config.volume, run.lba, part, base->lease_);
                        continue;
                    }
                    const auto zone = run.lba / base->zone_length_;
                    const auto index = array->volumes_.at(config.volume).at(zone);
                    volume_request owner;
                    array->submit_write(
                        index,
                        run.lba % base->zone_length_,
                        part,
                        base->lease_,
                        nullptr,
                        default_stripe_verification,
                        false,
                        0,
                        owner,
                        false
                    );
                    // Staged requests have completed into the zone FIFO.
                    // Only the batch ticket remains, owned by this thread.
                    valid(owner.completed && owner.result);
                }
            }
        );
        submitting = false;
        submitted.notify_all();
        pin_direct(records.back(), tx);
        pending_data = true;
        disk_usage.written += pages * page;
        capacity_pages -= pages;
        space.free_pages -= pages;
        if (span_pages > pages)
        {
            destination += pages * base->sectors_;
            span_pages -= pages;
        }
        else
        {
            const auto held = capacity_pages - space.free_pages;
            reserve_data();
            valid(space.free_pages == capacity_pages && space.free_pages >= held);
            space.free_pages -= held;
        }
    }
    catch (...)
    {
        submitting = false;
        submitted.notify_all();
        failed = true;
        throw;
    }
}

// No user of the queue can add another entry once room is zero. Keep
// serving reads from the immutable bytes, even for a hidden version
// whose record still needs the native dependency for replay.
void logged_session::state::submit_queued(std::unique_lock<std::mutex>& guard)
{
    auto lba = queued.next - queued.pages * base->sectors_;
    const auto zone = lba / base->zone_length_;
    const auto report = array->report_volume_zone(config.volume, zone);
    valid(report.wp == lba && report.generation == queued.generation);
    // The old reader predates the pack. Snapshot the newly installed
    // roots before changing its tail or the native checksum graph.
    member_work(
        &guard,
        [&]
        {
            for (const auto& bytes : std::views::values(std::as_const(queued.requests)))
            {
                array->write_volume(config.volume, lba, bytes, base->lease_);
                lba += bytes.size() / array->block_size();
            }
        }
    );
    const auto index = array->volumes_.at(config.volume).at(zone);
    const auto band = array->snapshot(index).band;
    for (auto lsn : std::views::keys(queued.requests))
    {
        record_at(lsn).pins.front() = band_pin(array->bands_, band);
    }
    disk_usage.written += queued.pages * page;
    const auto held = capacity_pages - space.free_pages;
    reserve_data();
    valid(space.free_pages == capacity_pages && space.free_pages >= held);
    space.free_pages -= held;
    queued = {};
    pending_data = true;
    submitted.notify_all();
}

// V now includes the entire resolved write. A later append can submit
// while we drive our tickets. A racing barrier drains the same FIFO.
void logged_session::state::progress_direct()
{
    if (!request_mutex || !array->owns_tickets())
    {
        return;
    }
    try
    {
        outside(
            request_mutex,
            [&]
            {
                while (array->progress(true))
                {
                }
            }
        );
    }
    catch (...)
    {
        failed = true;
        throw error(errc::io, "logged write completion failed");
    }
    live();
}
} // namespace tau::shora
