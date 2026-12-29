// The native array's use of the metadata journal (RFC 0023 4.4-4.7, S1-7c, S1-7d): one transaction of
// zone deltas per committed request, replay at assembly, and the recovery checkpoint that starts a new
// epoch on every writable assembly (J4) and after every maintenance publication (J5c). Tails reach
// their slots only at checkpoints; in between, the journal carries them as append patches or
// replacements.
#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/io/path_timing.hpp>
#include "stripe_internal.hpp"

#include <algorithm>
#include <exception>
#include <map>
#include <memory>

namespace tau::shora
{
namespace jf = journal_format;
namespace jr = journal_replay;

jf::journal_descriptor stripe_array::journal_descriptor() const
{
    return {
        .incarnation = journal_incarnation(store_.incarnation()),
        .epoch = journal_.epoch,
        .next_lsn = journal_.next_lsn,
        .membership = journal_.membership,
        .region_bytes = journal_.region_bytes,
        .group_max_bytes = journal_.group_max_bytes,
        .replicas = journal_replicas(store_.config()),
    };
}

jr::replay_limits stripe_array::replay_limits() const
{
    const auto stripes = checked_mul(geometry_.capacity_blocks, geometry_.block_size) / unit_;
    require(stripes <= UINT32_MAX, errc::bounds, "native zone has too many stripes");
    return {
        .zones = zone_count_,
        .width = store_.config().members,
        .bands = physical_zones_,
        .stripes = static_cast<std::uint32_t>(stripes),
        .stripe_bytes = static_cast<std::uint32_t>(stripe_bytes()),
        .block_size = geometry_.block_size,
        .indexes = static_cast<std::uint32_t>(indexes_.size()),
        .max_context = static_cast<std::uint32_t>(paged_index::max_context),
    };
}

bool stripe_array::journal_loss() const
{
    const std::shared_lock state(sync_->state);
    return journal_loss_;
}

void stripe_array::checkpoint()
{
    const exclusive_section section(*this);
    require_live();
    publish();
}

// What a capture takes from one dirty zone under its lock (4.4): the delta's fields and the swapped
// journal buffers.
struct stripe_array::captured_zone
{
    jf::zone_delta_fields fields;
    byte_buffer tail_patch;
    std::shared_ptr<stripe_spool::patch> staged_patch;
    std::shared_ptr<const byte_buffer> read_view;
    std::vector<std::uint32_t> sums;
};

// One dirty index: its ordinal, the swapped changes, and the contexts before and after.
struct stripe_array::captured_index
{
    std::uint16_t ordinal = 0;
    std::map<std::uint64_t, std::optional<paged_index::index_payload>> changes;
    byte_buffer before, after;
};

void stripe_array::data_barrier(bool skip_metadata)
{
    close_retained_band();
    // Taken before the flushes: a write that completes later marks its slot again for the next barrier
    // (J1). The flushes go out together and the barrier ends when all have completed (7.1); the
    // journal's FUA writes are submitted only after that.
    std::vector<bool> dirty;
    {
        const std::scoped_lock lock(sync_->pending);
        dirty = sync_->data_dirty;
        // A checkpoint flushes the shared domains itself before certification.
        // It holds L4 exclusive through publication and poisons on failure.
        std::fill(sync_->data_dirty.begin(), sync_->data_dirty.end(), false);
    }
    std::vector<io::request_timing> samples(
        options_.data_flush_observer || options_.data_flush_phases ? devices_.size() : 0
    );
    io::batch flushes(store_.io());
    std::vector<const void*> domains;
    for (std::size_t i = 0; i < devices_.size(); ++i)
    {
        if (!dirty[i] || !devices_[i] || (skip_metadata && store_.shares_flush_domain(i, *devices_[i])))
        {
            continue;
        }
        // Devices without a domain token are their own domain.
        auto& q = store_.io().queue_for(devices_[i]);
        if (std::ranges::find(domains, q.flush_domain()) == domains.end())
        {
            domains.push_back(q.flush_domain());
            flushes.add(q, io::opcode::flush);
            if (!samples.empty())
            {
                flushes.time_last(samples[i]);
            }
        }
    }
    flushes.run();
    for (std::size_t i = 0; i < samples.size(); ++i)
    {
        const auto& s = samples[i];
        if (s.finished != io::request_timing::clock::time_point{})
        {
            using ns = std::chrono::nanoseconds;
            if (options_.data_flush_phases)
            {
                options_.data_flush_phases(i, s.flush);
            }
            if (options_.data_flush_observer)
            {
                options_.data_flush_observer(
                    i,
                    std::chrono::duration_cast<ns>(s.started - s.submitted).count(),
                    std::chrono::duration_cast<ns>(s.finished - s.started).count()
                );
            }
        }
    }
    test_point("barrier.flushed");
}

// The index_delta entries of every captured index (4.3): its coalesced changes in ascending keys and
// the patches that turn the captured context before into the one after. Each entry fits an empty group:
// a larger change set or patch is split, and every entry carries the context it leaves, so replay
// checks the CRC after each one.
void stripe_array::add_index_deltas(journal_transaction& txn, std::vector<captured_index>& indexes)
{
    // Room for one entry's changes and patches in an empty group.
    const auto room = txn.group_max_bytes() - jf::header_bytes - jf::entry_header_bytes - jf::index_delta_fixed_bytes;
    std::vector<jf::index_change_record> changes;
    std::vector<jf::context_patch> patches;
    std::vector<jf::context_patch> entry;
    for (auto& item : indexes)
    {
        const auto& after = item.after;
        changes.clear();
        for (const auto& [key, value] : item.changes)
        {
            auto& record = changes.emplace_back();
            record.key = key;
            record.present = value.has_value();
            if (value)
            {
                record.value = *value;
            }
        }
        patches.resize(64);
        patches.resize(value_or_throw(jf::diff_context(item.before, after, patches)));
        if (changes.empty() && patches.empty() && after.size() == item.before.size())
        {
            continue;
        }
        // The context each entry leaves: the one before resized, with the patches so far.
        auto working = item.before;
        working.resize(after.size());
        std::size_t change = 0;
        std::size_t patch = 0;
        std::size_t within = 0;
        do
        {
            auto left = room;
            const auto take =
                std::min({changes.size() - change, left / jf::index_change_bytes, std::size_t{jf::max_index_changes}});
            left -= take * jf::index_change_bytes;
            entry.clear();
            while (patch < patches.size() && left > jf::context_patch_header_bytes && entry.size() < UINT16_MAX)
            {
                const auto& p = patches[patch];
                const auto bytes = std::min(p.bytes.size() - within, left - jf::context_patch_header_bytes);
                const auto piece = p.bytes.subspan(within, bytes);
                entry.push_back({static_cast<std::uint32_t>(p.offset + within), piece});
                std::ranges::copy(piece, working.begin() + p.offset + within);
                left -= jf::context_patch_header_bytes + bytes;
                within += bytes;
                if (within == p.bytes.size())
                {
                    ++patch;
                    within = 0;
                }
            }
            txn.add(
                jf::index_delta{
                    .index_slot = item.ordinal,
                    .changes = std::span(changes).subspan(change, take),
                    .context_length_after = static_cast<std::uint32_t>(after.size()),
                    .context_crc_after = crc32c(working),
                    .patches = entry,
                }
            );
            change += take;
        } while (change < changes.size() || patch < patches.size());
    }
}

bool stripe_array::overlay_due() const
{
    return std::ranges::any_of(
        indexes_,
        [&](const auto& entry)
        {
            const auto& tree = entry.second.tree;
            return tree && tree->publication() == index_publication::deferred
                   && tree->checkpoint_due(options_.checkpoint_run_target, options_.checkpoint_page_target);
        }
    );
}

void stripe_array::commit_captured(std::unique_lock<ranked_shared_mutex>& state, bool hold)
{
    require(can_write(), errc::read_only, "native array is read-only");
    // A band release (reset, remap) is a journaled band_after like any other change (S1-8a1): once the
    // transaction is durable, so is the release, and the band is reclaimable (B1, 4.4).
    //
    // A transaction is journaled only while no overlay is due (4.5): replay then rebuilds overlays a
    // checkpoint can always capture. The check runs here, under L4 exclusive, against exactly the state
    // the transaction captures; changes staged after the capture belong to the next one (S1-11).
    const concurrency::publication priority(*this);
    if (checkpoint_only_ || !journal_writer_ || journal_writer_->checkpoint_due() || overlay_due())
    {
        publish();
        return;
    }
    // Fold a nearly full ring at a regular durability boundary when the
    // physical queue has no backlog beyond the current group. GC retains the normal hard checkpoint gates.
    if (!hold && options_.schedule_reclamation && (journal_writer_->checkpoint_near() || test_point("checkpoint.near")))
    {
        bool idle = false;
        {
            const std::scoped_lock lock(sync_->pending);
            auto& stats = sync_->stats;
            idle = sync_->resets.empty();
            stats.early_checkpoints += idle;
        }
        if (idle)
        {
            publish();
            return;
        }
    }
    using clock = std::chrono::steady_clock;
    const auto started = clock::now();
    // Capture (4.4): pointer swaps only, O(dirty zones + dirty indexes); nothing is encoded or hashed.
    std::vector<captured_zone> zones;
    std::vector<captured_index> indexes;
    std::uint64_t cut = 0;
    std::uint64_t round = 0;
    {
        std::vector<std::uint32_t> dirty;
        {
            const std::scoped_lock lock(sync_->pending);
            dirty.swap(sync_->dirty_zones);
            cut = sync_->completed;
            sync_->journal_bytes = 0;
            sync_->patch_due = concurrency::time_point::max();
            sync_->changes = 0;
            sync_->committing = true;
            ++sync_->stats.captures;
            round = ++sync_->rounds;
        }
        // Coverage (4.4): staged requests are represented only once their batch is installed.
        cut = covered_cut(cut);
        zones.reserve(dirty.size());
        for (auto index : dirty)
        {
            auto& r = zones_[index];
            const std::scoped_lock zone(*r.lock);
            const auto& z = r.current;
            auto state_after = z.state;
            if (state_after == zone_state::implicit_open || state_after == zone_state::explicit_open)
            {
                // Open and close are volatile (2.2): an open zone comes back closed, or empty.
                state_after = valid_bytes(z) ? zone_state::closed : zone_state::empty;
            }
            // A tail that only grew since the last capture is an append patch at the captured length;
            // sealed stripes or a new generation replace it (4.3).
            const bool replaced = r.tail_replaced();
            const std::uint32_t offset = replaced ? 0 : r.committed_tail;
            require(
                offset + (r.staged_patch ? r.staged_patch->length : r.journal_tail.size()) == z.tail().size(),
                errc::corrupt,
                "native journal tail does not follow its zone"
            );
            auto& c = zones.emplace_back();
            c.fields = {
                .zone = index,
                .generation_before = r.committed_generation,
                .generation_after = z.generation,
                .state_after = static_cast<std::uint8_t>(state_after),
                .band_after = z.band,
                .sealed_before = r.committed_sealed,
                .sealed_after = static_cast<std::uint32_t>(z.sealed),
                .width = store_.config().members,
                .tail_offset = offset,
                .tail_length_after = static_cast<std::uint32_t>(z.tail().size()),
                .tail_crc_after = r.tail_crc,
            };
            if (r.staged_patch)
            {
                c.staged_patch = std::move(r.staged_patch);
                c.read_view = z.tail_value;
            }
            else
            {
                c.tail_patch.swap(r.journal_tail);
            }
            c.sums.swap(r.pending_sums);
            r.commit();
        }
        // J3: the index changes ride in the transaction of the zone changes their values reference.
        std::uint16_t slot = 0;
        for (auto& [id, item] : indexes_)
        {
            const auto ordinal = slot++;
            if (!item.dirty)
            {
                continue;
            }
            require(id != checksum_index, errc::invalid, "the checksum index is journaled as zone sums");
            auto& c = indexes.emplace_back();
            c.ordinal = ordinal;
            c.changes.swap(item.pending);
            c.after = item.tree->context();
            c.before = std::exchange(item.committed_context, c.after);
            item.dirty = false;
        }
    }
    const auto owners = bands_.capture();
    // Everything below works on the captured buffers: foreground requests proceed meanwhile.
    if (!hold)
    {
        state.unlock();
    }
    auto failed = [&]
    {
        poison();
        {
            const std::scoped_lock lock(sync_->pending);
            sync_->committing = false;
        }
        sync_->changed.notify_all();
    };
    try
    {
        journal_transaction txn(journal_.group_max_bytes, journal_.region_bytes);
        bool overflow = false;
        try
        {
            for (auto& c : zones)
            {
                require(
                    c.sums.size()
                        == static_cast<std::size_t>(c.fields.sealed_after - c.fields.sealed_base()) * c.fields.width,
                    errc::corrupt,
                    "native journal sums do not follow their zone"
                );
                if (c.staged_patch)
                {
                    const auto expected = std::span(*c.read_view).subspan(c.fields.tail_offset);
                    // A maintenance capture that retains L4 uses RAM directly (R1).
                    c.tail_patch =
                        hold ? byte_buffer(expected.begin(), expected.end()) : spool_->load(*c.staged_patch, expected);
                    c.staged_patch.reset();
                    c.read_view.reset();
                }
                txn.add(jf::zone_delta{.fields = c.fields, .sums = c.sums, .tail_patch = c.tail_patch});
            }
            add_index_deltas(txn, indexes);
        }
        catch (const error& e)
        {
            if (e.code != errc::no_space)
            {
                throw;
            }
            // Individual deltas fit their group, but many active zones or
            // indexes may together exceed one ring. Supersede the whole
            // capture with a checkpoint rather than publishing a prefix.
            overflow = true;
        }
        if (overflow || !journal_writer_->fits(txn) || test_point("commit.fits"))
        {
            // The capture is superseded: a checkpoint records everything, the captured state included,
            // and makes the live owners of every band changed since the last durable commit durable.
            if (!hold)
            {
                state.lock();
            }
            bands_.restore(owners);
            {
                const std::scoped_lock lock(sync_->pending);
                sync_->committing = false;
            }
            publish();
            return;
        }
        // J1: the stripes the deltas reference sit in the members' volatile caches until the barrier
        // flushes each written flush domain once. Tails live in the transaction itself.
        clock::time_point flushing;
        clock::time_point publishing;
        journal_writer_->commit(
            store_,
            txn,
            [&]
            {
                flushing = clock::now();
                data_barrier(false);
                publishing = clock::now();
            }
        );
        if (!txn.empty())
        {
            const auto done = clock::now();
            ++journal_commits_;
            const std::scoped_lock lock(sync_->pending);
            using ns = std::chrono::nanoseconds;
            sync_->stats.journal_prepare_ns += std::chrono::duration_cast<ns>(flushing - started).count();
            sync_->stats.journal_flush_ns += std::chrono::duration_cast<ns>(publishing - flushing).count();
            sync_->stats.journal_fua_ns += std::chrono::duration_cast<ns>(done - publishing).count();
            ++sync_->stats.journal_transactions;
            sync_->stats.journal_groups += txn.groups();
        }
    }
    catch (...)
    {
        failed();
        throw;
    }
    // Only the captured owners become durable; later changes wait for their own commit (B1, 4.4).
    bands_.durable(owners);
    {
        const std::scoped_lock lock(sync_->pending);
        sync_->durable = std::max(sync_->durable, cut);
        sync_->rounds_durable = std::max(sync_->rounds_durable, round);
        sync_->committing = false;
        // Completions after the cut start the timer again: they waited at most as long as this
        // commit, so the next round is due a full interval from now, not at once.
        if (sync_->completed > sync_->durable)
        {
            sync_->dirty_since = std::chrono::steady_clock::now();
        }
    }
    sync_->changed.notify_all();
}

void stripe_array::commit_until(std::uint64_t target)
{
    std::unique_lock commit(sync_->commit);
    {
        const std::scoped_lock lock(sync_->pending);
        if (sync_->durable >= target)
        {
            return; // group commit: another round already covered it
        }
    }
    std::unique_lock state(sync_->state);
    require_live();
    try
    {
        commit_captured(state, false);
    }
    catch (...)
    {
        // Any commit failure poisons, I/O or not (4.4): the FLUSH never reports success, and nothing
        // completed may be served from a state that might not be what the media will recover.
        poison();
        sync_->changed.notify_all();
        throw;
    }
}

void stripe_array::commit_round(std::uint64_t target)
{
    std::unique_lock lock(sync_->pending);
    require_live();
    if (sync_->durable >= target)
    {
        return;
    }
    // Threaded mode hands the capture to the commit thread; once it stops (close, destruction) the caller
    // commits itself, as in inline mode.
    if (sync_->threaded && !sync_->stop)
    {
        const auto wanted = sync_->rounds + 1;
        ++sync_->round_requested;
        sync_->round_target = std::max(sync_->round_target, target);
        sync_->changed.notify_all();
        while (sync_->durable < target && sync_->rounds_durable < wanted && sync_->threaded && !sync_->stop)
        {
            require_live();
            sync_->changed.wait(lock);
        }
        require_live();
        if (sync_->durable >= target || sync_->rounds_durable >= wanted)
        {
            return;
        }
    }
    require_live();
    lock.unlock();
    commit_until(target);
}

void stripe_array::wait_durable(std::uint64_t target, durability_wait_stats* waits)
try
{
    const io::path_timing::scope timing(io::path_timing::phase::durable);
    const auto start = std::chrono::steady_clock::now();
    // The FLUSH procedure (4.4): rounds of force, wait and capture until the target is covered. Batches
    // tagged above the target never hold it up, and a zone needs at most two rounds: a second one only for
    // tail bytes the first covered that a newer batch sealed after its drain (N1).
    std::map<std::uint32_t, std::uint8_t> zone_rounds;
    std::uint64_t round = 0;
    for (;;)
    {
        require_live_own();
        {
            std::unique_lock lock(sync_->pending);
            require_live();
            if (sync_->durable >= target)
            {
                // The batches this FLUSH forced end with it, whoever installed them: their operations
                // would hold up a job (J5a).
                if (round != 0)
                {
                    lock.unlock();
                    (void)finish_own();
                    lock.lock();
                }
                if (waits)
                {
                    const auto elapsed = std::chrono::steady_clock::now() - start;
                    const auto ns = static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()
                    );
                    ++waits->count;
                    waits->total_ns += ns;
                    waits->max_ns = std::max(waits->max_ns, ns);
                }
                sync_->stats.flush_rounds = std::max(sync_->stats.flush_rounds, round);
                for (const auto& [id, count] : zone_rounds)
                {
                    (void)id;
                    sync_->stats.flush_zone_rounds = std::max<std::uint64_t>(sync_->stats.flush_zone_rounds, count);
                }
                return;
            }
        }
        ++round;
        if (batch_bytes() != 0)
        {
            submit_staged(target, &zone_rounds);
            if (!std::ranges::all_of(zone_rounds, [](const auto& entry) { return entry.second <= 2; }))
            {
                // The batches just forced are the thread's to complete before it fails.
                while (progress(true))
                {
                }
                throw error(errc::invalid, "a native FLUSH needed more than two rounds for one zone");
            }
            test_point("flush.forced", target);
            for (const auto& [index, count] : zone_rounds)
            {
                (void)count;
                wait_batches(index, target);
            }
        }
        commit_round(target);
    }
}
catch (...)
{
    // A failed FLUSH can own batches in several zones. Reap every
    // member request before the submitter (possibly a FUSE worker) exits.
    while (poisoned_ && progress(true))
    {
    }
    throw;
}

bool stripe_array::test_point(const char* point, std::uint64_t value) const
{
    return options_.test_hook && options_.test_hook(point, value);
}

void stripe_array::poison() noexcept
{
    {
        const std::scoped_lock lock(sync_->pending);
        poisoned_ = true;
    }
    sync_->changed.notify_all();
    sync_->reset_changed.notify_all();
    // Zone waiters also wake when the busy owner clears `busy`, which every failure path does.
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        zones_[i].idle->notify_all();
    }
}

void stripe_array::checkpoint_now()
{
    const std::scoped_lock commit(sync_->commit);
    const std::scoped_lock state(sync_->state);
    require_live();
    publish();
}

void stripe_array::commit_loop()
{
    std::unique_lock lock(sync_->pending);
    auto& s = *sync_;
    auto repair_check = concurrency::time_point{};
    for (;;)
    {
        // Staged completions alone give a spontaneous capture nothing to record.
        const bool pending = s.completed != s.durable && s.changes != 0;
        const auto due_at = std::min(s.dirty_since + options_.commit_interval, s.patch_due);
        const bool requested = s.round_requested > s.round_served;
        const auto now = std::chrono::steady_clock::now();
        const bool due =
            requested || (pending && s.journal_bytes >= options_.commit_soft_bytes) || (pending && now >= due_at);
        if (s.stop || poisoned_)
        {
            return;
        }
        // The staging timer (5.2 step 3): while anything is staged, every staging_interval the batches staged
        // that long and heading their zone's FIFO are written; this thread completes them. A batch waits at
        // most about two intervals once it heads its FIFO. The next check is always one interval away, even
        // when nothing could be written, so the thread never spins.
        const bool staged = s.staged != 0 && batch_bytes() != 0;
        if (!staged)
        {
            s.stale_check = now + staging_interval();
        }
        else if (now >= s.stale_check && !requested)
        {
            s.stale_check = now + staging_interval();
            lock.unlock();
            try
            {
                write_stale();
            }
            catch (...)
            {
                poison();
            }
            lock.lock();
            continue;
        }
        // The recovery remap job (5.4, S1-13): quanta back to back while a zone waits for one, each after the
        // commits due; when a job holds L3d or nothing could be done, again remap_retry later, or as soon as a
        // mark, a boost or the end of a job or a busy zone re-arms it.
        if (!due && s.remaps != 0 && (s.remap_rearm || now >= s.remap_check))
        {
            s.remap_rearm = false;
            lock.unlock();
            const bool worked = remap_quantum();
            lock.lock();
            s.remap_check = worked            ? std::chrono::steady_clock::time_point{}
                            : s.remap_blocked ? now + staging_interval()
                                              : now + remap_retry;
            continue;
        }
        if (!due)
        {
            const bool repair = !s.remaps && read_repair_pending();
            if (repair && now >= repair_check)
            {
                lock.unlock();
                try
                {
                    step_read_repair();
                }
                catch (...)
                {
                    poison();
                }
                lock.lock();
                repair_check = std::chrono::steady_clock::now() + std::chrono::milliseconds(1);
                continue;
            }
            auto until = pending ? due_at : std::chrono::steady_clock::time_point::max();
            until = repair ? std::min(until, repair_check) : until;
            until = staged ? std::min(until, s.stale_check) : until;
            until = s.remaps != 0 ? std::min(until, s.remap_check) : until;
            if (until != std::chrono::steady_clock::time_point::max())
            {
                s.changed.wait_until(lock, until);
            }
            else
            {
                s.changed.wait(lock);
            }
            continue;
        }
        // A requested round captures unless its waiters are covered already; a spontaneous one only while
        // something is pending.
        const auto target = requested ? std::exchange(s.round_target, 0) : s.completed;
        s.round_served = s.round_requested;
        ++s.stats.thread_commits;
        if (!requested)
        {
            s.count_patch_drain(now);
        }
        lock.unlock();
        try
        {
            commit_until(target);
        }
        catch (...)
        {
            // commit_until poisoned the array; every waiter sees it.
            poison();
        }
        s.changed.notify_all();
        // A boosted zone gets a quantum after every commit, so steady FLUSH traffic never starves it.
        bool boosted = false;
        {
            const std::scoped_lock pending(s.pending);
            boosted = s.remap_boost != UINT32_MAX && s.remaps != 0 && !s.stop;
        }
        if (boosted)
        {
            (void)remap_quantum();
        }
        lock.lock();
    }
}

void stripe_array::stop_commit_thread() noexcept
{
    {
        const std::scoped_lock lock(sync_->pending);
        sync_->stop = true;
    }
    sync_->changed.notify_all();
    if (sync_->committer.joinable())
    {
        sync_->committer.join();
    }
}

// The sink replay applies through (4.6 step 4). Callbacks run inside the noexcept core, so a C++
// failure is kept and rethrown once apply returns.
struct stripe_array::replay_sink_impl
{
    // Step 5: a zone whose tail the journal only appended to keeps its patches here until the
    // referenced record is read; a replaced tail or a new generation never reads it (4.6).
    struct lazy_tail
    {
        bool referenced = false; // the base is the checkpoint's record, not yet read
        bool changed = false;    // the tail or generation changed since the checkpoint
        byte_buffer patches;     // appended bytes, in order
        std::vector<std::pair<std::uint32_t, std::uint32_t>> checks; // length and CRC after each patch
    };

    stripe_array* array = nullptr;
    std::vector<lazy_tail> tails;
    std::size_t tail_count = 0;
    std::vector<index_state*> indexes; // the directory by ordinal (4.3 index_slot)
    // The transaction being applied (S1-8a1): each zone it touched, with the band the zone held when
    // the transaction began. Band ownership moves only when the transaction ends.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> moved;
    std::vector<bool> touched; // per zone: listed in `moved`
    std::exception_ptr failure;

    template <class F>
    status guard(const F& body) noexcept
    {
        try
        {
            body();
            return {};
        }
        catch (...)
        {
            failure = std::current_exception();
            return fail(errc::invalid, "native journal replay failed");
        }
    }

    static replay_sink_impl& self(void* context)
    {
        return *static_cast<replay_sink_impl*>(context);
    }

    std::uint32_t tail_length(std::uint32_t zone) const
    {
        const auto& lazy = tails[zone];
        return lazy.referenced ? array->zones_[zone].referenced.length + static_cast<std::uint32_t>(lazy.patches.size())
                               : static_cast<std::uint32_t>(array->zones_[zone].current.tail().size());
    }

    static status state(void* context, std::uint32_t zone, jr::zone_state& out)
    {
        auto& sink = self(context);
        const auto& z = sink.array->zones_[zone].current;
        out = {
            .generation = z.generation,
            .sealed = static_cast<std::uint32_t>(z.sealed),
            .band = z.band,
            .tail_length = sink.tail_length(zone),
        };
        return {};
    }

    // A durable transaction is atomic, so the order of its entries says nothing about ownership: release
    // every band a zone left, then hand every band a zone took to it. A band still held by another zone
    // at that point would end the transaction owned twice (4.3), which transfer refuses as corrupt.
    static status end_transaction(void* context)
    {
        auto& sink = self(context);
        return sink.guard(
            [&]
            {
                auto& a = *sink.array;
                require(
                    a.format_version_ != native_format_version_v9 || sink.tail_count <= a.tail_limit(),
                    errc::corrupt,
                    "journal exceeds partial stripe limit"
                );
                for (const auto& [zone, from] : sink.moved)
                {
                    if (from != no_band && from != a.zones_[zone].current.band)
                    {
                        value_or_throw(a.bands_.transfer(from, zone, band_allocator::no_owner));
                    }
                }
                // The releases are durable with the transaction (B1 holds across a durable commit).
                a.bands_.durable();
                for (const auto& [zone, from] : sink.moved)
                {
                    const auto to = a.zones_[zone].current.band;
                    if (to != no_band && to != from)
                    {
                        value_or_throw(a.bands_.transfer(to, band_allocator::no_owner, zone));
                    }
                    sink.touched[zone] = false;
                }
                sink.moved.clear();
                a.bands_.durable();
            }
        );
    }

    static status zone(void* context, const jf::zone_delta_view& delta)
    {
        auto& sink = self(context);
        return sink.guard(
            [&]
            {
                auto& a = *sink.array;
                const auto& f = delta.fields;
                auto& z = a.zones_[f.zone].current;
                auto& lazy = sink.tails[f.zone];
                const auto before = sink.tail_length(f.zone);
                if (a.format_version_ == native_format_version_v9)
                {
                    // One transaction can replace the entire set. New
                    // records may precede the seals of all old records.
                    sink.tail_count -= before != 0;
                    sink.tail_count += f.tail_length_after != 0;
                    require(
                        sink.tail_count <= std::size_t{2} * a.tail_limit(),
                        errc::corrupt,
                        "excessive journal tail state"
                    );
                }
                const bool reset = f.generation_after != f.generation_before;
                if (reset)
                {
                    // A new generation: the zone was reset before the rest applies (4.3).
                    z.generation = f.generation_after;
                    z.sealed = 0;
                    z.tail_value.reset();
                }
                if (!sink.touched[f.zone])
                {
                    sink.touched[f.zone] = true;
                    sink.moved.emplace_back(f.zone, z.band);
                }
                // Ownership follows when the transaction ends (end_transaction).
                z.band = f.band_after;
                z.sealed = f.sealed_after;
                if (reset || f.tail_offset == 0)
                {
                    lazy.referenced = false;
                    lazy.patches.clear();
                    lazy.checks.clear();
                    if (a.format_version_ == native_format_version_v9)
                    {
                        byte_buffer().swap(lazy.patches);
                        decltype(lazy.checks)().swap(lazy.checks);
                    }
                }
                if (lazy.referenced)
                {
                    // An append to the referenced record: its CRC is checked once the record is read.
                    lazy.patches.insert(lazy.patches.end(), delta.tail_patch.begin(), delta.tail_patch.end());
                    lazy.checks.emplace_back(f.tail_length_after, f.tail_crc_after);
                }
                else if (a.format_version_ == native_format_version_v9 && !f.tail_length_after)
                {
                    z.tail_value.reset();
                    require(!f.tail_crc_after, errc::corrupt, "empty journal tail checksum mismatch");
                }
                else
                {
                    // Replay alone mutates tail bytes in place, before any readers or captures exist.
                    if (!z.tail_value)
                    {
                        z.tail_value = std::make_shared<byte_buffer>();
                    }
                    auto& bytes = *z.tail_value;
                    bytes.resize(f.tail_offset);
                    bytes.insert(bytes.end(), delta.tail_patch.begin(), delta.tail_patch.end());
                    require(
                        crc32c(z.tail()) == f.tail_crc_after,
                        errc::corrupt,
                        "replayed native tail checksum mismatch"
                    );
                }
                z.state = static_cast<zone_state>(f.state_after);
                lazy.changed = lazy.changed || reset || !delta.tail_patch.empty() || f.tail_length_after != before;
            }
        );
    }

    static status sums(void* context, std::uint32_t zone, std::uint32_t first, std::span<const std::uint32_t> values)
    {
        auto& sink = self(context);
        return sink.guard(
            [&]
            {
                auto& a = *sink.array;
                a.index(checksum_index)
                    .tree->apply_deferred(a.checksum_changes(zone, first, values), {}, deferred_source::replay);
            }
        );
    }

    // S1-7e: the coalesced changes of one embedded index and the patches of its context.
    static status index(void* context, const jf::index_delta_view& delta)
    {
        auto& sink = self(context);
        return sink.guard(
            [&]
            {
                auto& item = *sink.indexes.at(delta.index_slot);
                require(
                    &item != &sink.array->indexes_.at(checksum_index),
                    errc::corrupt,
                    "index_delta names the checksum index"
                );
                auto& tree = *item.tree;
                byte_buffer after(delta.context_length_after);
                value_or_throw(jf::patch_context(tree.context(), delta, after));
                std::vector<paged_index::index_change> changes;
                changes.reserve(delta.change_count);
                for (std::uint32_t i = 0; i < delta.change_count; ++i)
                {
                    const auto record = delta.change(i);
                    require(record.key < tree.key_limit(), errc::corrupt, "index_delta key exceeds its index");
                    changes.push_back({record.key, record.present ? std::optional(record.value) : std::nullopt});
                }
                tree.apply_deferred(changes, std::move(after), deferred_source::replay);
            }
        );
    }
};

void stripe_array::replay_journal(native_media_audit* report)
{
    const auto descriptor = journal_descriptor();
    journal_reader reader(store_, descriptor, journal_.region_offset, options_.journal_cache_bytes);
    const auto found = reader.recover();
    if (options_.require_clean_history)
    {
        // A missing final group need not leave a gap in the merged LSNs.
        // Check residual headers and checkpoint banks before replay can
        // turn a shorter prefix into the new authoritative history.
        store_.audit_history();
        native_media_audit history;
        audit_journal(history, found);
        require(
            !history.journal_errors && !history.uncorrectable,
            errc::corrupt,
            "uncertain or damaged native journal, inspect with shora fs media"
        );
    }
    else if (report)
    {
        audit_journal(*report, found);
    }
    replayed_end_ = found.merged.end_lsn;
    journal_loss_ = found.merged.loss;
    if (journal_loss_ && !options_.accept_journal_loss)
    {
        value_or_throw(jf::check_loss(found.merged));
    }
    const auto limits = replay_limits();
    replay_sink_impl impl;
    impl.array = this;
    impl.tails.resize(zone_count_);
    impl.touched.resize(zone_count_);
    for (auto& [id, item] : indexes_)
    {
        (void)id;
        impl.indexes.push_back(&item);
    }
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        impl.tails[i].referenced = zones_[i].referenced.length != 0;
        impl.tail_count += impl.tails[i].referenced;
    }
    const jr::replay_sink sink{
        .state = replay_sink_impl::state,
        .zone = replay_sink_impl::zone,
        .sums = replay_sink_impl::sums,
        .index = replay_sink_impl::index,
        .end_transaction = replay_sink_impl::end_transaction,
        .context = &impl,
    };
    // payload() reads every byte it returns into the scratch first, so it is left uninitialized: most
    // assemblies apply nothing and need not pay for filling group_max_bytes.
    const auto buffer = std::make_unique_for_overwrite<std::uint8_t[]>(descriptor.group_max_bytes);
    const std::span<std::uint8_t> scratch(buffer.get(), descriptor.group_max_bytes);
    for (const auto& group : found.groups)
    {
        // Band ownership moves, and becomes durable, at the end of each transaction (S1-8a1).
        const auto applied =
            jr::apply(reader.payload(group, scratch), group.entry_count, limits, sink, group.txn_end());
        if (impl.failure)
        {
            std::rethrow_exception(impl.failure);
        }
        value_or_throw(applied);
    }
    // merge drops a trailing transaction without txn_end, so every applied one has ended: no zone may
    // be left on a band the allocator does not hold for it.
    require(impl.moved.empty(), errc::corrupt, "native journal replay left a transaction unended");
    active_tails_ = 0;
    // Step 5: read the referenced record of every zone the journal did not replace, then apply its
    // append patches in order, checking each resulting CRC.
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        auto& lazy = impl.tails[i];
        auto& r = zones_[i];
        if (lazy.referenced)
        {
            auto tail = recover_tail(i, r.referenced);
            std::size_t at = 0;
            for (const auto& [length, checksum] : lazy.checks)
            {
                const auto grow = length - tail.size();
                tail.insert(
                    tail.end(),
                    lazy.patches.begin() + static_cast<std::ptrdiff_t>(at),
                    lazy.patches.begin() + static_cast<std::ptrdiff_t>(at + grow)
                );
                at += grow;
                require(crc32c(tail) == checksum, errc::corrupt, "replayed native tail patch checksum mismatch");
            }
            r.current.replace_tail(std::move(tail));
        }
        if (lazy.changed)
        {
            // T2: the recovery checkpoint writes it to the slot the durable checkpoint does not reference.
            r.change_tail();
        }
        if (format_version_ == native_format_version_v9 && !r.current.tail().empty())
        {
            r.tail_reserved = true;
            ++active_tails_;
        }
    }
    require(
        format_version_ != native_format_version_v9
            || (active_tails_ == impl.tail_count && active_tails_ <= tail_limit()),
        errc::corrupt,
        "inconsistent partial stripe recovery"
    );
    count_zones();
    validate();
    bands_.durable();
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        zones_[i].commit();
        zones_[i].tail_crc = crc32c(zones_[i].current.tail());
    }
    {
        const std::scoped_lock lock(sync_->pending);
        sync_->dirty_zones.clear();
    }
    for (auto& [id, item] : indexes_)
    {
        (void)id;
        item.pending.clear();
        item.dirty = false;
        item.committed_context = item.tree->context();
        item.live_root_bytes = item.root_header + item.committed_context.size();
    }
    // The next epoch never reuses an LSN this one may have written (4.6 step 3).
    replayed_lsn_end_ = std::max(replayed_lsn_end_, found.next_free_lsn);
}

void stripe_array::recovery_checkpoint()
{
    // T2: tails the journal changed go to the slots the durable checkpoint does not reference, as
    // pages of the checkpoint that references them.
    publish();
}

void stripe_array::scrub_tails(scrub_report* report) const
{
    // Zones whose tail changed since the durable checkpoint, starting from the referenced record.
    std::map<std::uint32_t, byte_buffer> replayed;
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        const auto& r = zones_[i];
        // Every member's copy of the referenced record, never compared with RAM bytes (N2).
        auto base = r.referenced.length ? recover_tail(i, r.referenced, true, report) : byte_buffer{};
        if (report && r.referenced.length && base.empty())
        {
            report->complete &= !r.tail_changed;
            continue;
        }
        if (r.tail_changed)
        {
            replayed.emplace(i, std::move(base));
        }
        else
        {
            require(base == r.current.tail(), errc::corrupt, "native tail differs from its referenced record");
        }
    }
    if (replayed.empty())
    {
        return;
    }
    // This epoch's committed tail changes in order, as replay applied them (4.6 steps 2-5). Replay
    // already checked them against the state; here they must rebuild the tail from the record alone.
    // A read-only assembly has no writer; its descriptor is still the replayed epoch's.
    const auto descriptor = journal_writer_ ? journal_writer_->descriptor() : journal_descriptor();
    journal_reader reader(store_, descriptor, journal_.region_offset, options_.journal_cache_bytes);
    const auto found = reader.recover();
    // A missing transaction is a lost group, not a tail mismatch; an assembly that accepted the loss
    // holds the state before the gap, which the groups before it rebuild.
    if (!journal_loss_)
    {
        value_or_throw(jf::check_loss(found.merged));
    }
    const auto buffer = std::make_unique_for_overwrite<std::uint8_t[]>(descriptor.group_max_bytes);
    const std::span<std::uint8_t> scratch(buffer.get(), descriptor.group_max_bytes);
    for (const auto& group : found.groups)
    {
        jf::entry_reader entries(reader.payload(group, scratch), group.entry_count);
        while (!entries.done())
        {
            const auto entry = value_or_throw(entries.next());
            if (entry.type != jf::entry_type::zone_delta)
            {
                continue;
            }
            const auto delta = value_or_throw(jf::decode_zone_delta(entry.body));
            const auto& f = delta.fields;
            const auto it = replayed.find(f.zone);
            if (it == replayed.end())
            {
                continue;
            }
            auto& tail = it->second;
            if (f.generation_after != f.generation_before || f.tail_offset == 0)
            {
                tail.clear();
                if (format_version_ == native_format_version_v9 && !f.tail_length_after)
                {
                    byte_buffer().swap(tail);
                }
            }
            require(tail.size() == f.tail_offset, errc::corrupt, "journal tail patch does not follow its record");
            tail.insert(tail.end(), delta.tail_patch.begin(), delta.tail_patch.end());
            require(crc32c(tail) == f.tail_crc_after, errc::corrupt, "journal tail patch checksum mismatch");
        }
        value_or_throw(entries.finish());
    }
    for (const auto& [zone, tail] : replayed)
    {
        require(
            tail == zones_[zone].current.tail(),
            errc::corrupt,
            "committed journal patches do not reproduce the native tail"
        );
    }
}

void stripe_array::recover()
{
    bool covered = false;
    {
        const std::scoped_lock lock(sync_->pending);
        covered = sync_->durable == sync_->completed;
    }
    if (!covered)
    {
        // Never silently discard a completed request that no commit represents (4.7.1, J5a).
        poison();
        throw error(errc::invalid, "native recovery would discard completed requests");
    }
    journal_writer_.reset();
    reads_->clear();
    decode();
    replay_journal();
}
} // namespace tau::shora
