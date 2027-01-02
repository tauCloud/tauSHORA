#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/array/translated_volume.hpp>
#include <tau/shora/device/member_phase.hpp>
#include <tau/shora/io/path_timing.hpp>
#include "stripe_internal.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <set>

namespace tau::shora
{
std::uint32_t stripe_array::physical_slot(std::size_t stripe, std::uint32_t logical) const
{
    return rotate_ ? (logical + stripe % devices_.size()) % devices_.size() : logical;
}

std::vector<byte_buffer> stripe_array::physical_shards(std::size_t stripe, std::span<const std::uint8_t> bytes) const
{
    auto shards = encode_shards(store_.config(), bytes);
    if (rotate_)
    {
        std::rotate(shards.rbegin(), shards.rbegin() + stripe % shards.size(), shards.rend());
    }
    return shards;
}

byte_buffer stripe_array::read_stripe(
    const zone_mapping& zone,
    std::size_t stripe,
    bool require_all,
    std::uint32_t exclude,
    std::span<const std::uint32_t> sums,
    std::span<byte_buffer> have,
    stripe_probe* probe
) const
{
    require(stripe < stripe_count(zone), errc::bounds, "native stripe index out of bounds");
    const auto looked_up = sums.empty() ? stripe_checksums(zone, stripe) : std::vector<std::uint32_t>{};
    if (sums.empty())
    {
        sums = looked_up;
    }
    auto offset = checked_add(
        checked_mul(zone.band, checked_mul(geometry_.zone_blocks, geometry_.block_size)),
        checked_mul(stripe, unit_)
    );
    std::vector<std::optional<byte_buffer>> shards(store_.config().members);
    for (std::size_t i = 0; i < have.size(); ++i)
    {
        if (!have[i].empty())
        {
            shards[i] = std::move(have[i]);
        }
    }
    // The zone whose table entry addresses this band; a relocated copy has none.
    auto index = bands_.live_owner(zone.band);
    if (index < zone_count_)
    {
        const std::scoped_lock lock(*zones_[index].lock);
        if (zones_[index].current.band != zone.band)
        {
            index = zone_count_;
        }
    }
    else
    {
        index = zone_count_;
    }
    // Every member's shard at once, through the io queues (S1-15), into aligned buffers (7.2).
    auto& engine = const_cast<checkpoint_store&>(store_).io();
    io::batch batch(engine);
    std::vector<std::uint32_t> slots;
    std::vector<io::buffer> bytes(devices_.size());
    for (std::uint32_t i = 0; i < devices_.size(); ++i)
    {
        if (!shards[i] && devices_[i] && i != exclude && (require_all || !pending_target(index, i))
            && (!probe || probe->pointers.empty() || probe->pointers[i] >= checked_mul(stripe + 1, unit_)))
        {
            if (probe && !probe->runs.empty() && probe->runs[i].size())
            {
                const auto shard = probe->runs[i].span().subspan((stripe - probe->first) * unit_, unit_);
                if (crc32c(shard) == sums[i])
                {
                    shards[i].emplace(shard.begin(), shard.end());
                }
                continue;
            }
            bytes[i] = io::buffer(unit_);
            batch.add_read(engine.queue_for(devices_[i]), offset, bytes[i].span());
            slots.push_back(i);
        }
    }
    if (!slots.empty())
    {
        batch.run_each();
    }
    for (std::size_t j = 0; j < slots.size(); ++j)
    {
        const auto& result = batch.result(j);
        if (!result && result.code() != errc::unavailable && result.code() != errc::io)
        {
            throw error(result.code(), result.message());
        }
        const auto shard = bytes[slots[j]].span();
        if (result && crc32c(shard) == sums[slots[j]])
        {
            shards[slots[j]].emplace(shard.begin(), shard.end());
        }
    }
    if (probe)
    {
        probe->missing.clear();
        for (std::uint32_t member = 0; member < shards.size(); ++member)
        {
            if (!shards[member])
            {
                probe->missing.push_back(member);
            }
        }
        probe->bad = static_cast<std::uint32_t>(probe->missing.size());
    }
    if (require_all)
    {
        for (const auto& shard : shards)
        {
            require(shard.has_value(), errc::unavailable, "native scrub/copy found a missing or corrupt shard");
        }
    }
    if (rotate_)
    {
        std::rotate(shards.begin(), shards.begin() + stripe % shards.size(), shards.end());
    }
    return decode_shards(store_.config(), shards, static_cast<std::size_t>(stripe_bytes()));
}

std::size_t stripe_array::relocation_units(std::size_t budget) const
{
    return std::max<std::size_t>(1, std::min({budget, max_io, max_member_run, member_transfer}) / unit_);
}

// Read the physical prefix directly, bypassing the stripe cache. A failed
// source run falls back to individual reads: different stripes can have
// erasures on different members. Never retry a failed scratch read as good.
stripe_array::stripe_probe stripe_array::read_run(
    const zone_mapping& zone,
    std::size_t first,
    std::size_t end,
    bool strict
)
{
    auto probe = probe_zone(zone);
    fill_run(probe, zone, first, end, strict);
    return probe;
}

// An offline pass has already checked the zone pointers. Retain those
// exact limits across all runs instead of reporting the zone again.
void stripe_array::fill_run(
    stripe_probe& probe,
    const zone_mapping& zone,
    std::size_t first,
    std::size_t end,
    bool strict
)
{
    probe.first = first;
    probe.runs.clear();
    probe.runs.resize(devices_.size());
    const auto offset = checked_add(
        checked_mul(zone.band, checked_mul(geometry_.zone_blocks, geometry_.block_size)),
        checked_mul(first, unit_)
    );
    io::batch batch(store_.io());
    std::vector<std::uint32_t> slots;
    for (std::uint32_t i = 0; i < devices_.size(); ++i)
    {
        const auto stop = std::min<std::size_t>(end, probe.pointers[i] / unit_);
        if (stop > first && (strict || !pending_target(zone.logical, i)))
        {
            probe.runs[i] = io::buffer((stop - first) * unit_);
            batch.add_read(store_.io().queue_for(devices_[i]), offset, probe.runs[i].span());
            slots.push_back(i);
        }
    }
    batch.run_each();
    for (std::size_t j = 0; j < slots.size(); ++j)
    {
        const auto& result = batch.result(j);
        if (!result)
        {
            if (strict
                || (result.code() != errc::io && result.code() != errc::unavailable && result.code() != errc::corrupt))
            {
                throw error(result.code(), result.message());
            }
            probe.runs[slots[j]] = {};
        }
    }
}

std::vector<byte_buffer> stripe_array::copy_run(
    const zone_mapping& source,
    std::size_t first,
    std::size_t end,
    bool require_all,
    maintenance_scan* repair
)
{
    auto probe = read_run(source, first, end, require_all);
    std::vector<byte_buffer> runs(devices_.size());
    for (auto& run : runs)
    {
        run.reserve((end - first) * unit_);
    }
    for (auto stripe = first; stripe < end; ++stripe)
    {
        std::vector<byte_buffer> shards;
        if (repair)
        {
            scrub_stripe(source, stripe, probe, repair->report, &shards);
            if (!maintenance_ && !probe.missing.empty())
            {
                read_damage(source, stripe, probe.missing_mask());
            }
            if (shards.empty() || sync_->repairs.failing)
            {
                repair->cursor = stripe + 1;
                return {};
            }
        }
        else
        {
            const auto sums = stripe_checksums(source, stripe);
            const auto bytes = read_stripe(source, stripe, require_all, UINT32_MAX, sums, {}, &probe);
            shards = physical_shards(stripe, bytes);
            for (std::size_t i = 0; i < shards.size(); ++i)
            {
                require(crc32c(shards[i]) == sums[i], errc::corrupt, "native relocation checksum mismatch");
            }
        }
        for (std::size_t i = 0; i < runs.size(); ++i)
        {
            runs[i].insert(runs[i].end(), shards[i].begin(), shards[i].end());
        }
    }
    return runs;
}

void stripe_array::write_scratch(std::uint32_t band, std::size_t first, const std::vector<byte_buffer>& runs)
{
    const auto offset = checked_add(
        checked_mul(band, checked_mul(geometry_.zone_blocks, geometry_.block_size)),
        checked_mul(first, unit_)
    );
    member_phase(devices_, [&](zoned_device& dev, std::size_t i) { dev.write_run(offset, runs[i], false); });
}

void stripe_array::flush_scratch()
{
    // No cursor or mapping can survive a cut before this barrier.
    // Leave ordinary dirty marks alone, including concurrent writes.
    io::batch batch(store_.io());
    for (auto& member : devices_)
    {
        batch.add(store_.io().queue_for(member), io::opcode::flush);
    }
    batch.run();
}

void stripe_array::verify_scratch(const zone_mapping& source, std::uint32_t band, std::size_t first, std::size_t end)
{
    const auto copy = band_view(source, band);
    auto from = read_run(source, first, end);
    auto to = read_run(copy, first, end, true);
    for (auto stripe = first; stripe < end; ++stripe)
    {
        const auto sums = stripe_checksums(source, stripe);
        require(
            read_stripe(copy, stripe, true, UINT32_MAX, sums, {}, &to)
                == read_stripe(source, stripe, false, UINT32_MAX, sums, {}, &from),
            errc::corrupt,
            "native remap verification failed"
        );
    }
}

void stripe_array::close_retained_band()
{
    if (sync_->retained == no_band)
    {
        return;
    }
    const std::scoped_lock lock(sync_->retention);
    require_live();
    const auto band = sync_->retained.load();
    if (band != no_band)
    {
        try
        {
            manage_band(devices_, band, zone_op::close);
            sync_->retained = no_band;
        }
        catch (...)
        {
            poison();
            throw;
        }
    }
}

void stripe_array::manage_band(
    const std::vector<std::shared_ptr<zoned_device>>& devices,
    std::uint32_t band,
    zone_op op
)
{
    const auto code = op == zone_op::reset    ? io::opcode::zone_reset
                      : op == zone_op::finish ? io::opcode::zone_finish
                      : op == zone_op::close  ? io::opcode::zone_close
                                              : io::opcode::zone_open;
    io::batch batch(store_.io());
    for (const auto& d : devices)
    {
        if (d)
        {
            batch.add(store_.io().queue_for(d), code, band);
        }
    }
    auto start = std::chrono::steady_clock::now();
    if (op == zone_op::close)
    {
        const io::path_timing::scope timing(io::path_timing::phase::close);
        batch.run();
    }
    else
    {
        batch.run();
    }
    if (op == zone_op::reset && !devices.empty())
    {
        auto elapsed = std::chrono::steady_clock::now() - start;
        const std::scoped_lock lock(sync_->pending);
        ++sync_->stats.inline_resets;
        sync_->stats.inline_reset_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
    }
}

// Resets only bands that rule B1 allows: owned by neither the live nor the durable state, and
// unpinned. Then reconciles the finish and open state of owned bands. It runs inside a foreground
// request without L4 as well as in exclusive sections, so every band it acts on is pinned first: a
// band to reset is claimed once (B1 checked and pinned atomically under L6) and reset on every member
// that holds anything in it, as the members report it after the claim, before the pin is dropped; a
// band to finish is pinned and must still belong to its zone. Zones are read under their locks.
bool stripe_array::reclaim(bool one_operation, std::uint32_t keep_open)
{
    bool changed = false;
    // For this pass only, keep the union of nonempty bands and the
    // member mask needed for CLOSE. The native roster has at most ten
    // members. A RESET still consults every member after its B1 claim.
    std::vector<reclaim_observation> inventory(physical_zones_);
    for (std::uint32_t member = 0; member < devices_.size(); ++member)
    {
        devices_[member]->merge_inventory(inventory, 1U << member);
    }
    for (std::uint32_t band = 0; band < physical_zones_; ++band)
    {
        // A band is reclaimable only once the transaction releasing it is durable, that is, once
        // every replica's FUA write has completed, never merely been submitted: the durable owners
        // change only after the commit has reaped them all (B1, 7.2).
        if (!inventory[band].present || !bands_.claim(band))
        {
            continue;
        }
        try
        {
            test_point("reclaim.claimed", band);
            // The pre-claim reports may be stale: another reclaim may have reset the band, and an
            // owner written and released it, since. The pinned, unowned band cannot change now.
            std::vector<std::shared_ptr<zoned_device>> holding;
            for (const auto& d : devices_)
            {
                const auto physical = d->report_zone(band);
                if (physical.wp != 0 || physical.state != zone_state::empty)
                {
                    holding.push_back(d);
                }
            }
            manage_band(holding, band, zone_op::reset);
        }
        catch (...)
        {
            bands_.unpin(band);
            throw;
        }
        bands_.unpin(band);
        changed = true;
        if (one_operation)
        {
            return true;
        }
    }
    // A committed finish can precede a crash in the physical finish loop.
    for (std::uint32_t index = 0; index < zone_count_; ++index)
    {
        std::uint32_t band = no_band;
        zone_state logical = zone_state::empty;
        std::uint64_t generation = 0;
        {
            const std::scoped_lock lock(*zones_[index].lock);
            const auto& r = zones_[index];
            band = r.current.band;
            logical = r.current.state;
            generation = r.current.generation;
            // V9 can have tens of thousands of already finished zones.
            // A positive match needs no pin. A miss still rechecks after
            // pinning, including the generation and membership epoch.
            if (format_version_ == native_format_version_v9 && logical == zone_state::full && r.finished_band == band
                && r.finished_generation == generation && r.finished_epoch == sync_->band_epoch)
            {
                continue;
            }
        }
        if (band == no_band)
        {
            continue;
        }
        std::vector<std::shared_ptr<zoned_device>> targets;
        if (logical == zone_state::full)
        {
            test_point("reclaim.finishing", band);
            // Pinned, then still this zone's full band of the same generation: a band reset and
            // allocated again since, even to the same zone, is never finished. The pin keeps it from
            // being reclaimed or allocated until the finish is done.
            const band_pin pin(bands_, band);
            {
                const std::scoped_lock lock(*zones_[index].lock);
                const auto& r = zones_[index];
                const auto& z = r.current;
                // A band found finished on every member before needs no report again (S1-12b).
                if (z.band != band || z.state != zone_state::full || z.generation != generation
                    || (r.finished_band == band && r.finished_generation == generation
                        && r.finished_epoch == sync_->band_epoch))
                {
                    continue;
                }
            }
            for (std::uint32_t member = 0; member < devices_.size(); ++member)
            {
                const bool pending = rebuild_ && rebuild_->targets.contains(member) && !rebuild_->done[index];
                if (!pending && devices_[member]->report_zone(band).state != zone_state::full)
                {
                    targets.push_back(devices_[member]);
                }
            }
            if (!targets.empty())
            {
                manage_band(targets, band, zone_op::finish);
            }
            if (!rebuild_)
            {
                const std::scoped_lock lock(*zones_[index].lock);
                auto& r = zones_[index];
                if (r.current.band == band && r.current.generation == generation)
                {
                    r.finished_band = band;
                    r.finished_generation = generation;
                    r.finished_epoch = sync_->band_epoch;
                }
            }
        }
        // A pinned band has a write or copy in progress; its owner closes it.
        else if (band != keep_open && !bands_.pinned(band))
        {
            for (std::uint32_t member = 0; member < devices_.size(); ++member)
            {
                if (inventory[band].open & (1U << member))
                {
                    targets.push_back(devices_[member]);
                }
            }
            if (!targets.empty())
            {
                manage_band(targets, band, zone_op::close);
            }
        }
        if (!targets.empty())
        {
            changed = true;
            if (one_operation)
            {
                return true;
            }
        }
    }
    return changed;
}

bool stripe_array::band_aligned(const zone_mapping& zone) const
{
    const auto expected = checked_mul(stripe_count(zone), unit_);
    bool aligned = zone.band != no_band;
    for (std::size_t i = 0; aligned && i < devices_.size(); ++i)
    {
        const auto physical = devices_[i]->report_zone(zone.band);
        aligned = physical.wp == expected && physical.state != zone_state::full;
    }
    return aligned;
}

void stripe_array::reset_stale(std::uint32_t band)
{
    // A free band is empty on every member (reclaim resets all of them before it unpins), but a crash or an
    // interrupted reclaim may leave one behind: nothing references the band, so it is reset here before
    // anything is written to it.
    std::vector<std::shared_ptr<zoned_device>> stale;
    for (const auto& d : devices_)
    {
        const auto physical = d->report_zone(band);
        if (physical.wp != 0 || physical.state != zone_state::empty)
        {
            stale.push_back(d);
        }
    }
    if (!stale.empty())
    {
        manage_band(stale, band, zone_op::reset);
    }
}

std::uint32_t stripe_array::ensure_band(std::uint32_t index, const zone_mapping& zone)
{
    // Interrupted reset/copy can leave unreferenced open or active zones even
    // when this particular band's pointer is aligned. Release their resources.
    reclaim(false, zone.band);
    if (zone.band != no_band)
    {
        if (band_aligned(zone))
        {
            return zone.band;
        }
        // A remap (5.4): the remap job copies the zone with no lock held, and the write waits for it (S1-13).
        const std::scoped_lock lock(*zones_[index].lock);
        mark_remap(index);
        return no_band;
    }
    // A first band holds nothing to copy. It is the zone's from its allocation (live owner), and the commit
    // after the write makes it durable (5.4): a crash before that leaves it unowned, so a writable assembly
    // reclaims it (B1). No commit stalls the zone's first stripes (S1-12a).
    const std::scoped_lock commit(sync_->commit);
    const std::unique_lock state(sync_->state);
    require_live();
    reclaim();
    const auto band = allocate_band(index);
    {
        const band_pin target(bands_, band);
        reset_stale(band);
    }
    install_band(index, band, index);
    return band;
}

void stripe_array::remap(std::uint32_t index, std::unique_lock<ranked_shared_mutex>& state)
{
    const auto original = snapshot(index);
    const auto band = original.band;
    // The drained array may hold a background remap between its quanta: its spare goes back first.
    abandon_remap();
    reclaim();
    // Foreground remapping has priority over speculative background copying.
    // Abandoning an uncommitted scratch band cannot change logical contents.
    drop_scratch();
    reclaim();
    const auto spare = value_or_throw(bands_.allocate(band_allocator::purpose::spare, index));
    {
        const band_pin source(bands_, band);
        const band_pin target(bands_, spare);
        reset_stale(spare);
        const auto units = relocation_units(max_io);
        const auto count = stripe_count(original);
        for (std::size_t first = 0; first < count; first += units)
        {
            write_scratch(spare, first, copy_run(original, first, std::min(count, first + units), false));
        }
        flush_scratch();
        for (std::size_t first = 0; first < count; first += units)
        {
            verify_scratch(original, spare, first, std::min(count, first + units));
        }
        manage_band(devices_, spare, zone_op::close);
    }
    // The old band stays durably owned until this commit (B1). The new one matches the members.
    install_band(index, spare, index);
    {
        const std::scoped_lock lock(*zones_[index].lock);
        unmark_remap(index);
    }
    commit_captured(state, true);
    reclaim();
}

stripe_array::write_ticket*& stripe_array::own_tickets() noexcept
{
    thread_local write_ticket* own = nullptr;
    return own;
}

bool stripe_array::owns_tickets() const noexcept
{
    for (const auto* t = own_tickets(); t != nullptr; t = t->next_own)
    {
        if (&t->array == this)
        {
            return true;
        }
    }
    return false;
}

void stripe_array::reserve_budget(std::uint64_t bytes, std::uint32_t slots)
{
    auto& s = *sync_;
    std::unique_lock lock(s.pending);
    bool waited = false;
    for (;;)
    {
        // The batches its pressure path submitted end with it on a poisoned array.
        if (poisoned_)
        {
            lock.unlock();
            require_live_own();
        }
        // A request larger than a whole budget still runs, alone.
        const auto fits = [&]
        {
            return (s.tickets == 0 || s.tickets + slots <= options_.queue_depth)
                   && (s.buffered == 0 || s.buffered + bytes <= options_.writeback_bytes);
        };
        const bool journal = s.journal_bytes < options_.commit_hard_bytes || s.completed == s.durable;
        if (fits() && journal)
        {
            s.tickets += slots;
            s.buffered += bytes;
            s.stats.budget_waits += waited ? 1 : 0;
            return;
        }
        waited = true;
        const bool staged = s.staged != 0 && !fits();
        const auto target = s.completed;
        lock.unlock();
        if (!journal)
        {
            // Nobody waits for a thread that waits for them: the thread's own writes complete first. Then
            // a commit empties the pending journal state; inline mode runs it on this thread.
            while (progress(true))
            {
            }
            commit_round(target);
        }
        else if (progress(true))
        {
            // The thread's own writes, its batches included, ended or moved: that may free enough.
        }
        else if (staged)
        {
            // Write-back pressure: staged batches are written (this thread owns them) to free their budget.
            // Only once the thread has nothing in flight of its own, so open batches are not cut short.
            submit_staged(UINT64_MAX, nullptr);
        }
        else
        {
            // Staged batches may have taken the budget since it was read: then the pressure path runs.
            lock.lock();
            if (!fits() && s.staged == 0 && !poisoned_)
            {
                s.changed.wait(lock);
            }
            continue;
        }
        lock.lock();
    }
}

void stripe_array::submit_write(
    std::uint32_t index,
    std::uint64_t relative,
    std::span<const std::uint8_t> bytes,
    const std::shared_ptr<void>& lease,
    const index_update* update,
    stripe_verification verification,
    bool fua,
    std::uint64_t base,
    volume_request& owner,
    bool finish
)
{
    const io::path_timing::scope timing(io::path_timing::phase::submit);
    // The first write to a zone waiting for its recovery remap raises its priority and waits (5.4, S1-13).
    while (!try_submit_write(index, relative, bytes, lease, update, verification, fua, base, owner, finish))
    {
        await_remap(index);
    }
}

bool stripe_array::try_submit_write(
    std::uint32_t index,
    std::uint64_t relative,
    std::span<const std::uint8_t> bytes,
    const std::shared_ptr<void>& lease,
    const index_update* update,
    stripe_verification verification,
    bool fua,
    std::uint64_t base,
    volume_request& owner,
    bool finish
)
{
    const auto stripe_size = stripe_bytes();
    const auto members = devices_.size();
    const auto [most, slots, held] = ticket_budget(bytes.size(), stripe_size, unit_, members);
    // Staging (5.2 step 3): not for FUA writes or index changes (J3), nor in the D8 build.
    const auto batch = update == nullptr && !fua ? batch_bytes() : 0;
    reserve_budget(held, slots);
    auto t = std::make_unique<write_ticket>(*this, &owner);
    t->budget = held;
    t->slots = slots;
    try
    {
        operation::enter(*this);
        // A fixed LBA cannot seal a stripe if the write ends before
        // its boundary. Admission still checks the actual write pointer.
        // An append with unknown position needs the worst-case buffers.
        const bool seal =
            relative == UINT64_MAX || bytes.size() >= stripe_size - relative * geometry_.block_size % stripe_size;
        for (std::size_t m = 0; m < members && most && seal && batch == 0; ++m)
        {
            t->runs.push_back(sync_->runs.acquire(most));
        }
    }
    catch (...)
    {
        release_budget(held, slots);
        throw;
    }
    t->zone = index;
    t->base = base;
    t->update = update;
    t->verification = verification;
    t->fua = fua;
    t->finish = finish;
    std::shared_lock state(sync_->state, std::defer_lock);
    std::unique_lock<ranked_mutex> zone;
    bool queued = false;
    bool new_tail = false;
    bool staged = false; // completed into staging: ends after the try, with nothing left to fail
    stage_transfer transfer;
    prefetch_set staged_keys; // the checksum pages its batch's installation will stage
    std::uint32_t lent = 0;   // of its queue_depth slots, those its batch keeps for its member writes
    try
    {
        state.lock();
        require_live();
        require(can_write() && checksum_ready(), errc::read_only, "native array is read-only");
        require(
            !bytes.empty()
                && (update ? bytes.size() <= indexed_write_limit(stripe_bytes())
                                 || single_append_ticket(*update, bytes.size())
                           : bytes.size() <= stripe_write_limit(verification))
                && bytes.size() % geometry_.block_size == 0,
            errc::invalid,
            "invalid native write size"
        );
        require(index < zone_count_, errc::bounds, "native write out of bounds");
        authorize_zone(index, lease);
        // Implicit open and active slots are already charged at admission.
        // Keep the recovery margin on devices with finite physical budgets.
        // Only the submitted bytes count toward the minimum. A tail
        // from a previous ticket cannot qualify a short staging pack.
        const bool packed_stripe = update && update->packed_writeback && bytes.size() >= stripe_size;
        const bool pipeline =
            update && update->defer_band_close && update->pipeline && (bytes.size() >= max_io || packed_stripe);
        t->defer_close =
            (pipeline || (checkpoint_only_ && batch)) && lease && !fua && verification == stripe_verification::on_read
            && !per_request_durability && format_version_ == native_format_version_v9 && !rebuild_ && !maintenance_
            && std::ranges::count_if(volume_leases_, [](const auto& entry) { return !entry.second.expired(); }) == 1
            && (!geometry_.max_open || journal_.logical_max_open < geometry_.max_open)
            && (!geometry_.max_active || journal_.logical_max_active < geometry_.max_active);
        std::unique_lock handoff(sync_->retention, std::defer_lock);
        auto& r = zones_[index];
        zone = std::unique_lock(*r.lock);
        for (;;)
        {
            // Admission (5.2) waits while the zone is busy, then validates against the state every
            // admitted write leaves: the last ticket's, or the completed one.
            wait_idle(state, zone, index);
            // The job could not copy the zone: its writes fail until a reset (5.4, S1-13).
            require(!r.needs_remap || !r.remap_failed, r.remap_error, "native zone remap failed; reset the zone");
            if (r.needs_remap)
            {
                // Not admitted: the zone's remap comes first, waited for outside this operation (S1-13).
                zone.unlock();
                state.unlock();
                release_budget(held, slots);
                operation::leave(*sync_);
                return false;
            }
            const auto* last = r.last;
            const auto sealed = last ? last->first + last->sums.size() : r.current.sealed;
            const auto& tail = last ? last->tail : r.current.tail();
            const auto from = last ? last->state_after : r.current.state;
            const auto wp = from == zone_state::full ? capacity_blocks()
                                                     : (sealed * stripe_size + tail.size()) / geometry_.block_size;
            const auto at = relative == UINT64_MAX ? wp : relative;
            require(from != zone_state::full, errc::invalid, "cannot append to a full native zone");
            require(at == wp, errc::invalid, "native write pointer mismatch");
            require(
                at <= capacity_blocks() && bytes.size() / geometry_.block_size <= capacity_blocks() - at,
                errc::bounds,
                "native write exceeds zone capacity"
            );
            const auto full = (tail.size() + bytes.size()) / stripe_size;
            // A prior ticket can only retain this band under this same
            // zone lock. Hand its CLOSE to a contiguous physical write,
            // or release both locks before waiting and then revalidate.
            if (sync_->retained != no_band)
            {
                if (!t->defer_close || !full || r.current.band == no_band || r.ready_band != r.current.band
                    || r.ready_epoch != sync_->band_epoch || !handoff.try_lock() || sync_->retained != r.current.band)
                {
                    if (handoff.owns_lock())
                    {
                        handoff.unlock();
                    }
                    zone.unlock();
                    state.unlock();
                    close_retained_band();
                    state.lock();
                    zone.lock();
                    require_live();
                    continue;
                }
            }
            if (full != 0
                && (r.current.band == no_band || r.ready_band != r.current.band || r.ready_epoch != sync_->band_epoch))
            {
                // The first stripes on this band since assembly, a reset or a job: with the zone busy and
                // its writes drained, check the members' pointers or remap (5.4), then admit again.
                r.busy = true;
                zone.unlock();
                state.unlock();
                try
                {
                    drain_zone(index);
                    const auto band = ensure_band(index, snapshot(index));
                    const std::scoped_lock lock(*r.lock);
                    r.ready_band = band;
                    r.ready_epoch = sync_->band_epoch;
                }
                catch (...)
                {
                    poison();
                    clear_busy(index);
                    throw;
                }
                clear_busy(index);
                state.lock();
                zone.lock();
                require_live();
                continue;
            }
            const auto state_after = at + bytes.size() / geometry_.block_size == capacity_blocks() ? zone_state::full
                                     : from == zone_state::explicit_open ? zone_state::explicit_open
                                                                         : zone_state::implicit_open;
            if ((tail.size() + bytes.size()) % stripe_size)
            {
                new_tail = reserve_tail(r);
            }
            admit_state(from, state_after);
            t->relative = at;
            t->first = sealed;
            t->state_after = state_after;
            break;
        }
        // Encoded under the zone's lock, from the tail every admitted write leaves.
        const auto& tail = r.last ? r.last->tail : r.current.tail();
        const auto carried = tail.size();
        const auto total = carried + bytes.size();
        const auto full = total / stripe_size;
        // No member I/O, earlier ticket or scratch transfer. Try the
        // resident map edit under the locks already held. A cold or full
        // overlay has changed nothing and takes the ordinary retry path.
        if (update && !finish && !full && !r.first && !spool_)
        {
            const io::path_timing::scope timing(io::path_timing::phase::install);
            queued = true; // as for a staged tail, failure now poisons
            if (install(*t, deferred_source::resident, transfer, bytes) == staged::applied)
            {
                {
                    const std::scoped_lock lock(sync_->pending);
                    ++sync_->stats.inline_tails;
                }
                zone.unlock();
                state.unlock();
                end_tickets(t.release());
                return true;
            }
            queued = false;
        }
        // Only the first stripe can cross the boundary between a prior
        // tail and this request. Keep that fragment independent of r.last.
        byte_buffer joined;
        if (carried)
        {
            const auto prefix = bytes.first(std::min<std::size_t>(stripe_size - carried, bytes.size()));
            joined.reserve(carried + prefix.size());
            joined.insert(joined.end(), tail.begin(), tail.end());
            joined.insert(joined.end(), prefix.begin(), prefix.end());
        }
        const auto stripe_at = [&](std::size_t index) -> std::span<const std::uint8_t>
        {
            if (!index && carried)
            {
                return joined;
            }
            return bytes.subspan(index * stripe_size - carried, stripe_size);
        };
        const auto save_tail = [&](byte_buffer& out)
        {
            if (!full && carried)
            {
                out = std::move(joined);
                return;
            }
            const auto suffix = bytes.last(total % stripe_size);
            out.assign(suffix.begin(), suffix.end());
        };
        if (spool_ && full)
        {
            const std::scoped_lock lock(sync_->pending);
            sync_->stats.stripe_bypass_bytes += full * stripe_size - carried;
        }
        const auto& config = store_.config();
        const auto k = config.data_members();
        const bool mirror = config.layout == raid_layout::mirror || config.layout == raid_layout::raid10;
        const bool overlap =
            batch == 0 && t->defer_close && bytes.size() >= max_io && full && config.layout != raid_layout::stripe;
        // The shards of `full` stripes into `runs` from stripe `at` of the runs on, their CRCs into `sums`.
        auto encode = [&](std::vector<io::buffer>& runs, std::size_t at, std::vector<std::vector<std::uint32_t>>& sums)
        {
            for (auto& run : runs)
            {
                run.resize((at + full) * unit_);
            }
            const auto first = sums.size();
            if (store_.config().layout == raid_layout::stripe)
            {
                sums.resize(first + full, std::vector<std::uint32_t>(members));
                auto gather = [&](zoned_device&, std::size_t member)
                {
                    for (std::size_t i = 0; i < full; ++i)
                    {
                        auto shard = stripe_at(i).subspan(member * unit_, unit_);
                        sums[first + i][member] = crc32c(shard);
                        std::ranges::copy(
                            shard,
                            runs[member].span().begin() + static_cast<std::ptrdiff_t>((at + i) * unit_)
                        );
                    }
                };
                if (total >= 8_MiB)
                {
                    member_phase(devices_, gather);
                }
                else
                {
                    for (std::size_t i = 0; i < members && full != 0; ++i)
                    {
                        gather(*devices_[i], i);
                    }
                }
                return;
            }
            // Encode into the reserved member buffers. Only the synchronous
            // encoder borrows the input. The ticket still owns all I/O bytes.
            std::array<std::span<const std::uint8_t>, 10> data{};
            for (std::size_t i = 0; i < full; ++i)
            {
                const auto stripe = stripe_at(i);
                auto& crcs = sums.emplace_back(members);
                auto output = [&](std::uint32_t member)
                { return runs[member].span().subspan((at + i) * unit_, unit_); };
                for (std::uint32_t j = 0; j < k; ++j)
                {
                    data[j] = stripe.subspan(std::size_t{j} * unit_, unit_);
                    const auto member = physical_slot(t->first + i, j);
                    if (!overlap)
                    {
                        crcs[member] = crc32c(data[j]);
                    }
                    std::ranges::copy(data[j], output(member).begin());
                    if (mirror)
                    {
                        const auto copy = physical_slot(t->first + i, j + k);
                        crcs[copy] = crcs[member];
                        std::ranges::copy(data[j], output(copy).begin());
                    }
                }
                if (!mirror)
                {
                    const auto p = physical_slot(t->first + i, k);
                    const bool dual = config.layout == raid_layout::raid6;
                    const auto q = dual ? physical_slot(t->first + i, k + 1) : p;
                    gf_parity(std::span(data).first(k), output(p), dual ? output(q) : std::span<std::uint8_t>{});
                    crcs[p] = crc32c(output(p));
                    if (dual)
                    {
                        crcs[q] = crc32c(output(q));
                    }
                }
            }
        };
        if (batch != 0)
        {
            // Staged (5.2 steps 3-4): the request completes now, in RAM. Its stripes join the zone's open
            // batch, or a new one, which a FLUSH, FUA, drain, size or a full zone writes later. A tail-only
            // request completes in the installed state itself when nothing precedes it.
            queued = true;
            auto& keys = staged_keys;
            auto* b = r.staged_batch();
            // At most as many stripes as one write may seal, so an installation stays within its bounds.
            const auto stripes = std::clamp<std::uint64_t>(batch / stripe_size, 1, paged_index::max_contiguous_changes);
            if (b != nullptr && full != 0 && b->sums.size() + full > std::max<std::uint64_t>(stripes, full))
            {
                submit_batch(*b);
                b = nullptr;
            }
            std::uint64_t completion = 0;
            if (b == nullptr && r.first == nullptr && full == 0)
            {
                t->first = r.current.sealed;
                save_tail(t->tail);
                (void)install(*t, deferred_source::resident, transfer);
                completion = t->completion;
            }
            else
            {
                if (b == nullptr)
                {
                    auto fresh = std::make_unique<write_ticket>(*this, nullptr);
                    fresh->batch = true;
                    fresh->slots = 0; // grows with its stripes, from the slots of the requests it holds
                    fresh->state = write_ticket::phase::staged;
                    fresh->zone = index;
                    fresh->first = t->first;
                    fresh->staged_at = std::chrono::steady_clock::now();
                    fresh->verification = verification;
                    if (format_version_ == native_format_version_v9)
                    {
                        const std::scoped_lock lock(sync_->pending);
                        sync_->batch_zones.insert(index);
                    }
                    b = fresh.release();
                    (r.last ? r.last->next : r.first) = b;
                    r.last = b;
                }
                const auto need = (b->sums.size() + full) * unit_;
                // The pool may hand out larger buffers: the smallest member's capacity is what is left.
                auto have = b->runs.empty() ? std::size_t{0} : b->runs.front().capacity();
                for (const auto& run : b->runs)
                {
                    have = std::min(have, run.capacity());
                }
                if (full != 0 && (b->runs.empty() || need > have))
                {
                    // The buffers grow by doubling, up to the batch size, so they hold at most twice what was
                    // staged; they count against writeback_bytes from now on, without waiting under the zone's
                    // lock: the next admission waits for them, or writes the batches (7.3).
                    const auto size = std::max<std::size_t>(need, std::min<std::size_t>(2 * have, stripes * unit_));
                    std::uint64_t old_charge = 0;
                    for (const auto& run : b->runs)
                    {
                        old_charge += run.capacity();
                    }
                    std::uint64_t charge = 0;
                    for (std::size_t m = 0; m < members; ++m)
                    {
                        auto grown = sync_->runs.acquire(size);
                        if (m < b->runs.size())
                        {
                            std::ranges::copy(b->runs[m].span(), grown.span().begin());
                            sync_->runs.release(std::exchange(b->runs[m], std::move(grown)));
                        }
                        else
                        {
                            b->runs.push_back(std::move(grown));
                        }
                        charge += b->runs[m].capacity();
                    }
                    charge -= old_charge;
                    b->budget += charge;
                    const std::scoped_lock lock(sync_->pending);
                    if (sync_->staged == 0 && sync_->threaded)
                    {
                        sync_->changed.notify_all(); // the commit thread's staging timer starts
                    }
                    sync_->buffered += charge;
                    sync_->staged += charge;
                }
                const auto added = b->sums.size();
                if (full != 0)
                {
                    encode(b->runs, added, b->sums);
                    // The batch keeps a queue_depth slot per piece of its member runs (7.3), taken from the
                    // slots this request reserved before any lock: its stripes never add more pieces than
                    // its own would have.
                    const auto pieces =
                        static_cast<std::uint32_t>((b->sums.size() * unit_ + member_transfer - 1) / member_transfer);
                    if (pieces > b->slots)
                    {
                        lent = std::min(pieces - b->slots, slots);
                        b->slots += lent;
                    }
                }
                save_tail(b->tail);
                b->state_after = t->state_after;
                // Logged appends have one leased stream. Its staged
                // successor now owns the CLOSE, even if a barrier
                // forces the batch before it fills.
                b->defer_close = t->defer_close && b->verification == stripe_verification::on_read
                                 && b->sums.size() * stripe_size >= max_io;
                if (handoff.owns_lock())
                {
                    sync_->retained = no_band;
                    handoff.unlock();
                }
                if (verification == stripe_verification::on_commit)
                {
                    b->verification = verification;
                }
                completion = complete(0, true);
                // The batch's tag: the oldest completion among the requests and the tail bytes it holds.
                b->tag = std::min({b->tag, completion, full != 0 ? r.tail_oldest : UINT64_MAX});
                if (full != 0)
                {
                    r.tail_oldest = UINT64_MAX;
                    std::vector<std::uint32_t> flat;
                    for (auto i = added; i < b->sums.size(); ++i)
                    {
                        flat.insert(flat.end(), b->sums[i].begin(), b->sums[i].end());
                    }
                    keys.checksums = checksum_changes(index, b->first + added, flat);
                }
                if (b->sums.size() >= stripes || b->state_after == zone_state::full)
                {
                    submit_batch(*b);
                }
            }
            if (total % stripe_size)
            {
                r.tail_oldest = std::min(r.tail_oldest, completion);
            }
            {
                const std::scoped_lock lock(sync_->pending);
                ++sync_->stats.staged;
            }
            staged = true;
            owner.result_lba = base + t->relative;
            zone.unlock();
            state.unlock();
            transfer.send();
            t.reset();
        }
        else
        {
            // Not staged: a staged batch is written first, so this ticket installs after it.
            if (auto* b = r.staged_batch())
            {
                submit_batch(*b);
            }
            encode(t->runs, 0, t->sums);
            save_tail(t->tail);
            if (full != 0)
            {
                r.tail_oldest = UINT64_MAX; // the tail it sealed is in its stripes; its own completes at install
            }
            {
                const std::scoped_lock lock(sync_->pending);
                sync_->stats.pipelined += r.first != nullptr ? 1 : 0;
            }
            // Issued first: it changes nothing when it fails. Queued: from here on a failure poisons the
            // array (5.1).
            issue(*t);
            if (handoff.owns_lock())
            {
                sync_->retained = no_band;
                handoff.unlock();
            }
            (r.last ? r.last->next : r.first) = t.get();
            r.last = t.get();
            queued = true;
            auto* ticket = t.release();
            if (overlap)
            {
                // The queues only read ticket-owned runs. Hash the original
                // input and private joined prefix while those writes run.
                // Parity was hashed before submission. The owner has not
                // reaped yet, and L5 excludes installation until all sums
                // are ready. No caller span escapes admission.
                for (std::size_t i = 0; i < full; ++i)
                {
                    const auto stripe = stripe_at(i);
                    auto& sums = ticket->sums[i];
                    for (std::uint32_t j = 0; j < k; ++j)
                    {
                        const auto crc = crc32c(stripe.subspan(std::size_t{j} * unit_, unit_));
                        sums[physical_slot(ticket->first + i, j)] = crc;
                        if (mirror)
                        {
                            sums[physical_slot(ticket->first + i, j + k)] = crc;
                        }
                    }
                }
            }
            auto keys = prefetch_keys(*ticket);
            zone.unlock();
            state.unlock();
            // Cold index pages are read now, with no zone lock, not at installation (R4, S1-12a).
            prefetch(keys);
        }
    }
    catch (...)
    {
        if (queued && t)
        {
            // An inline installation can fail after staging the map.
            // Fence the array before another thread can capture it.
            poisoned_ = true;
        }
        if (new_tail && !queued)
        {
            release_tail(zones_[index]);
        }
        if (zone.owns_lock())
        {
            zone.unlock();
        }
        if (state.owns_lock())
        {
            state.unlock();
        }
        if (queued)
        {
            // Nothing of the thread stays in flight, nothing installs after its tickets, and they end
            // before the caller's request does.
            store_.io().abandon_all();
            poison();
            abandon_own();
            if (t)
            {
                // A staged request ends here: its ticket was never queued.
                release_budget(held, slots - lent);
                operation::leave(*sync_);
            }
            throw;
        }
        // Not admitted: nothing changed.
        release_budget(held, slots);
        operation::leave(*sync_);
        throw;
    }
    if (staged)
    {
        // Completed into staging. Its bytes are released whole, as its batch's buffers carry their own
        // charge, and its slots but those its batch keeps (7.3).
        release_budget(held, slots - lent);
        operation::leave(*sync_);
        // Cold index pages are read now, with no zone lock, not at installation (R4).
        prefetch(staged_keys);
        owner.result = {};
        owner.completed = true;
        if (owner.done != nullptr)
        {
            owner.done(owner);
        }
    }
    return true;
}

void stripe_array::issue(write_ticket& t)
{
    // What can fail comes first, so a failure leaves the ticket as it was: not the thread's, nothing
    // submitted.
    const auto full = t.sums.size();
    const auto members = devices_.size();
    const auto run = full * unit_;
    // Same-band writes are serialized until completion. Let the kernel split a
    // contiguous run on capable members instead of inserting a userspace wait
    // every 2 MiB. Admission still charges one slot per 2 MiB. Use one common
    // size for the ticket so progress() can identify the member of each piece.
    auto transfer = member_transfer;
    if (run > transfer)
    {
        transfer = std::min(run, max_member_run);
        for (const auto& device : devices_)
        {
            transfer = std::min(transfer, device->queued_write_bytes());
        }
    }
    const auto band = zones_[t.zone].current.band;
    const auto pieces = (run + transfer - 1) / transfer;
    band_pin pin;
    std::vector<io::request> requests;
    std::vector<io::queue*> queues;
    std::uint64_t offset = 0;
    if (full != 0)
    {
        offset = checked_add(
            checked_mul(band, checked_mul(geometry_.zone_blocks, geometry_.block_size)),
            checked_mul(t.first, unit_)
        );
        requests.resize(members * pieces);
        queues.reserve(members);
        for (std::size_t m = 0; m < members; ++m)
        {
            queues.push_back(&store_.io().queue_for(devices_[m]));
        }
        pin = band_pin(bands_, band);
    }
    // The thread's list keeps submission order, so its writes finish in zone order.
    auto** end = &own_tickets();
    while (*end != nullptr)
    {
        end = &(*end)->next_own;
    }
    *end = &t;
    if (full == 0)
    {
        t.state = write_ticket::phase::written;
        return;
    }
    // Into the members' volatile caches, in zone order; the next commit's barrier makes them durable (J1).
    // Submission never blocks (7.1).
    t.band = band;
    t.pin = std::move(pin);
    t.offset = offset;
    t.pieces = pieces;
    t.requests = std::move(requests);
    t.outstanding = static_cast<std::uint32_t>(t.requests.size());
    t.state = write_ticket::phase::writing;
    {
        const std::scoped_lock lock(sync_->pending);
        sync_->member_writes += t.requests.size();
        sync_->stats.peak_member_writes =
            std::max<std::uint64_t>(sync_->stats.peak_member_writes, sync_->member_writes / members);
    }
    for (std::size_t j = 0; j < t.requests.size(); ++j)
    {
        const auto m = j / pieces;
        const auto at = j % pieces * transfer;
        auto& q = t.requests[j];
        q.op = io::opcode::write;
        q.offset = offset + at;
        q.data = t.runs[m].span().subspan(at, std::min(transfer, run - at));
        q.done = &write_ticket::written;
        q.context = &t;
        queues[m]->submit(q);
    }
}

void stripe_array::submit_batch(write_ticket& b)
{
    // A failure leaves it staged. A written batch holds an operation like a request in flight, so jobs wait
    // for it (J5a); jobs recheck that none is left before they start, whoever submitted it.
    issue(b);
    const std::scoped_lock lock(sync_->pending);
    ++sync_->operations;
    sync_->staged -= b.budget;
    ++sync_->stats.batches;
}

void stripe_array::require_live_own()
{
    if (poisoned_)
    {
        // The thread's own tickets end, failed, before it throws: nobody else can end them (7.1).
        try
        {
            while (progress(true))
            {
            }
        }
        catch (...)
        {
            (void)0; // progress abandoned them
        }
        require_live();
    }
}

void stripe_array::submit_staged(
    std::uint64_t target,
    std::map<std::uint32_t, std::uint8_t>* rounds,
    std::chrono::steady_clock::time_point before
)
{
    try
    {
        const std::shared_lock state(sync_->state);
        // Snapshot only candidate IDs under L8, never take L5 under it.
        // A racing admission after this snapshot is checked again by
        // covered_cut under exclusive L4 before durability advances.
        std::vector<std::uint32_t> active;
        const bool sparse = format_version_ == native_format_version_v9;
        if (sparse)
        {
            const std::scoped_lock lock(sync_->pending);
            active.assign(sync_->batch_zones.begin(), sync_->batch_zones.end());
        }
        const auto count = sparse ? active.size() : zone_count_;
        for (std::uint32_t pos = 0; pos < count && !poisoned_; ++pos)
        {
            const auto i = sparse ? active[pos] : pos;
            auto& r = zones_[i];
            const std::scoped_lock zone(*r.lock);
            if (rounds != nullptr && r.oldest_unrepresented() <= target)
            {
                ++(*rounds)[i];
            }
            auto* b = r.staged_batch();
            // The timer writes only a batch that heads its FIFO: its writer then waits for its own I/O
            // alone, never for another thread's ticket ahead of it, whose owner may be waiting for the commit
            // thread (S1-12b review). A batch behind one waits for the next check.
            const bool timed = before != std::chrono::steady_clock::time_point::max();
            if (b != nullptr && b->tag <= target && b->staged_at <= before && (!timed || r.first == b))
            {
                if (rounds != nullptr || timed)
                {
                    const std::scoped_lock lock(sync_->pending);
                    ++(rounds != nullptr ? sync_->stats.forced : sync_->stats.timed);
                }
                submit_batch(*b);
            }
        }
    }
    catch (...)
    {
        // As a failed admission (5.1): the batches this thread submitted end, and the array is poisoned.
        store_.io().abandon_all();
        poison();
        abandon_own();
        throw;
    }
}

void stripe_array::wait_batches(std::uint32_t index, std::uint64_t target)
{
    auto pending = [&](const zone_runtime& r)
    {
        for (const auto* t = r.first; t != nullptr; t = t->next)
        {
            if (t->batch && t->state != write_ticket::phase::staged && t->tag <= target)
            {
                return true;
            }
        }
        return false;
    };
    for (;;)
    {
        {
            const std::shared_lock state(sync_->state);
            require_live();
            const auto& r = zones_[index];
            const std::scoped_lock lock(*r.lock);
            if (!pending(r))
            {
                break;
            }
        }
        require_live_own();
        if (!progress(true))
        {
            // This FLUSH may own no tickets. The submitter can finish and
            // a replacement can rebuild the zone table even before we wait.
            // Pin the current table through the wait and installation only.
            test_point("flush.observer", index);
            const operation observer(*this, operation::observe_batch{});
            auto& r = zones_[index];
            {
                std::unique_lock lock(*r.lock);
                r.idle->wait_for(
                    lock,
                    std::chrono::milliseconds(100),
                    [&] { return !pending(r) || r.first->state != write_ticket::phase::writing || poisoned_; }
                );
                if (!pending(r))
                {
                    break;
                }
            }
            install_ready(index);
        }
    }
    // A completion callback may reenter the array. Drop the table pin first.
    (void)finish_own();
}

void stripe_array::free_batch(write_ticket* b) noexcept
{
    const std::unique_ptr<write_ticket> owned(b);
    for (auto& run : b->runs)
    {
        sync_->runs.release(std::move(run));
    }
    {
        const std::scoped_lock lock(sync_->pending);
        sync_->staged -= b->state == write_ticket::phase::staged ? b->budget : 0;
    }
    release_budget(b->budget, b->slots);
}

void stripe_array::release_budget(std::uint64_t bytes, std::uint32_t slots) noexcept
{
    {
        const std::scoped_lock lock(sync_->pending);
        sync_->tickets -= slots;
        sync_->buffered -= bytes;
    }
    sync_->changed.notify_all();
}

// Copied under the zone's lock: the ticket may be installed and freed by its owner once it is released.
stripe_array::prefetch_set stripe_array::prefetch_keys(const write_ticket& t) const
{
    prefetch_set keys;
    if (!t.sums.empty())
    {
        std::vector<std::uint32_t> flat;
        for (const auto& sums : t.sums)
        {
            flat.insert(flat.end(), sums.begin(), sums.end());
        }
        keys.checksums = checksum_changes(t.zone, t.first, flat);
    }
    if (t.update)
    {
        keys.index = t.update->id;
        keys.changes.assign(t.update->changes.begin(), t.update->changes.end());
    }
    return keys;
}

void stripe_array::prefetch(const prefetch_set& keys) const
{
    // Best effort: a page that cannot be read now is read, and its failure reported, at installation.
    try
    {
        if (!keys.checksums.empty())
        {
            index(checksum_index).tree->prefetch(keys.checksums);
        }
        if (!keys.changes.empty())
        {
            index(keys.index).tree->prefetch(keys.changes);
        }
    }
    catch (const error&)
    {
        return;
    }
}

// The ticket's member writes completed and it heads its zone: check them (on_commit readback), close the
// band when no later write is in flight, and mark it ready to install. No lock is held.
void stripe_array::handle_written(write_ticket& ticket)
{
    auto* t = &ticket;
    auto ok = t->failure;
    auto& r = zones_[t->zone];
    if (ok && t->verification == stripe_verification::on_commit)
    {
        try
        {
            for (std::size_t m = 0; m < devices_.size(); ++m)
            {
                // A staged batch can span multiple runs for large stripe units.
                auto bytes = t->runs[m].span();
                for (auto at = t->offset; !bytes.empty();)
                {
                    const auto count = std::min(bytes.size(), max_member_run);
                    devices_[m]->verify_run(at, bytes.first(count));
                    bytes = bytes.subspan(count);
                    at += count;
                }
            }
        }
        catch (const error& e)
        {
            ok = fail(e.code, "native stripe failed readback verification");
        }
    }
    bool last = false;
    {
        const std::scoped_lock lock(*r.lock);
        last = r.last == t;
        if (ok && last && t->defer_close && !r.busy && t->state_after != zone_state::full)
        {
            const std::unique_lock handoff(sync_->retention, std::try_to_lock);
            if (handoff && sync_->retained == no_band)
            {
                sync_->retained = t->band;
                last = false;
            }
        }
    }
    if (ok && last && t->state_after != zone_state::full)
    {
        // The zone has no later write in flight: its band is closed, as after every synchronous write
        // (physical open limits). A later tail-only write leaves it open; reclaim closes it.
        try
        {
            manage_band(devices_, t->band, zone_op::close);
        }
        catch (const error& e)
        {
            ok = fail(e.code, "native band close failed");
        }
    }
    test_point("ticket.written", t->zone);
    if (!ok)
    {
        t->failure = ok;
        poison();
    }
    {
        const std::scoped_lock lock(*r.lock);
        t->state = write_ticket::phase::written;
    }
    r.idle->notify_all();
}

// Finishes the thread's tickets of this array that left their FIFO; true when there was one.
bool stripe_array::finish_own()
{
    // Unlinked first, then finished: a `done` callback may submit and progress again, which changes the
    // thread's list.
    write_ticket* ended = nullptr;
    write_ticket** tail = &ended;
    for (auto** link = &own_tickets(); *link != nullptr;)
    {
        auto* t = *link;
        if (&t->array != this
            || (t->state != write_ticket::phase::installed && t->state != write_ticket::phase::failed))
        {
            link = &t->next_own;
            continue;
        }
        *link = t->next_own;
        t->next_own = nullptr;
        *tail = t;
        tail = &t->next_own;
    }
    const bool any = ended != nullptr;
    // Each one's result first (a view's FUA commit, a filled zone's reclaim), then every one ends at once:
    // no `done` runs while a later ticket still holds its operation and budgets.
    for (auto* t = ended; t != nullptr; t = t->next_own)
    {
        status result{};
        if (t->state == write_ticket::phase::failed)
        {
            result = t->failure ? status(fail(errc::io, "native array needs reassembly after a failed mutation"))
                                : t->failure;
        }
        else if (t->finish)
        {
            // A view's request ends like the synchronous wrappers: durable first when FUA (and in the D8
            // build), and a filled zone's bands finished.
            try
            {
                if (t->fua || per_request_durability)
                {
                    wait_durable(t->completion, t->fua ? &sync_->stats.fua_waits : nullptr);
                }
                if (t->state_after == zone_state::full)
                {
                    reclaim();
                }
            }
            catch (const error& e)
            {
                poison();
                result = fail(e.code, "native write completion failed");
            }
            catch (...)
            {
                // A cut: this one and the rest end abandoned.
                for (auto* rest = t; rest != nullptr; rest = rest->next_own)
                {
                    rest->failure = fail(errc::io, "native write abandoned");
                }
                end_tickets(ended);
                throw;
            }
        }
        t->failure = result;
    }
    end_tickets(ended);
    return any;
}

bool stripe_array::progress(bool wait)
{
    const io::path_timing::scope timing(io::path_timing::phase::progress);
    auto& own = own_tickets();
    try
    {
        // Deliver the thread's completed member writes: one non-waiting reap of each queue it has one
        // in flight on, then, to wait, one waiting reap.
        std::vector<io::queue*> queues;
        io::queue* waiting_on = nullptr;
        const io::request* waited = nullptr;
        bool mine = false;
        for (auto* t = own; t != nullptr; t = t->next_own)
        {
            if (&t->array != this)
            {
                continue;
            }
            mine = true;
            for (std::size_t j = 0; j < t->requests.size() && t->outstanding != 0; ++j)
            {
                if (t->requests[j].done != nullptr)
                {
                    auto* q = &store_.io().queue_for(devices_[j / t->pieces]);
                    if (std::ranges::find(queues, q) == queues.end())
                    {
                        queues.push_back(q);
                    }
                    if (waiting_on == nullptr)
                    {
                        waiting_on = q;
                        waited = &t->requests[j];
                    }
                }
            }
        }
        if (!mine)
        {
            return false;
        }
        auto& engine = store_.io();
        auto cut = [&]
        {
            if (engine.cut_pending())
            {
                engine.abandon_all();
                poison();
                abandon_own();
                if (auto e = engine.take_cut())
                {
                    std::rethrow_exception(e);
                }
            }
        };
        std::size_t delivered = 0;
        for (auto* q : queues)
        {
            delivered += q->reap(false);
            cut();
        }
        if (wait && delivered == 0 && waiting_on != nullptr)
        {
            delivered = waiting_on->reap(true);
            cut();
            if (delivered == 0 && waited->done != nullptr)
            {
                // Abandoned: another thread met a cut and is quiescing the engine (S1-11). Its quiescing
                // may still wait for the backend to let go of this thread's requests, so this thread
                // quiesces it too before it frees them.
                engine.abandon_all();
                poison();
                abandon_own();
                return true;
            }
        }
        // A failed ticket cannot install. Its owner must still reap all
        // its requests before releasing buffers, but must not wait for
        // another submitter to poll the head of the zone FIFO.
        if (poisoned_)
        {
            for (auto* t = own; t != nullptr; t = t->next_own)
            {
                if (&t->array == this && t->outstanding != 0)
                {
                    return true;
                }
            }
            abandon_own();
            return true;
        }
        // A ticket is checked once its writes completed and it heads its zone's FIFO, then installed and
        // finished; earlier ones of other threads install it along with theirs. A waiting call returns
        // once one of the thread's tickets finished, so the thread sees its writes complete in order.
        bool progressed = delivered != 0;
        for (bool finished = false; !(wait && finished);)
        {
            write_ticket* ready = nullptr;
            for (auto* t = own; t != nullptr && ready == nullptr; t = t->next_own)
            {
                if (&t->array == this && t->outstanding == 0 && t->state == write_ticket::phase::writing)
                {
                    const std::scoped_lock lock(*zones_[t->zone].lock);
                    ready = zones_[t->zone].first == t ? t : nullptr;
                }
            }
            if (ready != nullptr)
            {
                handle_written(*ready);
                progressed = true;
            }
            for (auto* t = own; t != nullptr; t = t->next_own)
            {
                if (&t->array == this && t->outstanding == 0
                    && (t->state == write_ticket::phase::written || t->state == write_ticket::phase::writing))
                {
                    install_ready(t->zone);
                }
            }
            // Finish what left the FIFO.
            const bool any = finish_own();
            finished = finished || any;
            progressed = progressed || any;
            if (ready == nullptr && !any)
            {
                break;
            }
        }
        if (wait && !progressed)
        {
            // Everything of the thread's waits behind another thread's write: wait for its zone to move.
            for (auto* t = own; t != nullptr; t = t->next_own)
            {
                if (&t->array == this && t->outstanding == 0
                    && (t->state == write_ticket::phase::written || t->state == write_ticket::phase::writing))
                {
                    auto& r = zones_[t->zone];
                    std::unique_lock lock(*r.lock);
                    auto* head = r.first;
                    if (head != t)
                    {
                        // Poison is published under the pending lock, so
                        // its notification can race entry to this wait.
                        r.idle->wait_for(
                            lock,
                            std::chrono::milliseconds(100),
                            [&]
                            {
                                return r.first != head || head == nullptr || head->state != write_ticket::phase::writing
                                       || poisoned_;
                            }
                        );
                    }
                    break;
                }
            }
        }
        return true;
    }
    catch (...)
    {
        // Whatever ends this early (a cut above all) leaves no request of the thread in flight.
        store_.io().abandon_all();
        poison();
        abandon_own();
        throw;
    }
}

void stripe_array::install_ready(std::uint32_t index)
{
    const io::path_timing::scope timing(io::path_timing::phase::install);
    auto& r = zones_[index];
    unsigned cold = 0;
    bool overlay_full = false;
    for (;;)
    {
        std::shared_lock state(sync_->state);
        std::unique_lock zone(*r.lock);
        auto* t = r.first;
        // A staged batch without stripes has nothing to write: it installs as soon as it heads the FIFO,
        // and nobody owns it, so its installer frees it.
        const bool loose = t != nullptr && t->state == write_ticket::phase::staged && t->sums.empty();
        if (t == nullptr || (t->state != write_ticket::phase::written && !loose))
        {
            return;
        }
        auto outcome = staged::applied;
        stage_transfer transfer;
        if (!poisoned_)
        {
            try
            {
                // Resident first: the zone's lock is never held across a cold page read (R4), unless the
                // cache keeps losing the prefetched pages.
                outcome = install(*t, cold < 2 ? deferred_source::resident : deferred_source::request, transfer);
            }
            catch (const error& e)
            {
                t->failure = fail(e.code, "native write completion failed");
                outcome = staged::applied;
                poisoned_ = true; // poison() below, without the zone's lock
            }
        }
        if (outcome == staged::applied)
        {
            r.first = t->next;
            if (format_version_ == native_format_version_v9 && t->batch && r.oldest_unrepresented() == UINT64_MAX)
            {
                const std::scoped_lock lock(sync_->pending);
                sync_->batch_zones.erase(index);
            }
            if (r.first == nullptr)
            {
                r.last = nullptr;
                if (r.current.tail().empty())
                {
                    release_tail(r);
                }
            }
            // Once it is marked, its owner may finish and free it: nothing reads it afterwards.
            const bool failed = poisoned_;
            if (!loose)
            {
                t->state = failed ? write_ticket::phase::failed : write_ticket::phase::installed;
            }
            cold = 0;
            overlay_full = false;
            zone.unlock();
            state.unlock();
            if (failed)
            {
                poison();
            }
            if (loose)
            {
                free_batch(t);
            }
            r.idle->notify_all();
            transfer.send();
            continue;
        }
        // Still the head under L5. Once the locks are released another thread may install it and its
        // owner free it, so nothing below reads it.
        if (outcome == staged::full && overlay_full)
        {
            // A completion that does not fit even emptied overlays fails, and poisons.
            t->failure = fail(errc::no_space, "native index overlay cannot hold the completion");
            poisoned_ = true;
            continue;
        }
        const auto keys = outcome == staged::cold ? prefetch_keys(*t) : prefetch_set{};
        zone.unlock();
        state.unlock();
        if (outcome == staged::cold)
        {
            ++cold;
            {
                const std::scoped_lock lock(sync_->pending);
                ++sync_->stats.cold_retries;
            }
            prefetch(keys);
            continue;
        }
        // An overlay is full (J7): a checkpoint of the committed state empties it, then the completion is
        // installed again from the start.
        overlay_full = true;
        checkpoint_now();
    }
}

stripe_array::staged stripe_array::install(
    write_ticket& t,
    deferred_source source,
    stage_transfer& transfer,
    std::span<const std::uint8_t> extension
)
{
    auto& r = zones_[t.zone];
    // The checksum overlay checks the committed stripe count, so the zone changes only after it. The map
    // change joins the zone's in one transaction (J3, S1-7e).
    auto outcome = persist_checksums(t.zone, t.first, t.sums, source);
    if (outcome == staged::applied && t.update)
    {
        outcome = stage_index(indexes_.at(t.update->id), t.update->changes, t.update->context, source);
    }
    if (outcome != staged::applied)
    {
        return outcome;
    }
    // The tail reaches no slot here: the journal carries it until the next checkpoint writes it to the
    // slot the durable one does not reference (T2).
    auto& z = r.current;
    const auto before_length = z.tail().size();
    const bool changes = !z.tail().empty() || !t.tail.empty() || !extension.empty();
    const auto full = t.sums.size();
    z.sealed = t.first + full;
    if (extension.empty())
    {
        z.replace_tail(std::move(t.tail));
    }
    else
    {
        // New readers take their reference under this same lock. Keep
        // any outstanding snapshot unchanged, including across a commit.
        if (z.tail_value.use_count() != 1)
        {
            z.tail_value = std::make_shared<byte_buffer>(z.tail());
        }
        // The last snapshot may have ended on another thread without
        // this lock. Order its reads before changing the bytes.
        std::atomic_thread_fence(std::memory_order_acquire);
        z.tail_value->insert(z.tail_value->end(), extension.begin(), extension.end());
    }
    if (changes)
    {
        r.change_tail();
    }
    z.state = t.state_after;
    // FIFO installation preserves the previous tail verbatim until a
    // stripe seals. Its CRC includes any prefix already committed.
    const auto prefix = full ? 0 : before_length;
    r.tail_crc = extend_crc32c(full ? 0 : r.tail_crc, std::span(z.tail()).subspan(prefix));
    if (full)
    {
        // A seal consumes the previous patch, including bytes not yet journaled.
        // A captured predecessor owns separate slots until its readback ends.
        r.staged_patch.reset();
        r.journal_tail.clear();
    }
    auto staged_result = stripe_spool::result::offline;
    const bool ram_tail = t.update && t.update->ram_tail;
    if (spool_ && !t.fua && !ram_tail && !per_request_durability && !z.tail().empty() && r.journal_tail.empty())
    {
        transfer.offset = r.tail_replaced() ? 0 : r.committed_tail;
        staged_result = spool_->reserve(r.staged_patch, z.tail().size() - transfer.offset);
    }
    if (staged_result == stripe_spool::result::offline || staged_result == stripe_spool::result::full)
    {
        r.completed_tail(prefix);
    }
    else
    {
        transfer.target = r.staged_patch;
        transfer.tail = z.tail_value;
    }
    for (const auto& sums : t.sums)
    {
        r.pending_sums.insert(r.pending_sums.end(), sums.begin(), sums.end());
    }
    if (full)
    {
        // The stripes completed: the next barrier flushes their members (J1).
        const std::scoped_lock lock(sync_->pending);
        std::fill(sync_->data_dirty.begin(), sync_->data_dirty.end(), true);
    }
    // A batch's requests completed when they were staged; its installation only makes them representable.
    t.completion = mark_dirty(t.zone, !t.batch);
    if (staged_result != stripe_spool::result::offline)
    {
        const auto due = staged_result == stripe_spool::result::staged
                             ? std::chrono::steady_clock::now() + staging_interval()
                             : concurrency::time_point::min();
        const std::scoped_lock lock(sync_->pending);
        if (due < sync_->patch_due)
        {
            sync_->patch_due = due;
            sync_->changed.notify_all();
        }
    }
    return staged::applied;
}

void stripe_array::end_tickets(write_ticket* ended) noexcept
{
    // Every ticket leaves its operation and budgets before any completion runs: a `done` may start a job,
    // which waits until no operation is left.
    for (auto* t = ended; t != nullptr; t = t->next_own)
    {
        t->pin.reset();
        for (auto& run : t->runs)
        {
            sync_->runs.release(std::move(run));
        }
        {
            const std::scoped_lock lock(sync_->pending);
            sync_->member_writes -= t->requests.size();
            if (options_.pace_resets && !sync_->member_writes && !sync_->resets.empty())
            {
                sync_->reset_changed.notify_all();
            }
        }
        release_budget(t->budget, t->slots);
        operation::leave(*sync_);
    }
    while (ended != nullptr)
    {
        const std::unique_ptr<write_ticket> t(ended);
        ended = t->next_own;
        auto* owner = t->owner;
        if (owner == nullptr)
        {
            continue; // a batch: its requests completed when they were staged
        }
        owner->result = t->failure;
        owner->result_lba = t->base + t->relative;
        owner->completed = true;
        if (owner->done != nullptr)
        {
            owner->done(*owner);
        }
    }
}

void stripe_array::abandon_own() noexcept
{
    // Unlinked from the thread's list and their FIFOs first, then finished (`done` may submit again).
    write_ticket* ended = nullptr;
    write_ticket** tail = &ended;
    for (auto** link = &own_tickets(); *link != nullptr;)
    {
        auto* t = *link;
        if (&t->array != this)
        {
            link = &t->next_own;
            continue;
        }
        *link = t->next_own;
        t->next_own = nullptr;
        *tail = t;
        tail = &t->next_own;
        auto& r = zones_[t->zone];
        {
            const std::scoped_lock lock(*r.lock);
            write_ticket* previous = nullptr;
            for (auto* at = r.first; at != nullptr; previous = at, at = at->next)
            {
                if (at == t)
                {
                    (previous ? previous->next : r.first) = t->next;
                    if (r.last == t)
                    {
                        r.last = previous;
                    }
                    break;
                }
            }
        }
        r.idle->notify_all();
    }
    for (auto* t = ended; t != nullptr; t = t->next_own)
    {
        t->failure = fail(errc::io, "native write abandoned");
    }
    end_tickets(ended);
}

void stripe_array::drain_zone(std::uint32_t index, bool keep_staged)
{
    auto& r = zones_[index];
    for (;;)
    {
        bool done = false;
        try
        {
            const std::shared_lock state(sync_->state);
            const std::scoped_lock lock(*r.lock);
            auto* b = r.staged_batch();
            if (r.first == nullptr || (keep_staged && r.first == b))
            {
                done = true;
            }
            else if (b != nullptr && !keep_staged)
            {
                submit_batch(*b);
            }
        }
        catch (...)
        {
            store_.io().abandon_all();
            poison();
            abandon_own();
            throw;
        }
        if (done)
        {
            // Tickets of this thread that another installed end here (their operations, J5a).
            (void)finish_own();
            return;
        }
        require_live_own();
        if (!progress(true))
        {
            // Another thread's writes: wait until they move, and install what is ready.
            {
                std::unique_lock lock(*r.lock);
                r.idle->wait_for(
                    lock,
                    std::chrono::milliseconds(100),
                    [&] { return r.first == nullptr || r.first->state != write_ticket::phase::writing || poisoned_; }
                );
            }
            install_ready(index);
        }
    }
}

std::uint64_t stripe_array::write_zone(
    std::uint32_t index,
    std::uint64_t relative,
    std::span<const std::uint8_t> bytes,
    const std::shared_ptr<void>& lease,
    const index_update* update,
    stripe_verification verification,
    bool fua
)
{
    volume_request owner;
    submit_write(index, relative, bytes, lease, update, verification, fua, 0, owner, false);
    // A staged request completes at once; a batch it closed is the thread's to complete before it returns,
    // as nobody else can (7.1).
    while (progress(true))
    {
    }
    if (!owner.result)
    {
        throw error(owner.result.code(), owner.result.message());
    }
    // The request is complete. Only FUA (and every write in the D8 build) commits before returning.
    if (fua || per_request_durability)
    {
        // Completion numbers are per array; the ticket's own made durable means every earlier one too.
        std::uint64_t target = 0;
        {
            const std::scoped_lock lock(sync_->pending);
            target = sync_->completed;
        }
        wait_durable(target, fua ? &sync_->stats.fua_waits : nullptr);
    }
    // The ticket has left its operation. A concurrent replacement may
    // rebuild the zone table while the durability wait finishes. Snapshot
    // under L4 and, only for a full zone, pin membership across reclaim.
    const auto state = [&]
    {
        const std::shared_lock table(sync_->state);
        const std::scoped_lock lock(*zones_[index].lock);
        return zones_[index].current.state;
    }();
    if (state == zone_state::full)
    {
        try
        {
            const operation observer(*this, operation::observe_batch{});
            if (writable())
            {
                reclaim();
            }
        }
        catch (...)
        {
            poison();
            throw;
        }
    }
    return owner.result_lba;
}

void stripe_array::write(std::uint64_t lba, std::span<const std::uint8_t> bytes, bool fua)
{
    const auto index = lba / zone_blocks();
    require(index <= UINT32_MAX, errc::bounds, "native write out of bounds");
    write_zone(
        static_cast<std::uint32_t>(index),
        lba % zone_blocks(),
        bytes,
        {},
        nullptr,
        default_stripe_verification,
        fua
    );
}

std::uint64_t stripe_array::append(std::uint32_t zone, std::span<const std::uint8_t> bytes, bool fua)
{
    const auto relative = write_zone(zone, UINT64_MAX, bytes, {}, nullptr, default_stripe_verification, fua);
    return checked_add(checked_mul(zone, zone_blocks()), relative);
}

byte_buffer stripe_array::read(std::uint64_t lba, std::uint32_t blocks) const
{
    // An operation, so the zone table's shape, the devices and the jobs' state hold still (6.2); L4 only for
    // each zone's snapshot (S1-15).
    const operation op(*this);
    return read_locked(lba, blocks);
}

byte_buffer stripe_array::read_locked(std::uint64_t lba, std::uint32_t blocks, bool held) const
{
    require_live();
    auto capacity = checked_mul(zone_count_, zone_blocks());
    require(
        lba <= capacity && blocks <= capacity - lba && checked_mul(blocks, geometry_.block_size) <= stripe_io_limit(),
        errc::bounds,
        "native read out of bounds"
    );
    byte_buffer out(static_cast<std::size_t>(checked_mul(blocks, geometry_.block_size)));
    std::size_t copied = 0;
    auto cursor = checked_mul(lba, geometry_.block_size);
    auto zone_bytes = checked_mul(zone_blocks(), geometry_.block_size);
    while (copied < out.size())
    {
        const auto offset = cursor % zone_bytes;
        const auto count = std::min<std::uint64_t>(out.size() - copied, zone_bytes - offset);
        read_segment(
            static_cast<std::uint32_t>(cursor / zone_bytes),
            offset,
            std::span(out).subspan(copied, count),
            held
        );
        copied += count;
        cursor += count;
    }
    return out;
}

// Caller holds the zone lock or the drained exclusive section. The old
// physical band remains durably owned until the releasing capture commits.
void stripe_array::reset_mapping(std::uint32_t index)
{
    auto& r = zones_[index];
    auto& z = r.current;
    // T1: a reset starts a new generation and keeps the tail version (4.7.3).
    z.generation = checked_add(z.generation, 1);
    z.sealed = 0;
    z.tail_value.reset();
    r.change_tail();
    r.pending_sums.clear();
    r.tail_crc = 0;
    r.completed_tail(0);
    release_tail(r);
    unmark_remap(index);
    reads_->forget(index); // the new generation misses them anyway; this frees them now
    if (z.band != no_band)
    {
        // Released live; reclaimed only once the reset is durable (B1).
        value_or_throw(bands_.transfer(z.band, index, band_allocator::no_owner));
        z.band = no_band;
    }
}

std::chrono::microseconds stripe_array::reset_volume_zones(
    const std::string& id,
    std::span<const std::uint32_t> indexes,
    const std::shared_ptr<void>& lease
)
{
    require(lease && !indexes.empty(), errc::invalid, "batch reset requires a volume lease and zones");
    exclusive_section section(*this, false, exclusive_section::staged_batches::batch_release);
    require_mutable();
    require(can_write() && checksum_ready(), errc::read_only, "native array is read-only");
    const auto& extents = volume(id);
    std::set<std::uint32_t> targets;
    for (auto i : indexes)
    {
        require(i < extents.size(), errc::bounds, "batch reset outside volume");
        auto index = extents[i];
        authorize_zone(index, lease);
        require(targets.insert(index).second, errc::invalid, "duplicate reset zone");
        require(!zones_[index].busy, errc::resource, "zone remap in progress");
        require(zones_[index].current.generation != UINT64_MAX, errc::bounds, "zone generation exhausted");
    }
    // A limited member can need the released zone's open/active slot
    // immediately. Only full physical zones on *every* member are safe
    // to quarantine under the paced policy. A logical finish by itself
    // is insufficient (partial stripes or a pending physical finish).
    const bool limited = geometry_.max_open || geometry_.max_active;
    bool defer = options_.deferred_reset_limit && (!limited || options_.pace_resets);
    if (defer && limited)
    {
        for (auto index : targets)
        {
            const auto band = zones_[index].current.band;
            if (band != no_band
                && !std::ranges::all_of(
                    devices_,
                    [band](const auto& member) { return member && member->report_zone(band).state == zone_state::full; }
                ))
            {
                defer = false;
                break;
            }
        }
    }
    std::vector<std::uint32_t> released;
    released.reserve(targets.size());
    try
    {
        for (auto index : targets)
        {
            auto& z = zones_[index].current;
            if (defer && z.band != no_band)
            {
                released.push_back(z.band);
            }
            admit_state(z.state, zone_state::empty);
            reset_mapping(index);
            z.state = zone_state::empty;
            mark_dirty(index);
        }
        // J1/J3: new payloads precede the durable journal group containing
        // their index edits and these logical releases. B1 still protects
        // all source bands if that group or its checkpoint is interrupted.
        auto start = std::chrono::steady_clock::now();
        commit_captured(section.state, true);
        auto elapsed = std::chrono::steady_clock::now() - start;
        if (defer)
        {
            queue_resets(released);
        }
        else
        {
            reclaim();
        }
        return std::chrono::duration_cast<std::chrono::microseconds>(elapsed);
    }
    catch (...)
    {
        poison();
        throw;
    }
}

void stripe_array::manage(std::uint32_t index, zone_op operation)
{
    manage_zone_op(index, operation);
}

void stripe_array::manage_zone_op(std::uint32_t index, zone_op kind, const std::shared_ptr<void>& lease)
{
    // A zone waiting for its recovery remap is remapped first (5.4, S1-13).
    while (!try_manage_zone_op(index, kind, lease))
    {
        await_remap(index);
    }
}

bool stripe_array::try_manage_zone_op(std::uint32_t index, zone_op kind, const std::shared_ptr<void>& lease)
{
    const operation op(*this);
    std::shared_lock state(sync_->state);
    require_live();
    require(can_write() && checksum_ready(), errc::read_only, "native array is read-only");
    require(index < zone_count_, errc::bounds, "native management zone out of bounds");
    authorize_zone(index, lease);
    require(
        kind == zone_op::reset || kind == zone_op::finish || kind == zone_op::open || kind == zone_op::close,
        errc::unsupported,
        "unsupported native zone operation"
    );
    auto& r = zones_[index];
    std::unique_lock zone(*r.lock);
    wait_idle(state, zone, index);
    while (r.current.band != no_band && sync_->retained == r.current.band)
    {
        zone.unlock();
        state.unlock();
        close_retained_band();
        state.lock();
        zone.lock();
        require_live();
        wait_idle(state, zone, index);
    }
    // A zone waiting for its remap (5.4, S1-13). Reset and finish need no copy: they drop the mark (the job
    // abandons its copy first when it holds the zone) and release or finish the band as usual. Open and close
    // change no band: they go ahead and keep the mark, and fail like a write once the job failed the zone.
    const bool drops = kind == zone_op::reset || kind == zone_op::finish;
    if (r.needs_remap && drops && r.busy)
    {
        r.remap_cancel = true;
        zone.unlock();
        rearm_remap(false);
        return false;
    }
    require(!r.needs_remap || drops || !r.remap_failed, r.remap_error, "native zone remap failed; reset the zone");
    // Writes in flight complete first (5.4): the zone is busy, so no later one is admitted meanwhile.
    bool held = false;
    auto release = [&]
    {
        if (zone.owns_lock())
        {
            zone.unlock();
        }
        if (held)
        {
            clear_busy(index);
        }
    };
    auto& z = r.current;
    zone_state to = z.state;
    try
    {
        // A reset drops the staged batch, never submitted, with the data (5.4, N1b); every other operation
        // writes it first. A FLUSH may submit it meanwhile: then it is waited for like any other.
        while (r.first != nullptr && (kind != zone_op::reset || r.first != r.staged_batch()))
        {
            r.busy = true;
            held = true;
            zone.unlock();
            state.unlock();
            drain_zone(index, kind == zone_op::reset);
            state.lock();
            zone.lock();
            require_live();
        }
        if (auto* b = r.staged_batch())
        {
            // The zone's logical state is the one its staged requests left; then nothing of them remains
            // (5.4): the FIFO, the tail's completion number and the batch's budget.
            z.state = b->state_after;
            r.first = nullptr;
            r.last = nullptr;
            r.tail_oldest = UINT64_MAX;
            if (format_version_ == native_format_version_v9)
            {
                const std::scoped_lock lock(sync_->pending);
                sync_->batch_zones.erase(index);
            }
            free_batch(b);
        }
        require(kind != zone_op::open || z.state != zone_state::full, errc::invalid, "cannot open a full native zone");
        const bool is_open = z.state == zone_state::implicit_open || z.state == zone_state::explicit_open;
        to = kind == zone_op::reset    ? zone_state::empty
             : kind == zone_op::finish ? zone_state::full
             : kind == zone_op::open   ? zone_state::explicit_open
             : is_open                 ? (valid_bytes(z) ? zone_state::closed : zone_state::empty)
                                       : z.state;
        admit_state(z.state, to);
    }
    catch (...)
    {
        release();
        throw;
    }
    // Reset and finish are durable on completion (2.2): the zone stays busy through a synchronous
    // commit (5.4), which also carries every earlier completion. Open and close are volatile.
    const bool durable = kind == zone_op::reset || kind == zone_op::finish;
    std::uint64_t completion = 0;
    try
    {
        if (kind == zone_op::reset)
        {
            reset_mapping(index);
        }
        if (kind == zone_op::finish)
        {
            unmark_remap(index); // a full zone takes no more stripes
        }
        z.state = to;
        completion = mark_dirty(index);
        // The remap job may hold a marked zone busy across an open or close: that stays.
        if (durable || held)
        {
            r.busy = durable;
        }
    }
    catch (...)
    {
        poison();
        release();
        throw;
    }
    zone.unlock();
    state.unlock();
    if (held && !durable)
    {
        r.idle->notify_all();
    }
    try
    {
        if (durable)
        {
            wait_durable(completion);
        }
        if (kind != zone_op::open)
        {
            reclaim();
        }
    }
    catch (...)
    {
        poison();
        if (durable)
        {
            clear_busy(index);
        }
        sync_->changed.notify_all();
        throw;
    }
    if (durable)
    {
        clear_busy(index);
    }
    return true;
}

std::vector<stripe_zone_report> stripe_array::report_zones() const
{
    const std::shared_lock state(sync_->state);
    require_live();
    std::vector<stripe_zone_report> report;
    report.reserve(zone_count_);
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        report.push_back(report_zone(i, checked_mul(i, zone_blocks())));
    }
    return report;
}

void stripe_array::flush()
{
    require_live();
    std::uint64_t target = 0;
    {
        const std::scoped_lock lock(sync_->pending);
        if (sync_->completed == sync_->durable)
        {
            return; // nothing completed since the last commit: a FLUSH issues no I/O
        }
        target = sync_->completed;
    }
    wait_durable(target, &sync_->stats.flush_waits);
}

void stripe_array::write_stale()
{
    if (batch_bytes() == 0)
    {
        return;
    }
    {
        const std::scoped_lock lock(sync_->pending);
        if (sync_->staged == 0)
        {
            return;
        }
    }
    submit_staged(UINT64_MAX, nullptr, std::chrono::steady_clock::now() - staging_interval());
    // Its batches are this thread's to complete (7.1).
    while (progress(true))
    {
    }
}

void stripe_array::tick()
{
    require_live();
    // The staging timer first (5.2 step 3): a batch staged long enough is written, so the commit below may
    // cover it.
    write_stale();
    // The recovery remap job (5.4, S1-13): one quantum per tick in inline mode; the commit thread runs it in
    // threaded mode.
    bool threaded = false;
    {
        const std::scoped_lock lock(sync_->pending);
        threaded = sync_->threaded;
    }
    if (!threaded)
    {
        if (!remap_background())
        {
            step_read_repair();
        }
    }
    std::uint64_t target = 0;
    {
        const std::scoped_lock lock(sync_->pending);
        const auto now = std::chrono::steady_clock::now();
        if (sync_->completed == sync_->durable || sync_->changes == 0
            || (now < sync_->patch_due && now - sync_->dirty_since < options_.commit_interval))
        {
            return;
        }
        sync_->count_patch_drain(now);
        target = sync_->completed;
    }
    // A spontaneous commit forces nothing: it covers what is installed, never a staged batch (4.4).
    commit_round(target);
}

void stripe_array::close()
{
    // The clean shutdown commits on the calling thread.
    stop_commit_thread();
    const exclusive_section section(*this);
    require_live();
    if (closed_)
    {
        return;
    }
    // A checkpoint folds the journal (4.5), so the next assembly replays nothing. It is skipped when the
    // durable checkpoint already holds everything: nothing pending and no group in this epoch.
    const bool journaled = journal_writer_ && journal_writer_->next_lsn() != journal_writer_->descriptor().next_lsn;
    bool pending = false;
    {
        const std::scoped_lock lock(sync_->pending);
        pending = sync_->completed != sync_->durable;
    }
    if (!can_write())
    {
        // Nothing is pending unless the array lost its writers: never report that as a clean close.
        require(!pending, errc::read_only, "native array cannot commit its pending state");
    }
    else if (pending || journaled || sync_->repairs.failing != sync_->repairs.certified)
    {
        try
        {
            publish();
        }
        catch (...)
        {
            poison(); // any commit failure poisons, I/O or not (4.4)
            throw;
        }
    }
    closed_ = true;
}

void stripe_array::repair_zone(std::uint32_t index)
{
    exclusive_section section(*this, true);
    require_mutable();
    require(can_write(), errc::read_only, "native repair needs all members writable");
    require(index < zone_count_, errc::bounds, "native repair zone out of bounds");
    try
    {
        if (stripe_count(mapping(index)) != 0)
        {
            remap(index, section.state);
        }
        // The checkpoint rewrites a tail on every member, to the slot it does not reference (T2). It
        // also retires the reference of a tail emptied by a journaled reset, whose old record scrub
        // would otherwise keep checking.
        if (!mapping(index).tail().empty() || zones_[index].tail_changed)
        {
            zones_[index].change_tail();
            mark_dirty(index);
            publish();
        }
    }
    catch (...)
    {
        poison();
        throw;
    }
}
} // namespace tau::shora
