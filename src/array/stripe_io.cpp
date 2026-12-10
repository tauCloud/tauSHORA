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
    if (index >= zone_count_ || zones_[index].current.band != zone.band)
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
    stripe_verification verification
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
            dev.write_run(offset, shards[i], true);
            if (verification == stripe_verification::on_commit)
            {
                dev.verify_run(offset, shards[i]);
            }
        }
    );
}

// Resets only bands that rule B1 allows: owned by neither the live nor the durable state, and
// unpinned. Then reconciles the finish and open state of owned bands.
bool stripe_array::reclaim(bool one_operation, std::uint32_t keep_open)
{
    bool changed = false;
    for (std::uint32_t member = 0; member < devices_.size(); ++member)
    {
        const auto& d = devices_[member];
        const auto nonempty = d->nonempty_zones();
        for (const auto& [i, physical] : nonempty)
        {
            if (i < physical_zones_ && bands_.reclaimable(i))
            {
                d->manage_zone(i, zone_op::reset);
                changed = true;
                if (one_operation)
                {
                    return true;
                }
            }
        }
        // A committed finish can precede a crash in the physical finish loop.
        for (std::uint32_t index = 0; index < zone_count_; ++index)
        {
            const auto& z = zones_[index].current;
            if (z.band == no_band)
            {
                continue;
            }
            auto found = nonempty.find(z.band);
            auto state = found == nonempty.end() ? zone_state::empty : found->second.state;
            bool pending = rebuild_ && rebuild_->targets.contains(member) && !rebuild_->done[index];
            if (!pending && z.state == zone_state::full && state != zone_state::full)
            {
                d->manage_zone(z.band, zone_op::finish);
                changed = true;
                if (one_operation)
                {
                    return true;
                }
            }
            else if (z.band != keep_open && (state == zone_state::implicit_open || state == zone_state::explicit_open))
            {
                d->manage_zone(z.band, zone_op::close);
                changed = true;
                if (one_operation)
                {
                    return true;
                }
            }
        }
    }
    return changed;
}

void stripe_array::ensure_band(std::uint32_t index, bool force)
{
    // Interrupted reset/copy can leave unreferenced open or active zones even
    // when this particular band's pointer is aligned. Release their resources.
    const auto& original = mapping(index);
    const auto band = original.band;
    reclaim(false, force ? no_band : band);
    auto expected = checked_mul(stripe_count(original), unit_);
    bool aligned = band != no_band;
    if (aligned)
    {
        for (const auto& d : devices_)
        {
            const auto zone = d->report_zone(band);
            aligned &= zone.wp == expected && zone.state != zone_state::full;
        }
    }
    if (aligned && !force)
    {
        return;
    }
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
        for (const auto& d : devices_)
        {
            d->manage_zone(spare, zone_op::close);
        }
    }
    // The old band stays durably owned until this commit (B1).
    install_band(index, spare, index);
    commit_zones();
    reclaim();
}

void stripe_array::write_locked(
    std::uint64_t lba,
    std::span<const std::uint8_t> bytes,
    const std::shared_ptr<void>& lease,
    const index_update* update,
    stripe_verification verification
)
{
    require(can_write() && checksum_ready(), errc::read_only, "native array is read-only");
    require(
        verification == stripe_verification::on_commit || (!update && store_.config().layout == raid_layout::stripe),
        errc::invalid,
        "verify-on-read requires a native paged RAID0 data write"
    );
    require(
        !bytes.empty()
            && bytes.size() <= (update ? indexed_write_limit(stripe_bytes()) : stripe_write_limit(verification))
            && bytes.size() % geometry_.block_size == 0,
        errc::invalid,
        "invalid native write size"
    );
    auto index64 = lba / zone_blocks();
    require(index64 < zone_count_, errc::bounds, "native write out of bounds");
    auto index = static_cast<std::uint32_t>(index64);
    auto relative = lba % zone_blocks();
    authorize_zone(index, lease);
    // Admission (5.2) validates everything before the zone changes; the zone is then mutated in place.
    const auto& old = mapping(index);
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
    const auto state = relative + bytes.size() / geometry_.block_size == capacity_blocks() ? zone_state::full
                       : old.state == zone_state::explicit_open                            ? zone_state::explicit_open
                                                                                           : zone_state::implicit_open;
    check_limits(index, state);
    const auto old_stripes = stripe_count(old);
    byte_buffer joined;
    auto buffered = bytes;
    if (!old.tail.empty())
    {
        joined.reserve(old.tail.size() + bytes.size());
        joined.insert(joined.end(), old.tail.begin(), old.tail.end());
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
    const auto generation = old.generation;
    try
    {
        // The checksum overlay checks the committed stripe count, so the zone changes only after it.
        // T2/T3: a tail record takes the version after the durable checkpoint's, computed after any
        // policy checkpoint the overlay asked for, so it never lands in the referenced slot.
        auto mutate = [&](std::uint64_t version)
        {
            auto& z = mapping(index);
            z.sealed = old_stripes + full;
            z.tail = std::move(tail);
            z.tail_version = version;
            set_state(index, state);
        };
        auto next_version = [&] { return checked_add(zones_[index].committed_tail_version, 1); };
        std::optional<checkpoint_store::dependent_writes> data;
        std::optional<band_pin> pin;
        if (full)
        {
            ensure_band(index);
            const auto band = mapping(index).band;
            pin.emplace(bands_, band);
            bool share = update && new_sums.size() <= paged_index::max_changes;
            for (std::size_t i = 0; share && i < devices_.size(); ++i)
            {
                share = store_.shares_flush_domain(i, *devices_[i]);
            }
            if (share)
            {
                const auto address = checked_add(
                    checked_mul(band, checked_mul(geometry_.zone_blocks, geometry_.block_size)),
                    checked_mul(old_stripes, unit_)
                );
                data.emplace(
                    checkpoint_store::dependent_writes{
                        [&, address](std::size_t i) { devices_[i]->write_run(address, encoded[i], false); },
                        [&, address](std::size_t i)
                        {
                            if (verification == stripe_verification::on_commit)
                            {
                                devices_[i]->verify_run(address, encoded[i]);
                            }
                        }
                    }
                );
            }
            else
            {
                write_stripe(band, old_stripes, encoded, verification);
                for (const auto& dev : devices_)
                {
                    dev->manage_zone(band, zone_op::close);
                }
            }
        }
        const auto* dependent = data ? &*data : nullptr;
        if (update)
        {
            // Block maps still publish at every request (until S1-7e), so this write checkpoints.
            // Only inactive tail slots and fresh COW pages can be written before the root.
            // Holding the array lock keeps the checksum and map publishers in one generation.
            auto publish_map = [&]
            {
                const auto version = next_version();
                const auto record = encode_tail(index, generation, version, tail);
                std::optional<checkpoint_store::auxiliary_page> replica;
                if (!record.empty())
                {
                    replica = checkpoint_store::auxiliary_page{tail_offset(index, version), record};
                }
                indexes_.at(update->id)
                    .tree->apply_joined(
                        update->changes,
                        update->context,
                        index_publisher(
                            update->id,
                            [&]
                            {
                                mutate(version);
                                publish(dependent);
                            }
                        ),
                        replica
                    );
            };
            persist_checksums(index, old_stripes, new_sums, publish_map);
        }
        else
        {
            persist_checksums(index, old_stripes, new_sums);
            const auto version = next_version();
            const auto record = encode_tail(index, generation, version, tail);
            if (!record.empty())
            {
                // The tail-slot barrier: durable before the transaction completes the request.
                store_.write_auxiliary(tail_offset(index, version), record);
            }
            mutate(version);
            commit_zones();
        }
        pin.reset();
        if (mapping(index).state == zone_state::full)
        {
            reclaim();
        }
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

void stripe_array::write(std::uint64_t lba, std::span<const std::uint8_t> bytes)
{
    std::scoped_lock lock(mutex_);
    write_locked(lba, bytes);
}

std::uint64_t stripe_array::append(std::uint32_t zone, std::span<const std::uint8_t> bytes)
{
    std::scoped_lock lock(mutex_);
    require(zone < zone_count_, errc::bounds, "native append zone out of bounds");
    require(mapping(zone).state != zone_state::full, errc::invalid, "cannot append to a full native zone");
    auto lba = checked_add(checked_mul(zone, zone_blocks()), write_pointer(mapping(zone)));
    write_locked(lba, bytes);
    return lba;
}

byte_buffer stripe_array::read(std::uint64_t lba, std::uint32_t blocks) const
{
    std::scoped_lock lock(mutex_);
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
        const auto& zone = mapping(static_cast<std::uint32_t>(cursor / zone_bytes));
        auto offset = cursor % zone_bytes;
        auto count = std::min<std::uint64_t>(out.size() - copied, zone_bytes - offset);
        if (offset < valid_bytes(zone))
        {
            count = std::min(count, valid_bytes(zone) - offset);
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
                    const auto band = checked_mul(zone.band, checked_mul(geometry_.zone_blocks, geometry_.block_size));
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
                    read_stripe_range(zone, stripe, in_stripe, std::span(out).subspan(copied, count));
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
        }
        copied += count;
        cursor += count;
    }
    return out;
}

void stripe_array::manage(std::uint32_t index, zone_op operation)
{
    std::scoped_lock lock(mutex_);
    manage_locked(index, operation);
}

void stripe_array::manage_locked(std::uint32_t index, zone_op operation, const std::shared_ptr<void>& lease)
{
    require(can_write() && checksum_ready(), errc::read_only, "native array is read-only");
    require(index < zone_count_, errc::bounds, "native management zone out of bounds");
    authorize_zone(index, lease);
    auto& z = mapping(index);
    require(
        operation == zone_op::reset || operation == zone_op::finish || operation == zone_op::open
            || operation == zone_op::close,
        errc::unsupported,
        "unsupported native zone operation"
    );
    require(operation != zone_op::open || z.state != zone_state::full, errc::invalid, "cannot open a full native zone");
    if (operation == zone_op::open)
    {
        check_limits(index, zone_state::explicit_open);
    }
    try
    {
        switch (operation)
        {
            case zone_op::reset:
                // T1: a reset starts a new generation and keeps the tail version (4.7.3).
                z.generation = checked_add(z.generation, 1);
                z.sealed = 0;
                z.tail.clear();
                if (z.band != no_band)
                {
                    // Released live; reclaimed only once the reset is durable (B1).
                    value_or_throw(bands_.transfer(z.band, index, band_allocator::no_owner));
                    z.band = no_band;
                }
                set_state(index, zone_state::empty);
                break;
            case zone_op::finish:
                set_state(index, zone_state::full);
                break;
            case zone_op::open:
                set_state(index, zone_state::explicit_open);
                break;
            default:
                if (z.state == zone_state::implicit_open || z.state == zone_state::explicit_open)
                {
                    set_state(index, valid_bytes(z) ? zone_state::closed : zone_state::empty);
                }
                break;
        }
        mark_dirty(index);
        commit_zones();
        if (operation == zone_op::reset || operation == zone_op::finish || operation == zone_op::close)
        {
            reclaim();
        }
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

std::vector<stripe_zone_report> stripe_array::report_zones() const
{
    std::scoped_lock lock(mutex_);
    require_live();
    std::vector<stripe_zone_report> report;
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        const auto& z = zones_[i].current;
        auto start = checked_mul(i, zone_blocks());
        report.push_back(
            {z.generation, start, zone_blocks(), capacity_blocks(), checked_add(start, write_pointer(z)), z.state}
        );
    }
    return report;
}

void stripe_array::flush() const
{
    std::scoped_lock lock(mutex_);
    require_live();
    // Every successful mutation already waited for all data and metadata barriers.
}

void stripe_array::scrub() const
{
    std::scoped_lock lock(mutex_);
    require_live();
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
        // A tail replay took from the journal has no verified slot until the recovery checkpoint
        // rewrites it; a read-only assembly keeps it in RAM only (4.6 step 7).
        if (!z.tail.empty() && !zones_[index].replayed_tail)
        {
            (void)recover_tail(index, z, static_cast<std::uint32_t>(z.tail.size()), crc32c(z.tail), true);
        }
    }
}

void stripe_array::repair_zone(std::uint32_t index)
{
    std::scoped_lock lock(mutex_);
    require(can_write(), errc::read_only, "native repair needs all members writable");
    require(index < zone_count_, errc::bounds, "native repair zone out of bounds");
    try
    {
        if (stripe_count(mapping(index)) != 0)
        {
            ensure_band(index, true);
        }
        auto& z = mapping(index);
        if (!z.tail.empty())
        {
            // T2: never the slot the durable checkpoint references.
            z.tail_version = checked_add(zones_[index].committed_tail_version, 1);
            mark_dirty(index);
            persist_tail(index, z);
            publish();
        }
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}
} // namespace tau::shora
