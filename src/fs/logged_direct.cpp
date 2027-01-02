#include <tau/shora/io/engine.hpp>
#include "logged_state.hpp"

namespace tau::shora
{
// The caller owns the request mutex, including on exceptional return.
template <class F>
void logged_session::state::outside(F work)
{
    if (!request_mutex)
    {
        work();
        return;
    }
    before_wait();
    request_mutex->unlock();
    try
    {
        work();
    }
    catch (...)
    {
        request_mutex->lock();
        throw;
    }
    request_mutex->lock();
}

void logged_session::enable_pipeline(std::mutex& guard, io::backend backend, void (*handoff)())
{
    auto& s = *state_;
    s.writable();
    require(!s.request_mutex && !s.pending_pages, errc::invalid, "active log pipeline");
    s.array->store_.set_io(std::make_shared<io::engine>(backend));
    s.request_mutex = &guard;
    s.handoff = handoff;
    s.folding = s.array->journal_layout().epoch != s.array->store_.sequence();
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
    // A trial only learns its final span after replay. Let the head
    // retry against it while the pack still has its member I/O ahead.
    speculative = false;
    submitted.notify_all();
}

// A short burst arriving behind cold split reads or recovery can use
// ordinary inline frames. Preflight the entire aligned append, including
// the maximum padding and all mandatory copies, before publishing any
// part of it. Keep it in one volatile group until the last frame.
bool logged_session::state::inline_append(std::size_t bytes) const
{
    if (!request_mutex)
    {
        return false;
    }
    const auto pages = bytes / page;
    const auto frames = (bytes + inline_limit - 1) / inline_limit;
    const auto slots = pages * new_slots;
    const auto segment = config.segment_bytes;
    // The oldest reference may sit behind an entire ring of random
    // writes. At the hard window use any fully funded inline space
    // instead of waiting for that particular record to retire.
    const bool backlog = heat->size() >= batch_pages;
    const bool window = backlog && reference_units + reference_cost(pages, 1) > reference_limit();
    if (!window)
    {
        // A sync behind a queued reference has to wait for both
        // placement and the following native barrier. Use the funded
        // share from the outset behind a large backlog. Exclude the
        // burst itself when deciding whether the backlog qualifies.
        const bool blocked = backlog && (flushing || (!queued.requests.empty() && pages > queued.room));
        const auto share = segment * config.segments / 32;
        const bool deep = heat->size() >= bypass_pages + 8_MiB / page;
        const auto limit = std::min<std::size_t>(share, blocked || deep ? 16_MiB : 8_MiB);
        // A clean fold has no old data to move. Wait for that single
        // checkpoint instead of turning a new stream into inline packs.
        // Filling a log group can clear pending_pages in the middle
        // of a stream. Keep the next append on the same native path.
        if ((!blocked && (referenced || !queued.requests.empty())) || (bypass_pages + pages) * page > limit
            || (!backlog && !array->pending_remaps()))
        {
            return false;
        }
    }
    // An optional burst must not consume the segment needed by
    // ordinary writes while the worker is retiring the floor.
    const auto spare = window ? 0 : (segment - page) / copy_bytes(config);
    if (ticket_pages < step_copies || segment < 2_MiB || space.free_pages < soft_reserve + pages
        || space.free_slots < slots || space.free_frames < copies + pages + spare)
    {
        return false;
    }
    const auto high = ceiling(slots, pages, false);
    const auto pairs = std::max(carry_pairs, 2 + image_pairs);
    if (!index.fits(high, high, pairs + (records.empty() ? 2 * index.orphans : 0)))
    {
        return false;
    }
    const auto& head = writer->durable();
    const auto end = records.empty() ? head.committed.end : records.back().point.end;
    // At most one boundary. Allow one framing page per request,
    // a short remainder (less than a maximum frame) and a header.
    const auto charge = (pages + frames + step_copies + 2) * page - config.alignment;
    return end <= UINT64_MAX - charge && end + charge - head.committed.end <= wl::max_group_bytes
           && copy_slots(end + charge) >= copies + pages - frames + spare;
}

// The direct queue may arrive out of order. Do not defer unrelated
// inodes or a trail of pages left behind by a jump. No scan of V.
bool logged_session::state::covering(std::uint64_t stamp) const
{
    if (!referenced || stamp >= rewrite_until || !heat->size())
    {
        return false;
    }
    const auto first = rewrite_end - std::min(rewrite_end, reorder_bytes);
    return heat->counts(rewrite_ino, first).first == heat->size();
}

// The same single append stream funds packs and direct writes. Once
// the first eligible span fills, its open, active and tail slots can
// serve any remaining partial zone, then all but one empty zone.
void logged_session::state::plan_direct(transaction& tx, std::span<const std::uint8_t> bytes)
{
    if (hold_appends)
    {
        throw append_retry("behind an older direct append");
    }
    if (folding || flushing)
    {
        throw append_retry("native log barrier in progress");
    }
    if (grouped && speculative)
    {
        // Do not make a new stream wait for a large private tree edit.
        // The installer will retry at the ordinary width before publishing.
        group_stop.request_stop();
        throw append_retry("direct append behind grouped trial");
    }
    auto at = aligned(tx.offset + page - 1);
    const auto end = aligned(tx.offset + tx.length);
    const auto pages = (end - at) / page;
    // H may be many turns short of the oldest reference. Spread the
    // window over the peak depth of this stream, leaving initial room
    // and releasing at most two units per retired frame. Count up to
    // the last reference so later inline writes cannot delay a waiter.
    const auto check_window = [&](std::size_t spans)
    {
        const auto limit = reference_limit();
        // A funded overwrite consumes its own backlog. With compact
        // spans, let it spend the window up to the normal sweep trigger.
        // Still count every hidden reference and every zone crossing.
        // A slow checkpoint can expire the installation delay. It must
        // not put the already admitted stream over its soft limit.
        const bool follows = tx.result.ino == rewrite_ino && at <= rewrite_end + reorder_bytes
                             && at + reorder_bytes >= rewrite_end && end <= tx.old_size
                             && reference_cost(pages, spans) < pages;
        const auto frames = referenced && heat->size() ? reference_tail - space.applied : 0;
        auto held = frames * limit / std::max(limit / 2, reference_depth + reference_headroom);
        if (follows)
        {
            // Leave room to cross the sweep trigger even when the
            // next frame does not land exactly on it.
            held = std::min(held, reference_headroom / 2);
        }
        if (request_mutex && reference_units + reference_cost(pages, spans) + held > limit)
        {
            throw append_retry("waiting for direct reference credits");
        }
    };
    check_window(1);
    if (space.free_pages < (end - at) / page + soft_reserve || !span_pages)
    {
        throw append_retry("no space for direct append");
    }
    if (busy)
    {
        if ((end - at) / page > queued.room)
        {
            ++space.direct_retries;
            throw append_retry("direct append outside reserved span");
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
                throw append_retry("direct append waiting for recovery remap");
            }
            if (tx.direct.size() == direct_spans)
            {
                throw append_retry("too many direct spans");
            }
            if (!tx.direct.empty())
            {
                check_window(tx.direct.size() + 1);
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
        // Each callback with a ticket owns a whole native batch. Keep
        // one successor in flight. Sixteen 1 MiB requests should
        // not accumulate sixteen 8 MiB batches. No new edit
        // can pass this provisional frame while its owner sleeps.
        await_submission([&] { return failed || landing < 2; });
        check_health();
        outside(
            [&]
            {
                if (!request_mutex && !pending_pages && array->journal_layout().epoch != array->store_.sequence())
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
        pending_pages += pages;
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
    pending_pages += queued.pages;
    queued = {};
    submitted.notify_all();
}

// V now includes the entire resolved write. A later append can submit
// while we drive our tickets. A racing barrier drains the same FIFO.
// References already visible at V can still sit in a zone batch, or in
// tickets of a callback completing them off-lock. A private read view
// copies only completed stripes, so finish both before taking one. The
// caller admits no further reference meanwhile. The live array keeps
// serving reads until then.
void logged_session::state::settle_direct()
{
    valid(request_mutex && busy);
    outside(
        [&]
        {
            array->submit_staged(UINT64_MAX, nullptr);
            while (array->progress(true))
            {
            }
        }
    );
    await_submission([&] { return failed || !landing; });
    live();
}

void logged_session::state::progress_direct()
{
    if (!request_mutex || !array->owns_tickets())
    {
        return;
    }
    ++landing;
    const auto land = [&]
    {
        --landing;
        submitted.notify_all();
    };
    try
    {
        outside(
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
        land();
        throw error(errc::io, "logged write completion failed");
    }
    land();
    // Our write is visible and our tickets have completed. Do not
    // wait for a succession of later submissions to leave V idle.
    check_health();
}
} // namespace tau::shora
