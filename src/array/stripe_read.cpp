// The read path (RFC 0023 6.2, 8, S1-15): snapshots under L4 shared and the zone lock, member I/O with no
// lock held and the band pinned, parallel member reads through the io queues, the verified stripe cache,
// read-ahead and the RAID10 copy choice.
#include <tau/shora/array/stripe_array.hpp>
#include "read_plan.hpp"
#include "stripe_internal.hpp"

#include <algorithm>
#include <bit>
#include <numeric>

namespace tau::shora
{
stripe_array::read_state::read_state(stripe_array& array)
    : owner(array)
    , limit(static_cast<std::size_t>(std::min<std::uint64_t>(array.options_.stripe_cache_bytes, SIZE_MAX)))
    , streams(limit >= array.unit_ ? array.options_.readahead_streams : 0)
    , window_limit(std::min<std::uint64_t>(array.options_.readahead_window, limit / 2))
    , inflight_limit(array.options_.read_inflight_bytes)
    , member_reads(std::make_unique<std::atomic<std::uint32_t>[]>(array.store_.config().members))
    , last_end(std::make_unique<std::atomic<std::uint64_t>[]>(array.store_.config().members))
    , buffers(static_cast<std::size_t>(std::min<std::uint64_t>(inflight_limit / 4, 16_MiB)))
{
    const auto& options = array.options_;
    require(options.read_failure_window.count() > 0, errc::invalid, "expected positive read failure window");
    require(options.readahead_streams <= 1024, errc::invalid, "at most 1024 read-ahead streams");
}

bool stripe_array::read_state::charge(std::uint64_t bytes)
{
    auto used = inflight.load();
    while (bytes <= inflight_limit && used <= inflight_limit - bytes)
    {
        if (inflight.compare_exchange_weak(used, used + bytes))
        {
            return true;
        }
    }
    ++dropped;
    return false;
}

bool stripe_array::read_state::queue(std::unique_ptr<scan_refill> job)
try
{
    // Extend the current admission without waiting for a draining job.
    // A logged installer can already hold the source exclusively.
    if (!point_bytes)
    {
        job->admission.emplace(owner, operation::observe_batch{});
    }
    const std::scoped_lock lock(mutex);
    auto* it = std::ranges::find_if(issuers, [](const issuer& slot) { return !slot.job; });
    if (stopping || it == issuers.end())
    {
        return false;
    }
    // An asynchronous near run may cover a preceding mirror run.
    // Rewind this prediction until the earlier fill has published.
    if (point_bytes
        && std::ranges::any_of(
            issuers,
            [&](const issuer& slot)
            {
                const auto stripe = owner.stripe_bytes();
                return slot.job && slot.job->overlaps(job->zone, job->offset, job->stop * stripe, stripe);
            }
        ))
    {
        return false;
    }
    if (point_bytes && !logged_fills)
    {
        logged_fills = std::make_unique<io::engine>(io::backend::threads);
    }
    if (!it->thread.joinable())
    {
        it->thread = std::thread([this, it] { issue(*it); });
    }
    it->job = std::move(job);
    ++pending;
    changed.notify_all();
    return true;
}
catch (const std::system_error&)
{
    return false; // No issuer thread available.
}
catch (const error&)
{
    return false; // Admission failed. Demand still checks its own view.
}
catch (const std::bad_alloc&)
{
    return false;
}

void stripe_array::read_state::issue(issuer& slot)
{
    std::unique_lock lock(mutex);
    for (;;)
    {
        changed.wait(
            lock,
            [&] { return stopping || slot.job || (&slot == &issuers.front() && fragment_held > extra); }
        );
        if (!slot.job && !stopping)
        {
            retire_fragments(lock);
            continue;
        }
        if (!slot.job)
        {
            return;
        }
        auto& job = *slot.job;
        lock.unlock();
        try
        {
            // Ordinary admission holds the roster. Logged sessions
            // keep a fixed roster and supply a frozen checksum view.
            if (!job.admission || owner.unchanged(job.zone.logical, job.zone))
            {
                owner.read_sealed(job.zone, job.offset, {}, job.first, job.stop, job.far, job.sums, {}, &job);
            }
        }
        catch (...)
        {
            // No speculative failure substitutes for a demand result.
            ++dropped;
        }
        inflight -= job.charged;
        job.pin.reset();
        job.admission.reset();
        lock.lock();
        slot.job.reset();
        --pending;
        changed.notify_all();
    }
}

void stripe_array::read_state::join(const zone_mapping& zone, std::size_t first, std::size_t stop)
{
    if (!pending)
    {
        return;
    }
    const auto stripe = owner.stripe_bytes();
    std::unique_lock lock(mutex);
    changed.wait(
        lock,
        [&]
        {
            return std::ranges::none_of(
                issuers,
                [&](const issuer& slot) { return slot.job && slot.job->overlaps(zone, first, stop, stripe); }
            );
        }
    );
}

void stripe_array::read_state::shutdown()
{
    {
        const std::scoped_lock lock(mutex);
        stopping = true;
    }
    changed.notify_all();
    for (auto& slot : issuers)
    {
        if (slot.thread.joinable())
        {
            slot.thread.join();
        }
    }
}

bool stripe_array::read_state::lookup(
    const key& k,
    std::uint32_t crc,
    std::size_t offset,
    std::span<std::uint8_t> out,
    bool retain
)
{
    const std::scoped_lock lock(mutex);
    const auto it = index.find(k);
    if (it == index.end() || it->second->crc != crc)
    {
        return false;
    }
    auto& e = *it->second;
    std::copy_n(e.bytes.begin() + static_cast<std::ptrdiff_t>(offset), out.size(), out.begin());
    const bool consumed = !retain && offset + out.size() == e.bytes.size();
    if (e.policy == admission::fragment)
    {
        fragments.splice(fragments.begin(), fragments, it->second);
    }
    else if (e.policy == admission::demand || (e.policy == admission::scan && !consumed))
    {
        lru.splice(lru.begin(), lru, it->second);
    }
    else if (consumed && e.policy != admission::low)
    {
        held -= e.bytes.size();
        lru.erase(it->second);
        index.erase(it);
    }
    else
    {
        lru.splice(lru.end(), lru, it->second);
    }
    return true;
}

bool stripe_array::read_state::contains(const key& k, std::uint32_t crc) const
{
    const std::scoped_lock lock(mutex);
    const auto it = index.find(k);
    return it != index.end() && it->second->crc == crc;
}

void stripe_array::read_state::insert(
    const key& k,
    std::uint32_t crc,
    std::span<const std::uint8_t> bytes,
    admission policy,
    bool point,
    const scan_refill* refill
)
{
    if (bytes.size() > limit)
    {
        return;
    }
    std::list<entry> node;
    node.push_back({k, crc, byte_buffer(bytes.begin(), bytes.end()), policy, point});
    const std::scoped_lock lock(mutex);
    if (refill && refill->cancelled)
    {
        return;
    }
    const bool scan = policy == admission::fragment;
    if (scan && (extra < bytes.size() || fragment_held > extra))
    {
        return;
    }
    // Allocate the index node before unlinking anything. Retired buffers
    // leave through the local list, after releasing the cache mutex.
    const auto [it, inserted] = index.try_emplace(k, node.begin());
    if (!inserted)
    {
        if (scan && it->second->crc == crc)
        {
            return;
        }
        const bool old = it->second->policy == admission::fragment;
        (old ? fragment_held : held) -= it->second->bytes.size();
        node.splice(node.end(), old ? fragments : lru, it->second);
        it->second = node.begin();
    }
    auto& list = scan ? fragments : lru;
    auto& used = scan ? fragment_held : held;
    list.splice(list.begin(), node, node.begin());
    used += bytes.size();
    if (used > (scan ? extra : limit))
    {
        // All entries are exactly one stripe unit.
        used -= list.back().bytes.size();
        index.erase(list.back().k);
        node.splice(node.end(), list, std::prev(list.end()));
    }
}

// The first refill issuer handles a reduced window budget between
// refills. Drop at most eight index entries at once and free out of lock.
void stripe_array::read_state::retire_fragments(std::unique_lock<std::mutex>& lock)
{
    std::list<entry> retired;
    for (unsigned i = 0; i < 8 && fragment_held > extra; ++i)
    {
        fragment_held -= fragments.back().bytes.size();
        index.erase(fragments.back().k);
        retired.splice(retired.end(), fragments, std::prev(fragments.end()));
    }
    lock.unlock();
    retired.clear();
    lock.lock();
}

void stripe_array::read_state::forget(std::uint32_t zone)
{
    const std::scoped_lock lock(mutex);
    for (auto& slot : issuers)
    {
        if (slot.job && slot.job->zone.logical == zone)
        {
            slot.job->cancelled = true;
        }
    }
    // Fragment keys include the generation and band. Old entries
    // miss after a reset or remap and age out within their own budget.
    for (auto it = lru.begin(); it != lru.end();)
    {
        if (it->k.zone == zone)
        {
            held -= it->bytes.size();
            index.erase(it->k);
            it = lru.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

void stripe_array::read_state::clear()
{
    std::list<entry> retired;
    decltype(index) old;
    const std::scoped_lock lock(mutex);
    for (auto& slot : issuers)
    {
        if (slot.job)
        {
            slot.job->cancelled = true;
        }
    }
    retired.splice(retired.end(), lru);
    retired.splice(retired.end(), fragments);
    old.swap(index);
    fragment_held = 0;
    held = 0;
    scan_end = UINT64_MAX;
    std::ranges::fill(streams, stream{});
}

// A busy reader can leave several holes open at once. Measure density
// behind the leading request. Only the leading edge can issue a refill.
auto stripe_array::read_state::track_scan(std::uint64_t start, std::uint64_t end, std::uint64_t bound)
    -> std::vector<stream>::iterator
{
    const auto length = end - start;
    // Prefer an exact continuation over bridging a gap in another
    // stream. Sparse history only survives consecutive or alternating probes.
    auto s = std::ranges::find_if(
        streams,
        [&](const stream& t)
        {
            return t.step == length && t.next == start && tick - t.used < streams.size()
                   && (tick - t.used <= 1 || std::countr_one(t.recent) == std::popcount(t.recent));
        }
    );
    if (s == streams.end())
    {
        s = std::ranges::find_if(
            streams,
            [&](const stream& t)
            {
                if (t.step != length || t.next > bound || tick - t.used > 1)
                {
                    return false;
                }
                const auto gap = end > t.next ? end - t.next : t.next - end;
                return gap % length == 0 && gap / length < 32;
            }
        );
    }
    if (s == streams.end())
    {
        s = std::ranges::min_element(streams, {}, &stream::used);
        *s = {.next = end, .ahead = end, .used = ++tick, .first = start, .step = length, .recent = 1};
        return streams.end();
    }
    if (end <= s->next)
    {
        s->first = std::min(s->first, start);
        s->recent |= 1U << ((s->next - end) / length);
        s->used = ++tick;
        return streams.end();
    }
    s->recent = (s->recent << ((end - s->next) / length)) | 1U;
    // Require adjacent demands to exclude strides. A short dense
    // run starts promptly. A wider permutation needs more evidence.
    const bool dense = std::popcount(s->recent & 0xffU) >= 4 || std::popcount(s->recent) >= 12;
    s->run = dense && (s->recent & (s->recent >> 1)) ? 3 : 0;
    return s;
}

std::uint64_t stripe_array::read_state::refill_scan(
    stream& s,
    std::uint64_t bound,
    std::uint64_t stripe,
    std::uint64_t share,
    mirror_run& mirror
)
{
    // A copy can stay on one run across many refills. At the midpoint
    // the whole second span can be resident in addition to the window.
    const auto maximum = std::min<std::uint64_t>(share / 2, 256_MiB);
    const bool sustained = std::popcount(s.recent) >= 8;
    const auto cap = std::min({window_limit, maximum, inflight_limit, sustained ? maximum : 8_MiB});
    const auto chunk = cap / (2 * stripe) * stripe;
    // Late arrivals still need their cached shards behind the cursor.
    const auto reserve = std::min(share / 8, 16 * s.step);
    const auto room = std::min(cap, share - maximum - reserve);
    // Require a dense leading window before committing a second
    // batch. A fragmented file can fill the history with older reads.
    mirror.pipeline &= sustained && std::popcount(s.recent & 0xffU) >= 6 && inflight_limit / 4 >= chunk;
    if (mirror.pipeline && pending == issuers.size())
    {
        return s.ahead;
    }
    auto remaining = s.ahead - s.next;
    // Once the near span has been submitted, the entire far span
    // is already covered. Start the next pair before waiting for the
    // last near command. Count both pairs against the cache share.
    if (mirror.pipeline && s.span && s.ahead >= s.pair_end - s.span && s.ahead < s.pair_end && s.pair_end <= bound
        && remaining <= room - chunk && s.pair_end - s.next + 2 * chunk <= share - reserve)
    {
        s.ahead = s.pair_end;
    }
    else if (
        mirror.pipeline && s.ahead < s.pair_end - s.span && s.next < s.pair_end - 2 * s.span
        && remaining + 2 * chunk <= share - reserve
    )
    {
        remaining = s.ahead - (s.pair_end - 2 * s.span);
    }
    if (!chunk || s.ahead >= bound || remaining > room - chunk)
    {
        return s.ahead;
    }
    if (s.ahead >= s.pair_end)
    {
        // Start small even on a large cache. Grow only after sustained
        // demand, and never move the second span in the middle of a run.
        const auto target = s.span && sustained ? 2 * s.span : 4_MiB;
        s.span = std::min({target, maximum, (bound - s.ahead) / 2}) / stripe * stripe;
        if (bound - s.ahead <= 4_MiB)
        {
            // One last member command can cover the tail without splitting.
            s.span = 0;
        }
        s.pair_end = s.ahead + 2 * s.span;
    }
    const auto middle = s.pair_end - s.span;
    const bool near = s.ahead < middle;
    // A jump can exhaust both halves of the window. Fill both in
    // that case, keeping enough credit for the other copy.
    const auto available = mirror.pipeline ? chunk : std::min(room - remaining, inflight_limit / 2);
    auto to = s.ahead + std::min(available / chunk * chunk, bound - s.ahead);
    if (s.span)
    {
        to = std::min(to, near ? middle : s.pair_end);
        if (near && s.span <= maximum && s.span <= bound - to)
        {
            mirror.stripes = s.span / stripe;
            mirror.paired = true;
        }
    }
    return to;
}

std::pair<std::uint64_t, std::uint64_t> stripe_array::read_state::advance(
    std::uint64_t start,
    std::uint64_t end,
    std::uint64_t bound,
    std::uint64_t stripe,
    bool mirrored,
    bool join_fragments,
    mirror_run& mirror
)
{
    const std::scoped_lock lock(mutex);
    if (streams.empty())
    {
        return {};
    }
    // A shifted checksum interval can add a short read after a full
    // request. It belongs to that request, even on a late arrival.
    const auto length = end - start;
    const bool scan = mirrored && length >= 1_MiB && length <= window_limit / 4 && length % stripe == 0 && end <= bound;
    const auto last = std::exchange(scan_end, scan ? end : UINT64_MAX);
    if (last == start && length <= 64_KiB)
    {
        split_scan = true;
        return {};
    }
    // An extent boundary can split the next demand into two shorter
    // proof ranges. Leave a gap in the scan history for that request
    // instead of aging out the cursor with two independent probes.
    if (mirrored && length < max_io && length > 64_KiB
        && std::ranges::any_of(
            streams,
            [&](const stream& t) { return t.step == max_io && t.used == tick && t.run >= 3 && t.issued == start; }
        ))
    {
        return {};
    }
    if (scan && last != UINT64_MAX)
    {
        split_scan = false;
    }
    // Predict on stripe boundaries. Keep the actual end for rewind.
    // read_sealed skips the demanded shards of the first refill stripe.
    const auto issued = end;
    if (scan)
    {
        start -= start % stripe;
        end -= end % stripe;
    }
    // Concurrent requests can reach us in a different order. Track contiguous
    // runs of whole, sealed stripes. A prepend fills prior history only:
    // a reverse scan never trains a forward window.
    const bool whole = (mirrored || join_fragments) && end - start >= stripe && start % stripe == 0 && end % stripe == 0
                       && end <= bound;
    auto s = scan ? track_scan(start, end, bound)
                  : std::ranges::find_if(streams, [&](const stream& t) { return !t.step && t.next == start; });
    if (scan && s == streams.end())
    {
        return {};
    }
    auto right = streams.end();
    if (whole && !scan)
    {
        right = std::ranges::find_if(
            streams,
            [&](const stream& t)
            {
                return !t.step && t.first == end && t.next <= bound && t.next - end <= window_limit
                       && tick - t.used < streams.size();
            }
        );
    }
    if (s == streams.end())
    {
        // Adjacent file pages can each request the same checksum interval.
        // Another probe up to the current cursor makes no forward progress.
        // Allocating a stream per page divides the mirror window among them.
        if (mirrored && end - start < stripe
            && std::ranges::any_of(streams, [&](const stream& t) { return t.used == tick && t.next == end; }))
        {
            return {};
        }
        if (right != streams.end())
        {
            right->first = start;
            right->used = ++tick;
            return {};
        }
        s = std::ranges::min_element(streams, {}, &stream::used);
        *s = {.ahead = end, .first = start};
    }
    if (!whole)
    {
        s->first = UINT64_MAX;
    }
    s->issued = issued;
    // Closing the exact gap absorbs the right cursor and its lookahead.
    // This is a prediction only. A later demand still verifies its own data.
    if (right != streams.end())
    {
        s->ahead = std::max(s->ahead, right->ahead);
        s->window = std::max(s->window, right->window);
        s->run = std::max(s->run, right->run);
        end = right->next;
        *right = {};
    }
    s->next = end;
    s->used = ++tick;
    if (!scan)
    {
        ++s->run;
    }
    if (s->run < 3)
    {
        return {};
    }
    // Do not refill across an unresolved fragment. Its consumed cache
    // entries may already be gone, so prefetch would read them twice.
    if (whole)
    {
        for (const auto& t : streams)
        {
            if (t.first == UINT64_MAX || tick - t.used >= streams.size())
            {
                continue;
            }
            if (t.first < end)
            {
                // A late request can resume an older cursor after a
                // second one has already consumed shards ahead of it.
                // A separate reader farther behind keeps its refills.
                if (scan && t.step && t.next > end && t.next <= bound && t.next - end < 32 * t.step)
                {
                    return {};
                }
                continue;
            }
            if (scan)
            {
                // The second copy can reach a neighbouring stream even
                // when the forward window ends well before it.
                bound = std::min(bound, t.first);
            }
            else if (t.first - end < window_limit)
            {
                return {};
            }
        }
    }
    // Single probes can otherwise reserve space forever. For mirrors, share the
    // budget among streams that reached the threshold within one rotation of
    // the table. A returning stream still keeps its cursor. The LRU and the
    // in-flight limit bound actual usage when the set of readers changes.
    const auto active = static_cast<std::uint64_t>(std::ranges::count_if(
        streams,
        [&](const stream& t) { return mirrored ? t.run >= 3 && tick - t.used < streams.size() : t.run != 0; }
    ));
    // A jump beyond the window still benefits from combining the
    // demand with the following stripes in a single member command.
    mirror.pipeline &= active == 1 && end <= s->ahead;
    s->ahead = std::max(s->ahead, end);
    auto to = s->ahead;
    if (scan)
    {
        to = refill_scan(*s, bound, stripe, limit / active, mirror);
    }
    else
    {
        const auto cap = std::min<std::uint64_t>(window_limit, limit / (2 * active));
        s->window = std::min(s->window ? s->window * 2 : 2 * stripe, cap);
        // Refill mirrors and joined RAID6 runs on the half-window boundary.
        const auto remaining = s->ahead - end;
        if (mirrored || whole ? remaining > s->window / 2 : remaining >= s->window / 2)
        {
            return {};
        }
        // Include the absorbed gap in the original checksum snapshot bound.
        const auto room = window_limit - (end - s->issued);
        to = std::min(end + std::min(room, s->window), bound);
    }
    if (to <= s->ahead)
    {
        return {};
    }
    const auto bytes = to - s->ahead;
    // A hole just closed. A small speculative read beyond the joined
    // interval would cost an extra command per member. Wait for a refill
    // at least as large as this demand before crossing that gap.
    if (join_fragments && s->issued < end && bytes < s->issued - start)
    {
        return {};
    }
    if (!charge(bytes))
    {
        return {};
    }
    if (mirrored && !scan)
    {
        // Each active mirror stream gets two equal spans. Leave room in the
        // stripe cache for normal lookahead, partial reads and changing readers.
        mirror.stripes = std::min<std::uint64_t>(limit / (4 * active), 256_MiB) / stripe;
    }
    return {std::exchange(s->ahead, to), to};
}

void stripe_array::read_state::rewind(std::uint64_t next, std::uint64_t from, std::uint64_t to)
{
    const std::scoped_lock lock(mutex);
    for (auto& s : streams)
    {
        if (s.issued == next && s.ahead == to)
        {
            s.ahead = from;
        }
    }
}

stripe_read_stats stripe_array::read_state::stats() const
{
    stripe_read_stats out{
        .member_reads = member_requests,
        .cache_hits = hits,
        .prefetched = prefetched,
        .prefetch_dropped = dropped,
        .degraded = degraded,
        .retries = retries,
        .member_read_bytes = member_bytes,
        .inflight_bytes = inflight,
        .scan_refills = refills,
        .overlapping_refills = overlapping,
    };
    const std::scoped_lock lock(mutex);
    out.cached_bytes = held + fragment_held;
    out.fragment_windows = fragment_windows;
    out.guarded_reads = guarded;
    out.fragment_peak_bytes = fragment_peak_bytes;
    return out;
}

stripe_read_stats stripe_array::read_stats() const
{
    auto out = reads_ ? reads_->stats() : stripe_read_stats{};
    auto& q = sync_->repairs;
    const std::scoped_lock lock(q.mutex);
    out.repair_depth = static_cast<std::uint32_t>(q.size);
    out.repair_kib_per_second = options_.read_repair_kib_per_second;
    for (std::size_t i = 0; i < q.slots.size(); ++i)
    {
        out.repairs[i] = q.slots[i].stats;
        out.repairs[i].failing = q.failing & (1U << i);
    }
    return out;
}

std::uint32_t stripe_array::read_copy(
    const zone_mapping& zone,
    std::size_t stripe,
    std::uint32_t shard,
    const stripe_read_batch* batch,
    bool nearby
) const
{
    const auto primary = physical_slot(stripe, shard);
    const auto replica = primary + store_.config().data_members();
    const auto usable = [&](std::uint32_t m) { return devices_[m] && !pending_target(zone.logical, m); };
    if (!usable(primary) || !usable(replica))
    {
        return usable(primary) ? primary : replica;
    }
    const std::uint32_t loads[2] = {reads_->member_reads[primary], reads_->member_reads[replica]};
    if (loads[0] != loads[1])
    {
        return loads[0] < loads[1] ? primary : replica;
    }
    const auto at = checked_add(
        checked_mul(zone.band, checked_mul(geometry_.zone_blocks, geometry_.block_size)),
        checked_mul(stripe, unit_)
    );
    // Zero means no read has been issued to this member yet. A head
    // position is a placement hint, never a source of bytes or identity.
    if (nearby && !loads[0])
    {
        const auto first = reads_->last_end[primary].load();
        const auto second = reads_->last_end[replica].load();
        // Refresh a stale head after a moving hot set leaves one mirror
        // behind. Preserve exact continuity even on a long run.
        constexpr unsigned refresh = 32;
        if (first != at && second != at)
        {
            if (reads_->mirror_runs[primary].load(std::memory_order_relaxed) >= refresh)
            {
                return replica;
            }
            if (reads_->mirror_runs[replica].load(std::memory_order_relaxed) >= refresh)
            {
                return primary;
            }
        }
        const auto gap = [at](std::uint64_t pos) { return at < pos ? pos - at : at - pos; };
        if (first && second && gap(first) != gap(second))
        {
            return gap(first) < gap(second) ? primary : replica;
        }
    }
    if (reads_->last_end[primary] != at && reads_->last_end[replica] == at)
    {
        return replica;
    }
    // The owner prepares all callbacks before dispatch. Pending work in
    // this batch is invisible in member_reads. Use it only to break a tie
    // after the live-load and sequential-head preferences have been honored.
    if (batch && reads_->last_end[primary] != at && reads_->last_end[replica] != at
        && devices_[primary]->concurrent_reads() && devices_[replica]->concurrent_reads()
        && batch->planned.at(primary) != batch->planned.at(replica))
    {
        return batch->planned[primary] < batch->planned[replica] ? primary : replica;
    }
    return reads_->last_end[primary] == at || stripe % 2 == 0 ? primary : replica;
}

void stripe_array::read_segment(
    std::uint32_t index,
    std::uint64_t start,
    std::span<std::uint8_t> out,
    bool held,
    read_plan* plan
) const
{
    // After this many redone attempts, one keeps L4 shared across its I/O (as before S1-15), so a zone reset
    // or remapped again and again cannot starve a read.
    constexpr unsigned retry_bound = 8;
    const auto stripe_size = stripe_bytes();
    const auto members = store_.config().members;
    const auto base = checked_mul(std::uint64_t{index}, checked_mul(zone_blocks(), geometry_.block_size));
    // Read-ahead is decided once per zone read and charged to read_inflight_bytes until it is done.
    std::uint64_t from = 0;
    std::uint64_t to = 0;

    class uncharge
    {
    public:
        explicit uncharge(read_state& reads)
            : reads_(reads)
        {
        }

        uncharge(const uncharge&) = delete;
        uncharge& operator=(const uncharge&) = delete;
        uncharge(uncharge&&) = delete;
        uncharge& operator=(uncharge&&) = delete;

        ~uncharge()
        {
            reads_.inflight -= charged;
        }

        std::uint64_t charged = 0;

    private:
        read_state& reads_;
    } release(*reads_);

    for (unsigned attempt = 0;; ++attempt)
    {
        read_view seen;
        band_pin pin;
        std::vector<std::uint32_t> sums;
        std::uint64_t end = start;
        std::size_t ahead = 0;
        std::size_t ahead_end = 0;
        std::size_t mirror_start = 0;
        std::unique_ptr<scan_refill> refill;
        read_state::mirror_run mirror;
        std::shared_lock state(sync_->state, std::defer_lock);
        if (!held)
        {
            state.lock();
        }
        {
            // The snapshot (6.2): the zone's installed fields and RAM bytes, with its band pinned, under the
            // zone's lock, and the CRCs of every stripe to read, all under L4 shared. The member I/O then runs
            // with no lock. The CRC lookups of the read-ahead stripes may load cold checksum pages under L4
            // shared (R4), like the demand stripes'.
            require_live();
            seen = view(index, start, out.size(), &pin);
            const auto sealed = checked_mul(stripe_count(seen.zone), stripe_size);
            end = std::min({start + out.size(), seen.valid, std::max(sealed, start)});
            const auto lo = start / stripe_size;
            const auto hi = end > start ? (end - 1) / stripe_size + 1 : lo;
            auto snapshot = [&](auto& target, std::size_t first, std::size_t last)
            {
                target.reserve(target.size() + (last - first) * members);
                for (auto s = first; s < last; ++s)
                {
                    const auto stripe = stripe_checksums(seen.zone, s, plan ? &plan->stripes : nullptr);
                    target.insert(target.end(), stripe.begin(), stripe.end());
                }
            };
            snapshot(sums, lo, hi);
            // Validating a warm log point must not start a second
            // member batch under the guard. Keep training on misses
            // and on stream prefetches, even for short scan requests.
            bool point = false;
            if (out.size() <= reads_->point_bytes && start < sealed)
            {
                const auto shard = static_cast<std::uint32_t>(start % stripe_size / unit_);
                const std::scoped_lock lock(reads_->mutex);
                const auto it =
                    reads_->index.find({index, seen.zone.band, shard, seen.zone.generation, start / stripe_size});
                point = it != reads_->index.end() && it->second->point;
            }
            if (attempt == 0 && !point)
            {
                const auto layout = store_.config().layout;
                if (!held && layout == raid_layout::raid10 && out.size() == max_io && !maintenance_ && !rebuild_)
                {
                    const auto kind = reads_->point_bytes ? io::backend::threads : reads_->owner.store_.io().kind();
                    mirror.pipeline =
                        (kind == io::backend::threads || kind == io::backend::automatic || kind == io::backend::uring)
                        && std::ranges::all_of(
                            devices_,
                            [&](const auto& d)
                            {
                                return d && d->concurrent_reads()
                                       && (kind == io::backend::threads || d->independent_member_io());
                            }
                        );
                }
                const bool join = layout == raid_layout::stripe
                                  || (options_.join_raid6_reads && format_version_ == native_format_version_v9
                                      && layout == raid_layout::raid6);
                if (plan && plan->ahead && plan->ahead->next == base + start + out.size()
                    && plan->ahead->to <= base + sealed)
                {
                    const auto saved = *plan->ahead;
                    plan->ahead.reset();
                    if (reads_->charge(saved.to - saved.from))
                    {
                        from = saved.from;
                        to = saved.to;
                        mirror = {saved.stripes, saved.paired, false};
                    }
                }
                else
                {
                    std::tie(from, to) = reads_->advance(
                        base + start,
                        base + start + out.size(),
                        base + sealed,
                        stripe_size,
                        layout == raid_layout::raid10,
                        join,
                        mirror
                    );
                }
                release.charged = to - from;
                if (to != from)
                {
                    ahead = static_cast<std::size_t>((from - base) / stripe_size);
                    ahead_end = static_cast<std::size_t>((to - base + stripe_size - 1) / stripe_size);
                }
            }
            // Feed both heads consecutive runs over many refills. While one
            // reads the first span, its mirror reads the following span into
            // cache. Never fetch across the sealed boundary or a zone change.
            const auto span = std::min(mirror.stripes, sealed / stripe_size / 2);
            std::size_t extra = 0;
            if (span && ahead_end > ahead && ahead_end - ahead <= span)
            {
                const auto position = mirror.paired ? 0 : ahead % (2 * span);
                const auto near = position < span ? ahead : ahead + 2 * span - position;
                const auto far = near + span;
                const auto left = mirror.paired ? span : span - near % span;
                const auto count = near < ahead_end && far < sealed / stripe_size
                                       ? std::min({ahead_end - near, left, sealed / stripe_size - far})
                                       : 0;
                if (count * unit_ >= 1_MiB)
                {
                    const auto bytes = count * stripe_size;
                    if (reads_->charge(bytes))
                    {
                        release.charged += bytes;
                        mirror_start = far;
                        extra = count;
                    }
                }
            }
            // Only the demand snapshot above is mandatory. In particular
            // a cold checksum page for a later stripe can itself fail.
            if (ahead_end)
            {
                const auto discard = [&]
                {
                    refill.reset();
                    sums.resize((hi - lo) * members);
                    reads_->rewind(base + start + out.size(), from, to);
                    ahead = ahead_end = mirror_start = 0;
                    ++reads_->dropped;
                };
                try
                {
                    if (plan || (mirror.pipeline && mirror.paired && extra == ahead_end - ahead))
                    {
                        refill = std::make_unique<scan_refill>();
                        refill->zone = seen.zone;
                        refill->pin = band_pin(reads_->owner.bands_, seen.zone.band);
                        refill->offset = std::max(end, ahead * stripe_size);
                        refill->first = ahead;
                        refill->stop = ahead_end;
                        refill->far = mirror_start;
                        refill->charged = release.charged;
                        snapshot(refill->sums, ahead, ahead_end);
                        snapshot(refill->sums, mirror_start, mirror_start + extra);
                    }
                    else
                    {
                        snapshot(sums, hi, std::max(hi, ahead_end));
                        snapshot(sums, mirror_start, mirror_start + extra);
                    }
                }
                catch (const page_probe::miss&)
                {
                    plan->ahead = {base + start + out.size(), from, to, mirror.stripes, mirror.paired};
                    throw;
                }
                catch (const error&)
                {
                    discard();
                }
                catch (const std::bad_alloc&)
                {
                    discard();
                }
            }
        }
        if (state.owns_lock() && attempt < retry_bound)
        {
            state.unlock();
        }
        test_point("read.issued", index);
        if (refill)
        {
            if (reads_->queue(std::move(refill)))
            {
                release.charged = 0;
            }
            else
            {
                reads_->rewind(base + start + out.size(), from, to);
                ++reads_->dropped;
            }
            ahead = ahead_end = mirror_start = 0;
        }
        std::ranges::fill(out, std::uint8_t{0});
        // Completed bytes beyond the installed stripes come from RAM (8), copied in the snapshot.
        if (!seen.bytes.empty())
        {
            std::ranges::copy(seen.bytes, out.begin() + static_cast<std::ptrdiff_t>(seen.from - start));
        }
        if (plan)
        {
            plan->probe(seen.zone, start, out.first(end - start), std::move(sums));
            return;
        }
        bool done = false;
        try
        {
            if (end > start || ahead < ahead_end)
            {
                if (store_.config().layout == raid_layout::raid10 && end > start)
                {
                    reads_->join(seen.zone, start, end);
                }
                read_sealed(seen.zone, start, out.first(end - start), ahead, ahead_end, mirror_start, sums);
            }
            done = unchanged(index, seen.zone);
        }
        catch (const error&)
        {
            if (unchanged(index, seen.zone))
            {
                reads_->rewind(base + start + out.size(), from, to);
                throw;
            }
        }
        if (done)
        {
            return;
        }
        // A reset or a band change raced the read: redo it against the new state, without read-ahead, which
        // the stream reads again next time.
        if (ahead < ahead_end)
        {
            reads_->rewind(base + start + out.size(), from, to);
        }
        ++reads_->retries;
    }
}

void stripe_array::enable_logged_reads(std::size_t point_bytes)
{
    options_.retain_single_shards = true;
    reads_->point_bytes = point_bytes;
}

// Claim all cold keys under one lock. A hint can lead one fill and
// follow another. Release its own slots before waiting on any other.
struct stripe_array::read_state::fill
{
    using waiters = std::vector<std::pair<flight*, std::uint64_t>>;
    read_state& reads;
    std::vector<flight*> slots;
    std::size_t charged = 0;

    fill(read_state& state, std::size_t count)
        : reads(state)
    {
        slots.reserve(count);
    }

    fill(const fill&) = delete;
    fill& operator=(const fill&) = delete;
    fill(fill&&) = delete;
    fill& operator=(fill&&) = delete;

    ~fill()
    {
        reads.inflight -= charged;
        for (auto* slot : slots)
        {
            ++slot->sequence;
            slot->sequence.notify_all();
        }
    }

    // Both vectors have room for every shard before we take the lock.
    bool claim(const key& k, waiters& followers, std::size_t bytes, std::size_t& requested)
    {
        if (reads.index.contains(k))
        {
            return true;
        }
        flight* vacant = nullptr;
        for (auto& slot : reads.warming)
        {
            const auto token = slot.sequence.load();
            if (!(token & 1))
            {
                vacant = &slot;
            }
            else if (slot.k == k)
            {
                followers.emplace_back(&slot, token);
                return true;
            }
        }
        if (!vacant)
        {
            ++reads.dropped;
            return false;
        }
        vacant->k = k;
        ++vacant->sequence;
        slots.push_back(vacant);
        requested = bytes;
        return true;
    }
};

std::function<void()> stripe_array::prepare_shard_hint(
    const std::string& id,
    std::uint64_t generation,
    std::uint64_t lba,
    std::size_t bytes,
    const stripe_array* logged_view,
    page_probe* probe
) const
{
    const auto& source = logged_view ? *logged_view : *this;
    const std::shared_lock state(source.sync_->state);
    source.require_live();
    const auto kind = logged_view ? io::backend::threads : const_cast<checkpoint_store&>(store_).io().kind();
    // Threads serialize a non-concurrent adapter on its own queue.
    // Automatic queues need independent members to avoid inline fallback.
    if (reads_->limit < unit_ || reads_->inflight_limit < unit_ || maintenance_ || rebuild_
        || (kind != io::backend::threads && kind != io::backend::automatic && kind != io::backend::uring)
        || !std::ranges::all_of(
            devices_,
            [&](const auto& d) { return d && (kind == io::backend::threads || d->independent_member_io()); }
        ))
    {
        return {};
    }
    const auto logical = lba / zone_blocks();
    const auto start = checked_mul(lba % zone_blocks(), geometry_.block_size);
    const auto zone = source.snapshot(source.volume(id).at(logical));
    const auto sealed = checked_mul(stripe_count(zone), stripe_bytes());
    if (generation != zone.generation || !bytes || start >= sealed || bytes > sealed - start)
    {
        return {};
    }
    const auto first = start - start % unit_;
    const auto end = start + bytes;
    const auto count = (end - first - 1) / unit_ + 1;
    if (count > reads_->warming.size() || count > reads_->limit / unit_ || count > reads_->inflight_limit / unit_)
    {
        return {};
    }
    const auto key_at =
        [first, unit = unit_, width = stripe_bytes(), zone_id = zone.logical, band = zone.band, generation](
            std::size_t i
        )
    {
        const auto at = first + i * unit;
        return read_state::key{zone_id, band, static_cast<std::uint32_t>(at % width / unit), generation, at / width};
    };
    bool cached = true;
    {
        // A candidate hit need not release the guard. Demand still checks
        // every shard against the current CRC.
        const std::scoped_lock lock(reads_->mutex);
        for (std::size_t i = 0; i < count; ++i)
        {
            const auto it = reads_->index.find(key_at(i));
            if (it == reads_->index.end())
            {
                cached = false;
            }
            else if (logged_view)
            {
                it->second->point = true;
            }
        }
        if (cached && !probe)
        {
            return {};
        }
        if (!cached && logged_view && !reads_->logged_fills)
        {
            reads_->logged_fills = std::make_unique<io::engine>(io::backend::threads);
        }
    }

    // A logged reader can disappear at the next guard handoff, and
    // the following checkpoint can reuse its checksum pages. Freeze
    // the checksums here and pin the band in the session allocator.
    // The bound roster and member queues live until callbacks retire.
    struct frozen_shards
    {
        band_pin pin;
        zone_mapping zone;
        std::vector<std::uint32_t> sums;
    };

    const auto collect =
        [first = key_at(0).stripe,
         stop = key_at(count - 1).stripe + 1](const stripe_array& from, const zone_mapping& where, page_probe* path)
    {
        std::vector<std::uint32_t> sums;
        for (auto s = first; s < stop; ++s)
        {
            const auto stripe = from.stripe_checksums(where, s, path);
            sums.insert(sums.end(), stripe.begin(), stripe.end());
        }
        return sums;
    };
    std::shared_ptr<frozen_shards> frozen;
    if (logged_view)
    {
        // A cached data shard can outlive its checksum leaf. Finish
        // the resident probe before pinning a band for actual data I/O.
        auto sums = collect(source, zone, probe);
        if (cached)
        {
            return {};
        }
        frozen =
            std::make_shared<frozen_shards>(band_pin(bands_, zone.band), band_view(zone, zone.band), std::move(sums));
    }
    return [this,
            id,
            logical,
            first,
            start,
            end,
            count,
            key_at,
            collect,
            epoch = source.store_.membership_epoch(),
            frozen = std::move(frozen)]() mutable
    {
        auto saved = std::move(frozen);
        try
        {
            read_state::fill::waiters followers;
            followers.reserve(count);
            const auto key = key_at(0);
            const auto stop = key_at(count - 1).stripe + 1;
            zone_mapping where;
            where.logical = key.zone;
            where.generation = key.generation;
            where.band = key.band;
            reads_->join(where, start, end);
            {
                read_state::fill budget(*reads_, count);
                std::vector<std::size_t> hint(count);
                {
                    const std::scoped_lock lock(reads_->mutex);
                    for (std::size_t i = 0; i < count; ++i)
                    {
                        const auto at = first + i * unit_;
                        const auto covered = std::min(end, at + unit_) - std::max(start, at);
                        if (!budget.claim(key_at(i), followers, covered, hint[i]))
                        {
                            return;
                        }
                    }
                }
                if (!budget.slots.empty())
                {
                    // Admit here, never in the owner. A delayed or discarded
                    // hint must not prevent a job from draining the array.
                    // A frozen logged hint needs neither admission nor a live tree.
                    std::optional<operation> op;
                    band_pin pin;
                    read_view seen;
                    std::vector<std::uint32_t> sums;
                    if (!saved)
                    {
                        op.emplace(*this);
                        const std::shared_lock lock(sync_->state);
                        require_live();
                        const auto& extents = volume(id);
                        if (maintenance_ || rebuild_ || epoch != store_.membership_epoch() || logical >= extents.size()
                            || extents[logical] != key.zone)
                        {
                            return;
                        }
                        seen = view(key.zone, 0, 0, &pin);
                        if (seen.zone.generation != key.generation || seen.zone.band != key.band
                            || stop > stripe_count(seen.zone))
                        {
                            return;
                        }
                        sums = collect(*this, seen.zone, nullptr);
                    }
                    const auto charge = budget.slots.size() * unit_;
                    if (!reads_->charge(charge))
                    {
                        return;
                    }
                    budget.charged = charge;
                    test_point("read.issued", key.zone);
                    read_sealed(
                        saved ? saved->zone : seen.zone,
                        first,
                        {},
                        key.stripe,
                        stop,
                        0,
                        saved ? saved->sums : sums,
                        hint
                    );
                }
            }
            // No operation, pin, owned slot or lock survives to this point.
            // A reset, failed fill or eviction simply leaves demand to retry.
            saved.reset();
            if (!followers.empty())
            {
                test_point("read.join", key.zone);
                for (const auto& [slot, token] : followers)
                {
                    slot->sequence.wait(token);
                }
            }
        }
        catch (const error&)
        {
            // Demand retries with the current mapping and normal recovery.
            return;
        }
        catch (const std::bad_alloc&)
        {
            return;
        }
    };
}

void stripe_array::read_sealed(
    const zone_mapping& zone,
    std::uint64_t offset,
    std::span<std::uint8_t> out,
    std::size_t ahead,
    std::size_t ahead_end,
    std::size_t mirror_start,
    std::span<const std::uint32_t> sums,
    std::span<const std::size_t> hint,
    const scan_refill* refill,
    bool fill
) const
{
    const auto& config = store_.config();
    const auto members = config.members;
    const auto k = config.data_members();
    const auto stripe_size = stripe_bytes();
    const auto end = offset + out.size();
    const auto lo = static_cast<std::size_t>(offset / stripe_size);
    const auto hi = out.empty() ? lo : static_cast<std::size_t>((end - 1) / stripe_size + 1);
    const auto band = checked_mul(zone.band, checked_mul(geometry_.zone_blocks, geometry_.block_size));
    auto& reads = *reads_;
    const bool caching = reads.limit >= unit_;
    // A page can require a full checksum interval, including several
    // complete shards on arrays with small units.
    const bool retain = fill || (options_.retain_single_shards && (out.size() <= 64_KiB || out.size() == unit_));
    // The first shard of a full request can also be the checksum
    // interval at the end of its predecessor. Either can arrive first.
    // Without such suffixes a retained edge would only displace refills.
    // A request clipped at the sealed end can also arrive before
    // a refill from the preceding request covers that last fragment.
    const bool mirrored = options_.retain_single_shards && config.layout == raid_layout::raid10;
    const bool scan = mirrored && !out.empty() && (out.size() == max_io || end == stripe_count(zone) * stripe_size);
    const auto shared = [&](std::size_t at) { return scan && (out.size() < max_io || (!at && reads.split_scan)); };
    // An extent split can leave a multi-shard suffix. Keep its last
    // prefetched shard for the next checksum interval. Admit a new
    // one only at a zone start, where read-ahead cannot reach it.
    const bool fragment = mirrored && out.size() > 64_KiB && out.size() < max_io && reads.split_scan;
    const auto piece = std::max<std::size_t>(1, member_transfer / unit_);

    // The shards to read: their demanded part [within, within + length) goes to out at `at`.
    struct want
    {
        std::size_t stripe = 0;
        std::uint32_t shard = 0, member = 0, crc = 0;
        std::size_t within = 0, length = 0, at = 0;
        bool verified = false;
    };

    std::vector<want> wants;
    std::vector<std::uint32_t> failed(hi - lo);
    errc failure = errc::corrupt;
    const auto stop_stripe = std::max(hi, ahead_end);
    const auto extra = sums.size() / members - (stop_stripe - lo);

    struct mirror_choice
    {
        std::uint32_t demand = UINT32_MAX;
        bool split = false;
    };

    std::vector<mirror_choice> chosen(config.layout == raid_layout::raid10 ? k : 0);
    const bool nearby =
        !chosen.empty() && options_.nearby_mirror_reads
        && (!hint.empty() || (ahead == ahead_end && !out.empty() && offset / unit_ == (end - 1) / unit_));
    std::uint64_t demand = 0;
    for (auto slot = lo; slot < stop_stripe + extra; ++slot)
    {
        const bool remote = slot >= stop_stripe;
        const auto s = remote ? mirror_start + (slot - stop_stripe) : slot;
        for (std::uint32_t d = 0; d < k; ++d)
        {
            const auto logical = s * stripe_size + std::uint64_t{d} * unit_;
            if (!hint.empty()
                && (logical < offset || (logical - offset) / unit_ >= hint.size() || !hint[(logical - offset) / unit_]))
            {
                continue;
            }
            const auto begin = std::max(offset, logical);
            const auto stop = std::min(end, logical + unit_);
            const bool demanded = begin < stop;
            // Read-ahead covers whole stripes from the one holding its start; shards before the demand's end
            // were read already (a consumed read-ahead shard is gone from the cache).
            if (!remote && !demanded && (s < ahead || s >= ahead_end || logical < end))
            {
                continue;
            }
            auto m = physical_slot(s, d);
            if (config.layout == raid_layout::raid10)
            {
                auto& copy = chosen[d];
                if (copy.demand == UINT32_MAX)
                {
                    copy.demand = read_copy(zone, s, d, nullptr, nearby);
                    copy.split = refill
                                 || (extra && devices_[m] && devices_[m + k] && !pending_target(zone.logical, m)
                                     && !pending_target(zone.logical, m + k) && !reads.member_reads[m]
                                     && !reads.member_reads[m + k]);
                }
                if (remote && !copy.split)
                {
                    continue;
                }
                m = remote ? m + k : (copy.split && !demanded ? m : copy.demand);
            }
            if (!devices_[m] || pending_target(zone.logical, m))
            {
                if (demanded)
                {
                    failed[s - lo] |= 1U << members; // absent or rebuilding, not a media finding
                    failure = errc::unavailable;
                }
                continue;
            }
            const auto crc = sums[(slot - lo) * members + m];
            const read_state::key key{zone.logical, zone.band, d, zone.generation, s};
            if (!demanded)
            {
                if (caching && reads.contains(key, crc))
                {
                    continue;
                }
                wants.push_back({s, d, m, crc, 0, 0, 0});
                continue;
            }
            const auto part = out.subspan(begin - offset, stop - begin);
            const bool keep = retain || shared(begin - offset) || (fragment && stop == end);
            if (caching && reads.lookup(key, crc, begin - logical, part, keep))
            {
                ++reads.hits;
                continue;
            }
            wants.push_back({s, d, m, crc, begin - logical, part.size(), begin - offset});
            demand += unit_;
        }
    }
    if (wants.empty() && std::ranges::all_of(failed, [](auto mask) { return !mask; }))
    {
        return;
    }
    // Member runs: each member's shards of consecutive stripes, contiguous on the member, in pieces of at most
    // member_transfer, issued together in ascending member order.
    std::vector<std::size_t> order(wants.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::ranges::stable_sort(order, {}, [&](std::size_t i) { return wants[i].member; });

    struct run
    {
        std::size_t first = 0, count = 0;
        io::buffer bytes;
    };

    std::vector<run> runs;
    for (std::size_t i = 0; i < order.size(); ++i)
    {
        const auto& w = wants[order[i]];
        if (!runs.empty())
        {
            const auto& last = wants[order[runs.back().first + runs.back().count - 1]];
            if (last.member == w.member && last.stripe + 1 == w.stripe && runs.back().count < piece)
            {
                ++runs.back().count;
                continue;
            }
        }
        runs.push_back({i, 1, {}});
    }
    // Reads change nothing the store guards; its engine is shared by every queue user.
    auto& engine = (fill || !hint.empty() || refill) && reads.logged_fills ? *reads.logged_fills
                                                                           : const_cast<checkpoint_store&>(store_).io();
    io::batch batch(engine);
    for (auto& r : runs)
    {
        const auto& w = wants[order[r.first]];
        r.bytes = reads.buffers.acquire(r.count * unit_);
        const auto at = band + w.stripe * unit_;
        batch.add_read(engine.queue_for(devices_[w.member]), at, r.bytes.span());
        reads.last_end[w.member] = at + r.count * unit_;
        if (nearby)
        {
            const auto peer = w.member < k ? w.member + k : w.member - k;
            reads.mirror_runs[w.member].fetch_add(1, std::memory_order_relaxed);
            reads.mirror_runs[peer].store(0, std::memory_order_relaxed);
        }
    }
    for (const auto& r : runs)
    {
        ++reads.member_reads[wants[order[r.first]].member];
    }
    reads.member_requests += runs.size();
    reads.member_bytes += wants.size() * unit_;
    // Logged demand reserved its largest batch before issue.
    if (fill)
    {
        demand = 0;
    }
    reads.inflight += demand;
    if (refill && !runs.empty())
    {
        ++reads.refills;
        if (reads.running.fetch_add(1))
        {
            ++reads.overlapping;
        }
    }
    const auto settle = [&]() noexcept
    {
        if (refill && !runs.empty())
        {
            --reads.running;
        }
        for (const auto& r : runs)
        {
            --reads.member_reads[wants[order[r.first]].member];
        }
        reads.inflight -= demand;
    };
    try
    {
        batch.run_each();
    }
    catch (...)
    {
        settle();
        throw;
    }
    settle();
    // Each shard read and verified, or the stripe it belongs to fails.
    const auto shard_of = [&](const run& r, std::size_t j) { return r.bytes.span().subspan(j * unit_, unit_); };
    // The completed run buffers stay private and immutable until the
    // second pass has retained the good shards of each failed stripe.
    for (std::size_t i = 0; i < runs.size(); ++i)
    {
        for (std::size_t j = 0; j < runs[i].count; ++j)
        {
            auto& w = wants[order[runs[i].first + j]];
            w.verified = batch.result(i) && crc32c(shard_of(runs[i], j)) == w.crc;
            // One failed multi-stripe I/O is one observation. The individual
            // retries below can establish further independent failures.
            const bool finding = batch.result(i) || j == 0;
            if (w.length != 0 && !w.verified)
            {
                failed[w.stripe - lo] |= 1U << (finding ? w.member : members);
                failure = batch.result(i) ? errc::corrupt : batch.result(i).code();
            }
            else if (!refill && !scan && !w.verified && finding)
            {
                // A speculative miss has no caller to retry it. Qualification
                // at the worker still requires a verified reconstruction.
                read_damage(zone, w.stripe, 1U << w.member, !config.parity());
            }
        }
    }
    // Shards of the stripes to decode that were read and verified: read_stripe does not read them again.
    std::vector<std::vector<byte_buffer>> have(hi - lo);
    for (auto& r : runs)
    {
        for (std::size_t j = 0; j < r.count; ++j)
        {
            const auto& w = wants[order[r.first + j]];
            if (!w.verified)
            {
                continue;
            }
            const auto shard = shard_of(r, j);
            const auto crc = w.crc;
            if (w.stripe < hi && failed[w.stripe - lo])
            {
                auto& kept = have[w.stripe - lo];
                kept.resize(members);
                kept[w.member].assign(shard.begin(), shard.end());
            }
            std::copy_n(
                shard.begin() + static_cast<std::ptrdiff_t>(w.within),
                w.length,
                out.begin() + static_cast<std::ptrdiff_t>(w.at)
            );
            // Partial shards and read-ahead are kept: a later read needs the rest (verified, so any read with
            // this snapshot's generation, band and CRC may use them).
            const bool edge = fragment && !offset && w.at + w.length == out.size();
            if (caching && (w.length < unit_ || retain || shared(w.at) || edge))
            {
                // Keep short hinted reads on the ordinary partial-demand
                // LRU. A one-use prefetch could evict the shard when the
                // last page overtakes an earlier reader of that same shard.
                using admission = read_state::admission;
                auto policy = w.length == unit_ ? admission::low : admission::demand;
                const auto at = w.stripe * stripe_size + w.shard * std::uint64_t{unit_};
                if (w.length == 0 && (hint.empty() || hint[(at - offset) / unit_] == unit_))
                {
                    // A 4 KiB demand can verify a whole 64 KiB interval.
                    // Let the next page reuse it without promoting the
                    // first demand's hit on its own speculative read.
                    policy = !hint.empty() && options_.retain_read_hints ? admission::low : admission::once;
                }
                if (refill || (scan && (!w.length || shared(w.at))))
                {
                    policy = admission::scan;
                }
                reads.insert(
                    {zone.logical, zone.band, w.shard, zone.generation, w.stripe},
                    crc,
                    shard,
                    policy,
                    fill || (!hint.empty() && reads.logged_fills),
                    refill
                );
                reads.prefetched += w.length == 0 ? 1 : 0;
            }
        }
        reads.buffers.release(std::move(r.bytes));
    }
    // A shard that failed its CRC or could not be read: decode its stripe from the other members (5.5).
    for (auto s = lo; s < hi; ++s)
    {
        if (!failed[s - lo])
        {
            continue;
        }
        auto mask = failed[s - lo] & ((1U << members) - 1);
        if (config.layout == raid_layout::stripe)
        {
            read_damage(zone, s, mask, true);
            throw error(failure, "native RAID0 read found a missing or corrupt shard");
        }
        ++reads.degraded;
        // The retry can uncover a second erasure, including parity. Keep
        // the first failure even if that particular retry succeeds.
        stripe_probe probe;
        auto record = [&](bool lost)
        {
            for (auto m : probe.missing)
            {
                if (devices_[m] && !pending_target(zone.logical, m))
                {
                    mask |= 1U << m;
                }
            }
            read_damage(zone, s, mask, lost);
        };
        byte_buffer data;
        try
        {
            data = read_stripe(
                zone,
                s,
                false,
                UINT32_MAX,
                sums.subspan((s - lo) * members, members),
                have[s - lo],
                &probe
            );
        }
        catch (const error&)
        {
            record(true);
            throw;
        }
        record(false);
        if (fill)
        {
            for (std::uint32_t d = 0; d < k; ++d)
            {
                const auto shard = std::span(data).subspan(std::size_t{d} * unit_, unit_);
                const auto crc = sums[(s - lo) * members + physical_slot(s, d)];
                require(crc32c(shard) == crc, errc::corrupt, "bad reconstructed shard");
                reads.insert(
                    {zone.logical, zone.band, d, zone.generation, s},
                    crc,
                    shard,
                    read_state::admission::demand,
                    true
                );
            }
        }
        const auto from = std::max<std::uint64_t>(offset, s * stripe_size);
        const auto to = std::min<std::uint64_t>(end, (s + 1) * stripe_size);
        std::copy_n(
            data.begin() + static_cast<std::ptrdiff_t>(from - s * stripe_size),
            to - from,
            out.begin() + static_cast<std::ptrdiff_t>(from - offset)
        );
    }
}
} // namespace tau::shora
