#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/array/translated_volume.hpp>
#include <tau/shora/device/member_phase.hpp>
#include "stripe_internal.hpp"

#include <algorithm>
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
    std::uint32_t exclude
) const
{
    require(stripe < stripe_count(zone), errc::bounds, "native stripe index out of bounds");
    auto sums = stripe_checksums(zone, stripe);
    auto offset = checked_add(
        checked_mul(zone.band, checked_mul(geometry_.zone_blocks, geometry_.block_size)),
        checked_mul(stripe, unit_)
    );
    std::vector<std::optional<byte_buffer>> shards(store_.config().members);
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
    for (std::uint32_t i = 0; i < devices_.size(); ++i)
    {
        if (devices_[i] && i != exclude && (require_all || !pending_target(index, i)))
        {
            try
            {
                auto bytes = devices_[i]->read(offset, unit_);
                if (crc32c(bytes) == sums[i])
                {
                    shards[i] = std::move(bytes);
                }
            }
            catch (const error& e)
            {
                if (e.code != errc::unavailable && e.code != errc::io)
                {
                    throw;
                }
            }
        }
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

void stripe_array::read_stripe_range(
    const zone_mapping& zone,
    std::size_t stripe,
    std::size_t offset,
    std::span<std::uint8_t> output
) const
{
    const auto sums = stripe_checksums(zone, stripe);
    const auto address = checked_add(
        checked_mul(zone.band, checked_mul(geometry_.zone_blocks, geometry_.block_size)),
        checked_mul(stripe, unit_)
    );
    while (!output.empty())
    {
        const auto member = read_member(zone, stripe, static_cast<std::uint32_t>(offset / unit_));
        const auto within = offset % unit_;
        const auto count = std::min<std::size_t>(output.size(), unit_ - within);
        if (devices_[member] && !pending_target(zone.logical, member))
        {
            try
            {
                if (fragment_cache_ && count < unit_)
                {
                    auto bytes = fragment_cache_->read(
                        devices_[member],
                        member,
                        zone.logical,
                        zone.generation,
                        address,
                        unit_,
                        sums[member],
                        within,
                        count
                    );
                    std::copy(bytes.begin(), bytes.end(), output.begin());
                    output = output.subspan(count);
                    offset += count;
                    continue;
                }
                auto shard = devices_[member]->read(address, unit_);
                if (crc32c(shard) == sums[member])
                {
                    std::copy_n(shard.begin() + within, count, output.begin());
                    output = output.subspan(count);
                    offset += count;
                    continue;
                }
            }
            catch (const error& e)
            {
                if (e.code != errc::unavailable && e.code != errc::io && e.code != errc::corrupt)
                {
                    throw;
                }
            }
        }
        const auto data = read_stripe(zone, stripe);
        std::copy_n(data.begin() + offset, output.size(), output.begin());
        return;
    }
}

void stripe_array::write_stripe(
    std::uint32_t band,
    std::size_t stripe,
    const std::vector<byte_buffer>& shards,
    stripe_verification verification,
    bool durable
)
{
    auto offset = checked_add(
        checked_mul(band, checked_mul(geometry_.zone_blocks, geometry_.block_size)),
        checked_mul(stripe, unit_)
    );
    member_phase(
        devices_,
        [&](zoned_device& dev, std::size_t i)
        {
            dev.write_run(offset, shards[i], durable);
            if (verification == stripe_verification::on_commit)
            {
                dev.verify_run(offset, shards[i]);
            }
        }
    );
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
    batch.run();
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
    std::vector<std::map<std::uint32_t, physical_zone>> nonempty(devices_.size());
    std::set<std::uint32_t> candidates;
    for (std::uint32_t member = 0; member < devices_.size(); ++member)
    {
        nonempty[member] = devices_[member]->nonempty_zones();
        for (const auto& [band, physical] : nonempty[member])
        {
            (void)physical;
            candidates.insert(band);
        }
    }
    for (const auto band : candidates)
    {
        // A band is reclaimable only once the transaction releasing it is durable, that is, once
        // every replica's FUA write has completed, never merely been submitted: the durable owners
        // change only after the commit has reaped them all (B1, 7.2).
        if (band >= physical_zones_ || !bands_.claim(band))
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
            band = zones_[index].current.band;
            logical = zones_[index].current.state;
            generation = zones_[index].current.generation;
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
                const auto& z = zones_[index].current;
                if (z.band != band || z.state != zone_state::full || z.generation != generation)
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
        }
        // A pinned band has a write or copy in progress; its owner closes it.
        else if (band != keep_open && !bands_.pinned(band))
        {
            for (std::uint32_t member = 0; member < devices_.size(); ++member)
            {
                const auto found = nonempty[member].find(band);
                if (found != nonempty[member].end()
                    && (found->second.state == zone_state::implicit_open
                        || found->second.state == zone_state::explicit_open))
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

std::uint32_t stripe_array::ensure_band(std::uint32_t index, const zone_mapping& zone)
{
    // Interrupted reset/copy can leave unreferenced open or active zones even
    // when this particular band's pointer is aligned. Release their resources.
    reclaim(false, zone.band);
    auto expected = checked_mul(stripe_count(zone), unit_);
    bool aligned = zone.band != no_band;
    if (aligned)
    {
        for (const auto& d : devices_)
        {
            const auto physical = d->report_zone(zone.band);
            aligned &= physical.wp == expected && physical.state != zone_state::full;
        }
    }
    if (aligned)
    {
        return zone.band;
    }
    // A first band or a remap (5.4): the zone stays busy, and the copy and its commit run under the
    // commit lock and L4 exclusive, until S1-13 moves remaps to the background.
    const std::scoped_lock commit(sync_->commit);
    std::unique_lock state(sync_->state);
    require_live();
    remap(index, false, state);
    const std::scoped_lock lock(*zones_[index].lock);
    return zones_[index].current.band;
}

void stripe_array::remap(std::uint32_t index, bool force, std::unique_lock<ranked_shared_mutex>& state)
{
    const auto original = snapshot(index);
    const auto band = original.band;
    reclaim(false, force ? no_band : band);
    // Foreground remapping has priority over speculative background copying.
    // Abandoning an uncommitted scratch band cannot change logical contents.
    drop_scratch();
    reclaim();
    // A first band keeps the reserved spares; a remap may take one (5.4).
    const auto why = band == no_band ? band_allocator::purpose::zone : band_allocator::purpose::spare;
    const auto spare = value_or_throw(bands_.allocate(why, index));
    {
        const band_pin source(bands_, band);
        const band_pin target(bands_, spare);
        // A free band is empty on every member (reclaim resets all of them before it unpins), but a
        // crash or an interrupted reclaim may leave one behind: nothing references the band, so it is
        // reset here before anything is written to it.
        std::vector<std::shared_ptr<zoned_device>> stale;
        for (const auto& d : devices_)
        {
            const auto physical = d->report_zone(spare);
            if (physical.wp != 0 || physical.state != zone_state::empty)
            {
                stale.push_back(d);
            }
        }
        if (!stale.empty())
        {
            manage_band(stale, spare, zone_op::reset);
        }
        for (std::size_t stripe = 0; stripe < stripe_count(original); ++stripe)
        {
            write_stripe(spare, stripe, physical_shards(stripe, read_stripe(original, stripe)));
        }
        const auto copy = band_view(original, spare);
        for (std::size_t stripe = 0; stripe < stripe_count(original); ++stripe)
        {
            require(
                read_stripe(copy, stripe, true) == read_stripe(original, stripe),
                errc::corrupt,
                "native remap verification failed"
            );
        }
        manage_band(devices_, spare, zone_op::close);
    }
    // The old band stays durably owned until this commit (B1).
    install_band(index, spare, index);
    commit_captured(state, true);
    reclaim();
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
    const operation op(*this);
    std::shared_lock state(sync_->state);
    require_live();
    require(can_write() && checksum_ready(), errc::read_only, "native array is read-only");
    require(
        !bytes.empty()
            && bytes.size() <= (update ? indexed_write_limit(stripe_bytes()) : stripe_write_limit(verification))
            && bytes.size() % geometry_.block_size == 0,
        errc::invalid,
        "invalid native write size"
    );
    require(index < zone_count_, errc::bounds, "native write out of bounds");
    authorize_zone(index, lease);
    auto& r = zones_[index];
    std::unique_lock zone(*r.lock);
    // Admission (5.2) waits while the zone is busy, then validates everything before the zone changes;
    // the zone is then mutated in place.
    wait_idle(state, zone, index);
    const auto& old = r.current;
    if (relative == UINT64_MAX)
    {
        require(old.state != zone_state::full, errc::invalid, "cannot append to a full native zone");
        relative = write_pointer(old);
    }
    require(
        old.state != zone_state::full && relative == write_pointer(old),
        errc::invalid,
        "native write pointer mismatch"
    );
    require(
        relative <= capacity_blocks() && bytes.size() / geometry_.block_size <= capacity_blocks() - relative,
        errc::bounds,
        "native write exceeds zone capacity"
    );
    const auto state_after = relative + bytes.size() / geometry_.block_size == capacity_blocks() ? zone_state::full
                             : old.state == zone_state::explicit_open ? zone_state::explicit_open
                                                                      : zone_state::implicit_open;
    admit_state(old.state, state_after);
    // The zone is this request's until its completion is installed (R3): the stripes are encoded and
    // written with no lock held. A failure from here on poisons the array (5.1).
    const zone_mapping before = r.current;
    r.busy = true;
    zone.unlock();
    state.unlock();
    std::uint64_t completion = 0;
    try
    {
        const auto old_stripes = stripe_count(before);
        byte_buffer joined;
        auto buffered = bytes;
        if (!before.tail.empty())
        {
            joined.reserve(before.tail.size() + bytes.size());
            joined.insert(joined.end(), before.tail.begin(), before.tail.end());
            joined.insert(joined.end(), bytes.begin(), bytes.end());
            buffered = joined;
        }
        const auto stripe_size = stripe_bytes();
        auto full = buffered.size() / stripe_size;
        std::vector<byte_buffer> encoded(devices_.size());
        std::vector<std::vector<std::uint32_t>> new_sums;
        if (store_.config().layout == raid_layout::stripe)
        {
            new_sums.assign(full, std::vector<std::uint32_t>(devices_.size()));
            auto gather = [&](zoned_device&, std::size_t member)
            {
                auto& run = encoded[member];
                run.reserve(full * unit_);
                for (std::size_t i = 0; i < full; ++i)
                {
                    auto shard = buffered.subspan(i * stripe_size + member * unit_, unit_);
                    new_sums[i][member] = crc32c(shard);
                    run.insert(run.end(), shard.begin(), shard.end());
                }
            };
            if (buffered.size() >= 8_MiB)
            {
                member_phase(devices_, gather);
            }
            else
            {
                for (std::size_t i = 0; i < devices_.size(); ++i)
                {
                    gather(*devices_[i], i);
                }
            }
        }
        else
        {
            for (auto& member : encoded)
            {
                member.reserve(full * unit_);
            }
            for (std::size_t i = 0; i < full; ++i)
            {
                auto shards = physical_shards(old_stripes + i, buffered.subspan(i * stripe_size, stripe_size));
                std::vector<std::uint32_t> sums;
                sums.reserve(shards.size());
                for (const auto& shard : shards)
                {
                    sums.push_back(crc32c(shard));
                }
                new_sums.push_back(std::move(sums));
                for (std::size_t member = 0; member < shards.size(); ++member)
                {
                    encoded[member].insert(encoded[member].end(), shards[member].begin(), shards[member].end());
                }
            }
        }
        byte_buffer tail(buffered.begin() + static_cast<std::ptrdiff_t>(full * stripe_size), buffered.end());
        const auto tail_crc = crc32c(tail);
        std::optional<band_pin> pin;
        if (full)
        {
            const auto band = ensure_band(index, before);
            pin.emplace(bands_, band);
            // Into the members' volatile caches: the next commit's barrier makes them durable (J1).
            write_stripe(band, old_stripes, encoded, verification, false);
            manage_band(devices_, band, zone_op::close);
        }
        // Completion (5.2 step 5), under L4 shared and L5 so a capture sees all of it or none of it.
        for (bool overlay_full = false;; overlay_full = true)
        {
            if (overlay_full)
            {
                // An overlay is full (J7): a checkpoint of the committed state empties it, then the
                // completion is installed again from the start.
                checkpoint_now();
            }
            state.lock();
            zone.lock();
            require_live();
            // The checksum overlay checks the committed stripe count, so the zone changes only after it.
            // The map change joins the zone's in one transaction (J3, S1-7e).
            if (!persist_checksums(index, old_stripes, new_sums)
                || (update && !stage_index(indexes_.at(update->id), update->changes, update->context)))
            {
                // A completion that does not fit even emptied overlays fails (and poisons, as any
                // failure after admission does).
                require(!overlay_full, errc::no_space, "native index overlay cannot hold the completion");
                zone.unlock();
                state.unlock();
                continue;
            }
            // The tail reaches no slot here: the journal carries it until the next checkpoint writes it
            // to the slot the durable one does not reference (T2).
            auto& z = r.current;
            const auto before_length = z.tail.size();
            const bool changes = !z.tail.empty() || !tail.empty();
            z.sealed = old_stripes + full;
            z.tail = std::move(tail);
            if (changes)
            {
                r.change_tail();
            }
            z.state = state_after;
            const bool replaced = r.tail_replaced();
            const auto added = replaced ? z.tail.size() : z.tail.size() - before_length;
            r.completed_tail(before_length, replaced, tail_crc);
            for (const auto& sums : new_sums)
            {
                r.pending_sums.insert(r.pending_sums.end(), sums.begin(), sums.end());
            }
            if (full)
            {
                // The stripes completed: the next barrier flushes their members (J1).
                const std::scoped_lock lock(sync_->pending);
                std::fill(sync_->data_dirty.begin(), sync_->data_dirty.end(), true);
            }
            completion = mark_dirty(index, added + full * devices_.size() * sizeof(std::uint32_t));
            break;
        }
        zone.unlock();
        state.unlock();
        pin.reset();
    }
    catch (...)
    {
        poison();
        if (zone.owns_lock())
        {
            zone.unlock();
        }
        if (state.owns_lock())
        {
            state.unlock();
        }
        clear_busy(index);
        sync_->changed.notify_all();
        throw;
    }
    clear_busy(index);
    // The request is complete. Only FUA (and every write in the D8 build) commits before returning.
    if (fua || per_request_durability)
    {
        wait_durable(completion);
    }
    if (state_after == zone_state::full)
    {
        try
        {
            reclaim();
        }
        catch (...)
        {
            poison();
            throw;
        }
    }
    return relative;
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
    const operation op(*this);
    const std::shared_lock state(sync_->state);
    return read_locked(lba, blocks);
}

byte_buffer stripe_array::read_locked(std::uint64_t lba, std::uint32_t blocks) const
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
        read_segment(static_cast<std::uint32_t>(cursor / zone_bytes), offset, std::span(out).subspan(copied, count));
        copied += count;
        cursor += count;
    }
    return out;
}

// One zone's part of a read (6.2): a snapshot under the zone's lock, the I/O with only L4 shared and a
// pin on the band, then a generation and band check. A read that raced a reset or remap is redone
// against the new state, whatever it failed with; bytes past the write pointer read as zeros.
void stripe_array::read_segment(std::uint32_t index, std::uint64_t start, std::span<std::uint8_t> out) const
{
    for (;;)
    {
        const auto zone = snapshot(index, start);
        const band_pin pin(bands_, zone.band);
        std::ranges::fill(out, std::uint8_t{0});
        try
        {
            std::uint64_t offset = start;
            std::size_t copied = 0;
            while (copied < out.size() && offset < valid_bytes(zone))
            {
                auto count = std::min<std::uint64_t>(out.size() - copied, valid_bytes(zone) - offset);
                auto stripe = offset / stripe_bytes();
                auto in_stripe = offset % stripe_bytes();
                if (stripe < stripe_count(zone))
                {
                    const auto stripe_size = stripe_bytes();
                    if (store_.config().layout == raid_layout::stripe && count >= stripe_size && devices_.size() > 1)
                    {
                        // Bound each contiguous member run to one physical transfer.
                        const auto end_stripe =
                            std::min<std::uint64_t>(stripe_count(zone), stripe + member_transfer / unit_);
                        count = std::min(count, end_stripe * stripe_size - offset);
                        const auto end = offset + count;
                        const auto last = (end - 1) / stripe_size;
                        std::vector<std::vector<std::uint32_t>> sums;
                        for (auto i = stripe; i <= last; ++i)
                        {
                            sums.push_back(stripe_checksums(zone, i));
                        }
                        const auto band =
                            checked_mul(zone.band, checked_mul(geometry_.zone_blocks, geometry_.block_size));
                        for (const auto& dev : devices_)
                        {
                            require(static_cast<bool>(dev), errc::unavailable, "RAID0 read requires every member");
                        }
                        member_phase(
                            devices_,
                            [&](zoned_device& dev, std::size_t member)
                            {
                                const auto position = member * unit_;
                                const auto first = stripe + (in_stripe >= position + unit_);
                                const auto stop = last + (end > last * stripe_size + position);
                                if (first >= stop)
                                {
                                    return;
                                }
                                const auto size = (stop - first) * unit_;
                                auto bytes = dev.read(band + first * unit_, size);
                                require(bytes.size() == size, errc::io, "short contiguous stripe read");
                                for (auto i = first; i < stop; ++i)
                                {
                                    const auto shard = std::span(bytes).subspan((i - first) * unit_, unit_);
                                    require(
                                        crc32c(shard) == sums[i - stripe][member],
                                        errc::corrupt,
                                        "native stripe checksum mismatch"
                                    );
                                    const auto logical = i * stripe_size + position;
                                    const auto begin = std::max(offset, logical);
                                    const auto length = std::min(end, logical + unit_) - begin;
                                    std::copy_n(
                                        shard.begin() + static_cast<std::ptrdiff_t>(begin - logical),
                                        length,
                                        out.begin() + static_cast<std::ptrdiff_t>(copied + (begin - offset))
                                    );
                                }
                            }
                        );
                    }
                    else
                    {
                        count = std::min(count, stripe_bytes() - in_stripe);
                        read_stripe_range(zone, stripe, in_stripe, out.subspan(copied, count));
                    }
                }
                else
                {
                    count = std::min<std::uint64_t>(count, zone.tail.size() - in_stripe);
                    std::copy_n(
                        zone.tail.begin() + static_cast<std::ptrdiff_t>(in_stripe),
                        count,
                        out.begin() + static_cast<std::ptrdiff_t>(copied)
                    );
                }
                copied += count;
                offset += count;
            }
        }
        catch (const error&)
        {
            if (unchanged(index, zone))
            {
                throw;
            }
            continue;
        }
        if (unchanged(index, zone))
        {
            return;
        }
    }
}

void stripe_array::manage(std::uint32_t index, zone_op operation)
{
    manage_zone_op(index, operation);
}

void stripe_array::manage_zone_op(std::uint32_t index, zone_op kind, const std::shared_ptr<void>& lease)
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
    auto& z = r.current;
    require(kind != zone_op::open || z.state != zone_state::full, errc::invalid, "cannot open a full native zone");
    const bool is_open = z.state == zone_state::implicit_open || z.state == zone_state::explicit_open;
    const auto to = kind == zone_op::reset    ? zone_state::empty
                    : kind == zone_op::finish ? zone_state::full
                    : kind == zone_op::open   ? zone_state::explicit_open
                    : is_open                 ? (valid_bytes(z) ? zone_state::closed : zone_state::empty)
                                              : z.state;
    admit_state(z.state, to);
    // Reset and finish are durable on completion (2.2): the zone stays busy through a synchronous
    // commit (5.4), which also carries every earlier completion. Open and close are volatile.
    const bool durable = kind == zone_op::reset || kind == zone_op::finish;
    std::uint64_t completion = 0;
    try
    {
        if (kind == zone_op::reset)
        {
            // T1: a reset starts a new generation and keeps the tail version (4.7.3).
            z.generation = checked_add(z.generation, 1);
            z.sealed = 0;
            z.tail.clear();
            r.change_tail();
            r.pending_sums.clear();
            r.completed_tail(0, true, 0);
            if (z.band != no_band)
            {
                // Released live; reclaimed only once the reset is durable (B1).
                value_or_throw(bands_.transfer(z.band, index, band_allocator::no_owner));
                z.band = no_band;
            }
        }
        z.state = to;
        completion = mark_dirty(index);
        r.busy = durable;
    }
    catch (...)
    {
        poison();
        throw;
    }
    zone.unlock();
    state.unlock();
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
}

std::vector<stripe_zone_report> stripe_array::report_zones() const
{
    const std::shared_lock state(sync_->state);
    require_live();
    std::vector<stripe_zone_report> report;
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        const std::scoped_lock zone(*zones_[i].lock);
        const auto& z = zones_[i].current;
        auto start = checked_mul(i, zone_blocks());
        report.push_back(
            {z.generation, start, zone_blocks(), capacity_blocks(), checked_add(start, write_pointer(z)), z.state}
        );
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
    wait_durable(target);
}

void stripe_array::tick()
{
    require_live();
    std::uint64_t target = 0;
    {
        const std::scoped_lock lock(sync_->pending);
        if (sync_->completed == sync_->durable
            || std::chrono::steady_clock::now() - sync_->dirty_since < options_.commit_interval)
        {
            return;
        }
        target = sync_->completed;
    }
    wait_durable(target);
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
    else if (pending || journaled)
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

void stripe_array::scrub()
{
    exclusive_section section(*this);
    require_live();
    // Scrub checks durable state only, never uncommitted RAM bytes (4.7.4): it commits first, and no
    // request completes until it ends.
    bool pending = false;
    {
        const std::scoped_lock lock(sync_->pending);
        pending = sync_->completed != sync_->durable;
    }
    if (pending)
    {
        try
        {
            commit_captured(section.state, true);
        }
        catch (...)
        {
            poison();
            throw;
        }
    }
    require(!rebuild_, errc::resource, "native member rebuild is incomplete");
    store_.scrub();
    if (journal_writer_)
    {
        // Every copy of every group of this epoch (4.7.4).
        journal_writer_->scrub(store_, options_.journal_cache_bytes);
    }
    for (const auto& [id, item] : indexes_)
    {
        (void)id;
        item.tree->scrub();
    }
    for (std::uint32_t index = 0; index < zone_count_; ++index)
    {
        const auto& z = zones_[index].current;
        for (std::size_t i = 0; i < stripe_count(z); ++i)
        {
            (void)read_stripe(z, i, true);
        }
    }
    scrub_tails();
}

void stripe_array::repair_zone(std::uint32_t index)
{
    exclusive_section section(*this);
    require_mutable();
    require(can_write(), errc::read_only, "native repair needs all members writable");
    require(index < zone_count_, errc::bounds, "native repair zone out of bounds");
    try
    {
        if (stripe_count(mapping(index)) != 0)
        {
            remap(index, true, section.state);
        }
        // The checkpoint rewrites a tail on every member, to the slot it does not reference (T2). It
        // also retires the reference of a tail emptied by a journaled reset, whose old record scrub
        // would otherwise keep checking.
        if (!mapping(index).tail.empty() || zones_[index].tail_changed)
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
