#include "staging.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <ranges>

namespace tau::shora
{
namespace
{
// A contiguous Format 3 replacement costs at most one slot per page for
// the new data, even if placement splits it at every page. The two kept
// edges add at most one mapping and four proof slots after recycling
// the old records. A merged predecessor can add two more proofs. These
// bounds include migrated, proofless runs of up to 1 MiB (16 cuts).
constexpr std::size_t edge_slots = 7;
constexpr std::size_t staged_slots = 1 + edge_slots;

std::size_t window_slots(std::size_t pages)
{
    return pages ? pages + edge_slots : 0;
}
} // namespace

std::size_t shora_fs::reserved_slots() const
{
    if (version_ != 3)
    {
        return 0;
    }
    return window_slots(appending_.size() / page) + (stage_ ? stage_->dirty.size() * staged_slots : 0);
}

bool shora_fs::can_defer(std::size_t extra) const
{
    if (version_ != 3)
    {
        return true;
    }
    const auto pending = reserved_slots() + extra;
    if (pending > free_.size() + (limit_ - high_))
    {
        return false;
    }
    // A small arena can run out of physical COW pages before logical
    // slots. Once even a pair of scattered updates could fill the free
    // pages, stop deferring. The real edit, not this estimate, decides
    // admission. A leaf holds 32 slot pairs and a branch fans out by 64.
    auto active = (std::max<std::size_t>(high_, high_ - free_.size() + pending) + 31) / 32;
    auto used = active;
    for (auto n = (limit_ + 31) / 32; n > 1; n = (n + 63) / 64)
    {
        active = (active + 63) / 64;
        used += active;
    }
    return used + 2 * staged_slots <= limit_ / slots_per_page;
}

// Match the hard evacuation floor in place(). An overwrite needs
// fresh space until its mapping is published. With a reserved zone GC
// can reclaim dead extents, even at high occupancy. Smaller volumes
// must fund buffered writes from their current writable tails.
bool shora_fs::can_defer_bytes(std::uint64_t bytes) const
{
    if (version_ != 3)
    {
        return true;
    }
    const auto zones = streams_.size();
    const auto budget = (zones - (zones >= 4 ? 1 : 0)) * zone_capacity_bytes_;
    const auto pending = appending_.size() + (stage_ ? stage_->stats.dirty : 0);
    const auto occupied = zones >= 4 ? counters_.live : stats().written;
    const auto free = budget - std::min(budget, occupied);
    return pending <= free && bytes <= free - pending;
}

shora_fs::staging::staging(std::shared_ptr<storage_device> scratch)
    : device(std::move(scratch))
{
    require(device && device->size() >= 2 * page && device->size() % page == 0, errc::invalid, "invalid staging area");
    lease = device->try_acquire_writer();
    require(static_cast<bool>(lease), errc::resource, "exclusive staging writer required");
    stats.capacity = device->size();
    // Limit the initial backlog even on multi-GiB devices. Later syncs
    // tune it to the actual publication cost on this mount.
    ceiling = stats.capacity >= 128_KiB ? stats.capacity / 4 * 3 : stats.capacity / 2;
    // Bound the amount of work left for a sync independently of the hard
    // capacity. Small hot-set syncs do not predict the cost of a full queue.
    ceiling = std::min<std::uint64_t>({ceiling, 64_MiB, 16_MiB + stats.capacity / 32});
    stats.threshold = paced() ? 8_MiB : ceiling;
    free_slots = stats.capacity / page;
    const auto count = (free_slots + 15) / 16;
    groups.resize(count);
    // A failed publication must be able to return every slot without
    // allocating memory, even when all groups become partial.
    whole.reserve(count);
    partial.reserve(count);
    for (auto i = count; i-- > 0;)
    {
        if (auto pages = free_slots - i * 16; pages < 16)
        {
            groups[i].mask = (1U << pages) - 1;
            partial.push_back(i);
        }
        else
        {
            groups[i].mask = UINT16_MAX;
            whole.push_back(i);
        }
    }
}

void shora_fs::staging::observe(std::uint64_t bytes, clock::duration elapsed)
{
    if (!paced() || !bytes)
    {
        return;
    }
    // A full pack of 64 isolated pages is only 256 KiB. Accumulate
    // successful publications across worker and sync calls, excluding
    // the idle time between them. Bound the numerator before scaling.
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
    sample_bytes += bytes;
    sample_ns = std::min<std::uint64_t>(10'000'000'000ULL, sample_ns + ns);
    if (sample_bytes < 512_KiB)
    {
        return;
    }
    // Target about 100 ms of publication work. One slow seek or GC
    // must not permanently collapse the coalescing window.
    const auto sample = std::clamp<std::uint64_t>(sample_ns * 1_MiB / sample_bytes, 1'000'000, 100'000'000);
    sample_bytes = 0;
    sample_ns = 0;
    auto& cost = stats.cost_ns_per_mib;
    cost = cost ? (cost * 7 + sample) / 8 : sample;
    stats.threshold = std::clamp<std::uint64_t>(100'000'000ULL * 1_MiB / cost / page * page, 4_MiB, 8_MiB);
}

void shora_fs::enable_append_batching(
    bool pipeline,
    std::size_t append_window,
    bool defer_band_close,
    bool align_window
)
{
    require(!catalogue_, errc::unsupported, "deferred windows disable history capture");
    require(writable_ && !per_request_durability, errc::unsupported, "append batching requires write-back mode");
    require(appending_.empty(), errc::resource, "append stream busy");
    const auto limit = pipeline ? 8_MiB : run_bytes;
    require(
        !append_window
            || (format_version() == 3 && pipeline && append_window >= 2_MiB && append_window <= limit
                && append_window % 1_MiB == 0),
        errc::invalid,
        "a 2..8 MiB append window requires a Format 3 write pipeline"
    );
    require(
        !defer_band_close || (pipeline && format_version() == 3 && array_.format_version() == 9),
        errc::invalid,
        "deferred band close requires a Format 3 write pipeline on native v9"
    );
    require(!align_window || append_window, errc::invalid, "alignment requires an append window");
    appending_.reserve(limit);
    align_window_ = align_window;
    defer_band_close_ = defer_band_close;
    append_window_ = append_window;
    append_limit_ = limit;
}

bool shora_fs::pending_data(std::uint64_t ino) const
{
    if (append_ino_ == ino && !appending_.empty())
    {
        return true;
    }
    if (!stage_)
    {
        return false;
    }
    const auto it = stage_->dirty.lower_bound({ino, 0});
    return it != stage_->dirty.end() && it->first.first == ino;
}

shora_fs::file shora_fs::visible(const file& info) const
{
    auto result = info;
    const bool buffered = info.ino == append_ino_ && !appending_.empty();
    if (buffered && window_offset_ == info.size)
    {
        result.size += appending_.size();
        result.allocated += appending_.size();
    }
    // Match the visible bytes. stamp_content clears the committed bits
    // together with the corresponding extent edit when the data drains.
    if (format_version() == 3 && !info.directory && (info.attrs.mode & 06000U) && pending_data(info.ino))
    {
        result.attrs.mode &= ~06000U;
    }
    return result;
}

void shora_fs::drain_append()
{
    if (appending_.empty())
    {
        return;
    }
    // Keep the entire visible tail until its single extent edit succeeds.
    const bool append = window_offset_ == nodes_.at(append_ino_).info.size;
    write_through(append_ino_, window_offset_, appending_, window_slots(appending_.size() / page));
    ++(append ? counters_.append_batches : counters_.overwrite_batches);
    (append ? counters_.append_bytes : counters_.overwrite_bytes) += appending_.size();
    appending_.clear();
    append_ino_ = 0;
}

void shora_fs::enable_staging(std::shared_ptr<storage_device> scratch, bool cache_edits, std::size_t audit_nodes)
{
    require(!catalogue_, errc::unsupported, "deferred windows disable history capture");
    require(writable_ && !per_request_durability, errc::unsupported, "staging requires write-back mode");
    require(!stage_, errc::resource, "staging already attached");
    require(
        !cache_edits || (version_ == 3 && scratch && scratch->size() >= 1_MiB),
        errc::invalid,
        "edit cache requires Format 3 and at least 1 MiB of staging"
    );
    require(
        !audit_nodes
            || (version_ == 3 && scratch && scratch->size() >= 16_MiB && audit_nodes >= 256 && audit_nodes <= 65536),
        errc::invalid,
        "GC audit slices require Format 3, 16 MiB staging and a budget of 256..65536 nodes"
    );
    stage_ = std::make_unique<staging>(std::move(scratch));
    stage_->audit_nodes = audit_nodes;
    stage_->stats.cache_edits = cache_edits;
}

shora_fs::staging_statistics shora_fs::staging_stats() const
{
    return stage_ ? stage_->stats : staging_statistics{};
}

// A wide request takes a whole group if possible. Small overwrites
// fill holes first, keeping other groups available for burst traffic.
std::uint64_t shora_fs::staging::take_slot(bool wide)
{
    if (partial.empty() || (wide && !whole.empty()))
    {
        const auto i = whole.back();
        whole.pop_back();
        groups[i].index = partial.size();
        partial.push_back(i);
    }
    const auto i = partial.back();
    auto& mask = groups[i].mask;
    const auto bit = std::countr_zero(mask);
    mask &= mask - 1;
    if (!mask)
    {
        partial.pop_back();
    }
    --free_slots;
    return (16 * i + bit) * page;
}

void shora_fs::staging::release_slot(std::uint64_t slot)
{
    const auto i = slot / 64_KiB;
    auto& block = groups[i];
    if (!block.mask)
    {
        block.index = partial.size();
        partial.push_back(i);
    }
    block.mask |= 1U << (slot / page % 16);
    if (block.mask == UINT16_MAX)
    {
        const auto last = partial.back();
        partial[block.index] = last;
        groups[last].index = block.index;
        partial.pop_back();
        whole.push_back(i);
    }
    ++free_slots;
}

void shora_fs::staging::erase(pages::iterator it)
{
    release_slot(it->second.slot);
    order.erase(it->second.age);
    dirty.erase(it);
    stats.dirty -= page;
}

byte_buffer shora_fs::staging::load(const entry& e)
{
    try
    {
        ++stats.slot_reads;
        auto bytes = device->read(e.slot, page);
        require(bytes.size() == page && crc32c(bytes) == e.crc, errc::io, "dirty staging page lost or corrupt");
        return bytes;
    }
    catch (...)
    {
        ++stats.failures;
        throw;
    }
}

void shora_fs::staging::store(
    std::uint64_t ino,
    std::uint64_t offset,
    std::span<const std::uint8_t> aligned,
    bool recent
)
{
    // A stream of adjacent page-sized calls gets at most one admission.
    recent =
        recent && (previous.first != ino || (previous.second + page != offset && offset + page != previous.second));
    previous = {ino, offset};
    // Reserve fresh slots without changing the live map. On a short write
    // even an older, overlapping multi-page request remains wholly visible.
    // An unaligned 64 KiB request can span seventeen pages.
    std::array<std::uint64_t, 17> slots{};
    const auto count = aligned.size() / page;
    require(count && count <= slots.size() && count <= free_slots, errc::bounds, "invalid staging reservation");
    for (std::size_t i = 0; i < count; ++i)
    {
        slots[i] = take_slot(i == 0 && count >= 16);
    }
    pages next;
    fifo additions;
    try
    {
        for (std::size_t i = 0; i < count;)
        {
            auto end = i + 1;
            while (stats.capacity >= 1_MiB && end < count && end - i < 16 && slots[end] == slots[end - 1] + page)
            {
                ++end;
            }
            ++stats.slot_writes;
            device->write(slots[i], aligned.subspan(i * page, (end - i) * page));
            i = end;
        }

        // Replacing a hot page needs neither a new tree node nor a
        // new FIFO node. Preserve its original age and publish last.
        if (count == 1)
        {
            if (auto it = dirty.find({ino, offset}); it != dirty.end())
            {
                auto& old = it->second;
                const auto crc = crc32c(aligned);
                release_slot(old.slot);
                old.slot = slots[0];
                old.crc = crc;
                old.recent = recent;
                stats.staged += page;
                stats.replaced += page;
                ++stats.fast_replacements;
                return;
            }
        }
        const auto now = clock::now();
        for (std::size_t i = 0; i < count; ++i)
        {
            additions.emplace_back(ino, offset + i * page);
            auto age = std::prev(additions.end());
            next.emplace(*age, entry{slots[i], crc32c(aligned.subspan(i * page, page)), recent, now, age});
        }
    }
    catch (...)
    {
        for (std::size_t i = 0; i < count; ++i)
        {
            release_slot(slots[i]);
        }
        ++stats.failures;
        throw;
    }
    for (auto& item : next)
    {
        if (auto old = dirty.find(item.first); old != dirty.end())
        {
            // A frequently replaced page must still age out under a continuous load.
            item.second.since = old->second.since;
            additions.erase(item.second.age);
            item.second.age = old->second.age;
            release_slot(old->second.slot);
            dirty.erase(old);
            stats.dirty -= page;
            stats.replaced += page;
        }
    }
    stats.staged += next.size() * page;
    stats.dirty += next.size() * page;
    stats.peak = std::max(stats.peak, stats.dirty);
    order.splice(order.end(), additions);
    dirty.merge(next);
}

void shora_fs::staging::overlay(pages::iterator first, pages::iterator after, std::span<std::uint8_t> data)
{
    const auto base = first->first.second;
    try
    {
        while (first != after)
        {
            const auto slot = first->second.slot;
            const auto offset = first->first.second;
            auto end = std::next(first);
            std::size_t size = page;
            while (stats.capacity >= 1_MiB && size < 64_KiB && end != after && end->second.slot == slot + size
                   && end->first.second == offset + size)
            {
                size += page;
                ++end;
            }
            ++stats.slot_reads;
            auto bytes = device->read(slot, size);
            require(bytes.size() == size, errc::io, "short staging run");
            for (; first != end; ++first)
            {
                auto part = std::span(bytes).subspan(first->second.slot - slot, page);
                require(crc32c(part) == first->second.crc, errc::io, "dirty staging page corrupt");
            }
            std::ranges::copy(bytes, data.subspan(offset - base).begin());
        }
    }
    catch (...)
    {
        ++stats.failures;
        throw;
    }
}

// All ranges were checked before placement. A GC turn can change
// physical addresses, so look up the current records under the guard.
// Preserve untouched chains between edits. Only their last predecessor
// needs a new link, even if two writes are a gigabyte apart.
void shora_fs::staging::splice(
    shora_fs& fs,
    inode& item,
    std::span<const append> plan,
    std::span<const std::uint8_t> payload
)
{
    edit tx(fs);
    auto& records = item.edit_extents();
    std::vector<runs::iterator> removed;
    for (const auto& piece : plan)
    {
        auto it = std::prev(records.upper_bound(piece.logical));
        const auto stop = piece.logical + piece.bytes.size();
        for (; it != records.end() && it->first < stop; ++it)
        {
            if (removed.empty() || removed.back() != it)
            {
                removed.push_back(it);
                tx.released.push_back(it->second.slot);
            }
        }
    }
    runs added;
    auto budget = fs.proof_bytes_;
    std::uint64_t old_bytes = 0;
    std::uint64_t new_bytes = 0;
    auto stage = [&](extent run)
    {
        new_bytes += run.physical();
        run.slot = tx.allocate();
        fs.admit_proofs(run, budget);
        const auto inserted = added.emplace(run.offset, std::move(run)).second;
        require(inserted, errc::corrupt, "overlapping splice");
    };
    auto slice = plan.begin();
    for (auto it : removed)
    {
        const auto& old = it->second;
        old_bytes += old.physical();
        auto pos = old.offset;
        while (slice != plan.end() && slice->logical < old.end())
        {
            if (slice->logical > pos)
            {
                stage(old.slice(pos - old.offset, slice->logical - pos, fs.sectors_));
            }
            pos = slice->logical + slice->bytes.size();
            if (pos > old.end())
            {
                break;
            }
            ++slice;
        }
        if (pos < old.end())
        {
            stage(old.slice(pos - old.offset, old.end() - pos, fs.sectors_));
        }
    }
    const auto zone = fs.array_.report_volume_zone(fs.volume_, plan.front().lba / fs.zone_length_);
    for (const auto& piece : plan)
    {
        extent run{piece.logical, piece.bytes.size(), piece.lba, zone.generation};
        run.extend(piece.bytes);
        stage(std::move(run));
    }
    require(old_bytes == new_bytes, errc::corrupt, "splice allocation changed");

    const auto ino = item.info.ino;
    auto head = first_run(item);
    auto first = added.begin();
    for (auto it = removed.begin(); it != removed.end();)
    {
        const auto begin = *it;
        auto after = std::next(*it++);
        while (it != removed.end() && *it == after)
        {
            ++after;
            ++it;
        }
        auto link = after == records.end() ? none : after->second.slot;
        auto last = after == records.end() ? added.end() : added.lower_bound(after->first);
        for (auto current = last; current != first;)
        {
            const auto& run = (--current)->second;
            tx.put_extent(ino, run, link);
            link = run.slot;
        }
        if (begin == records.begin())
        {
            head = link;
        }
        else
        {
            tx.put_extent(ino, std::prev(begin)->second, link);
        }
        first = last;
    }
    tx.put_inode(item, fs.next_slot(ino), head);
    const append combined{plan.front().lba, payload};
    tx.publish(std::span(&combined, 1));
    for (auto it : removed)
    {
        fs.account(it->second, false);
        records.erase(it);
    }
    for (const auto& run : added | std::views::values)
    {
        fs.account(run, true);
    }
    records.merge(added);
    fs.changed(item);
}

// Publish a bounded set of disjoint overwrites in one physical append.
// Only bridge fully mapped ranges with trusted page CRCs. Every other
// case falls back to the ordinary single-range drain.
bool shora_fs::staging::pack(shora_fs& fs, pages::iterator first, std::size_t limit)
{
    const auto [ino, start] = first->first;
    auto& item = fs.nodes_.at(ino);
    const bool tree = fs.format_version() == 3;
    if (item.info.allocated < item.info.size || (tree ? item.tree_root == none : item.extents().empty()))
    {
        return false;
    }
    limit = std::min<std::size_t>(limit, 4_MiB);
    auto after = first;
    auto end = start;
    std::size_t bytes = 0;
    std::vector<pages::iterator> ranges;
    while (after != dirty.end() && after->first.first == ino && bytes < limit)
    {
        const auto offset = after->first.second;
        if (offset + page > item.info.size || (!paced() && offset - start >= 16_MiB))
        {
            break;
        }
        if (offset != end || ranges.empty() || offset - ranges.back()->first.second == run_bytes)
        {
            if (ranges.size() == 64)
            {
                break;
            }
            ranges.push_back(after);
        }
        end = offset + page;
        bytes += page;
        ++after;
    }
    if (bytes == end - start || ranges.size() < 2)
    {
        return false;
    }
    std::size_t records = 0;
    auto pos = start;
    // Small arenas use the original contiguous edit. The wide path
    // skips entire untouched chains and charges only affected records.
    auto uncovered = first;
    while (pos < end && records < 256)
    {
        if (tree || paced())
        {
            while (uncovered != after && uncovered->first.second + page <= pos)
            {
                ++uncovered;
            }
            if (uncovered == after)
            {
                break;
            }
            pos = std::max(pos, uncovered->first.second);
        }
        if (tree)
        {
            // Only carry a logical boundary across place(). Any GC assist
            // can change the physical addresses before the actual cut.
            pos = fs.tree_end(item, pos);
            if (!pos)
            {
                return false;
            }
            ++records;
            continue;
        }
        auto it = item.extents().upper_bound(pos);
        if (it == item.extents().begin())
        {
            return false;
        }
        --it;
        if (it->second.end() <= pos || it->second.prefixes.empty())
        {
            return false;
        }
        pos = it->second.end();
        ++records;
    }
    // Fragmented files can exhaust the old-record budget well before
    // the byte limit. Keep the verified prefix instead of draining each
    // scattered page separately. The suffix stays in the dirty map.
    while (end > pos)
    {
        --after;
        if (ranges.back() == after)
        {
            ranges.pop_back();
        }
        bytes -= page;
        if (ranges.size() < 2)
        {
            return false;
        }
        end = std::prev(after)->first.second + page;
    }
    // With reserve loans, place() can assist GC and replan under the
    // guard. It relocates existing extents without editing their logical
    // ranges. Still require one physical zone for the entire splice.
    if (fs.tails_.unreserved < bytes)
    {
        const auto space = fs.stats();
        if (space.capacity - space.written - space.reserve < bytes
            && (fs.streams_.size() < 20 || space.capacity - space.live < space.capacity / fs.streams_.size() + bytes))
        {
            return false;
        }
    }
    // A tree splice also needs space for the checksums of new pieces
    // and both retained edges, including migrated single-CRC extents.
    if (fs.free_.size() + fs.limit_ - fs.high_ < (tree ? 8 : 2) * ranges.size())
    {
        return false;
    }
    byte_buffer data(bytes);
    auto plan = fs.place(data, stream::hot, tree);
    const auto lba = plan.front().lba;
    if (!tree && lba / fs.zone_length_ != plan.back().lba / fs.zone_length_)
    {
        return false;
    }
    if (tree)
    {
        // A one-page fallback can go to the cold stream and leave the
        // same short hot tail blocking every later pack. Use exactly the
        // first zone's prefix. The suffix keeps its slots, age and credit.
        std::size_t prefix = 0;
        for (const auto& piece : plan)
        {
            require(piece.lba / fs.zone_length_ == lba / fs.zone_length_, errc::corrupt, "cross-zone staging prefix");
            prefix += piece.bytes.size();
        }
        require(prefix && prefix % page == 0, errc::corrupt, "unaligned staging prefix");
        while (bytes > prefix)
        {
            --after;
            if (ranges.back() == after)
            {
                ranges.pop_back();
            }
            bytes -= page;
        }
        end = std::prev(after)->first.second + page;
        data.resize(bytes);
    }
    plan.clear();
    ranges.push_back(after);
    std::size_t used = 0;
    for (std::size_t i = 1; i < ranges.size(); ++i)
    {
        auto lo = ranges[i - 1];
        auto hi = ranges[i];
        const auto offset = lo->first.second;
        auto part = std::span(data).subspan(used, std::prev(hi)->first.second + page - offset);
        overlay(lo, hi, part);
        plan.push_back({lba + used / fs.array_.block_size(), part, offset});
        used += part.size();
    }
    if (!tree && paced())
    {
        splice(fs, item, plan, data);
    }
    else
    {
        fs.replace(item, start, end, item.info.size, plan, data, bytes / page * staged_slots);
    }
    auto& current = fs.streams_.at(lba / fs.zone_length_);
    if (current == stream::cold)
    {
        fs.counters_.mixed_bytes += bytes;
    }
    current = stream::hot;
    fs.counters_.hot_bytes += bytes;
    for (const auto& piece : plan)
    {
        const auto last = (piece.logical + piece.bytes.size() - 1) / region_size;
        for (auto region = piece.logical / region_size; region <= last; ++region)
        {
            fs.history_[fs.bucket(ino, region)] = {ino, region, fs.clock_ + 1, true};
        }
    }
    ++fs.clock_;
    while (first != after)
    {
        erase(first++);
    }
    stats.drained += bytes;
    stats.packed_ranges += plan.size();
    ++stats.packed_runs;
    ++stats.runs;
    return true;
}

void shora_fs::staging::destage(shora_fs& fs, pages::iterator first, std::size_t limit)
{
    for (;;)
    {
        try
        {
            publish_range(fs, first, limit);
            return;
        }
        catch (const edit_too_wide&)
        {
            // Only a refusal before submission can be retried. The dirty
            // map still owns every byte and every reservation.
            if (limit <= page)
            {
                throw;
            }
            limit /= 2;
        }
    }
}

void shora_fs::staging::publish_range(shora_fs& fs, pages::iterator first, std::size_t limit)
{
    auto start = clock::now();
    const auto backlog = stats.dirty;
    if (fs.append_limit_ > run_bytes && stats.capacity >= 1_MiB && pack(fs, first, limit))
    {
        observe(backlog - stats.dirty, clock::now() - start);
        return;
    }
    auto [ino, offset] = first->first;
    // Combine dense overwrites on allocated data. Only bridge small gaps
    // with checked HDD data and never materialize holes in a sparse file.
    const auto& info = fs.nodes_.at(ino).info;
    bool bridge = stats.capacity >= 128_KiB && info.allocated >= info.size;
    if (bridge && fs.streams_.size() < 4)
    {
        // Filling clean gaps can consume up to a quarter of this pass.
        bridge = fs.can_defer_bytes(limit / 4);
    }
    if (bridge && fs.tails_.unreserved < limit)
    {
        const auto space = fs.stats();
        bridge = space.capacity - space.written - space.reserve >= limit;
    }
    auto after = first;
    std::size_t span = 0;
    std::size_t count = 0;
    std::size_t scanned = 0;
    std::size_t previous = 0;
    for (auto it = first; it != dirty.end() && it->first.first == ino; ++it)
    {
        auto end = it->first.second - offset + page;
        if (end > limit || end - previous > (bridge ? 5 : 1) * page)
        {
            break;
        }
        ++scanned;
        previous = end;
        if (end == scanned * page || (end >= 8 * page && scanned * page * 4 >= end * 3))
        {
            span = end;
            count = scanned;
            after = std::next(it);
        }
    }
    byte_buffer data;
    if (span > count * page)
    {
        data = fs.uncached(ino, offset, span);
    }
    data.resize(span);
    overlay(first, after, data);
    // Do not publish padding beyond EOF. GC only moves the prior HDD
    // contents. A failed HDD publication leaves the overlay intact.
    const auto length = std::min<std::uint64_t>(data.size(), fs.nodes_.at(ino).info.size - offset);
    // Bridging only accepts >= 75% dirty spans of at least eight pages.
    // The same per-dirty-page credit covers those clean gaps as well.
    fs.write_through(ino, offset, std::span(data).first(length), count * staged_slots);
    while (first != after)
    {
        erase(first++);
    }
    ++stats.runs;
    stats.drained += count * page;
    stats.filled += span - count * page;
    const auto elapsed = clock::now() - start;
    observe(backlog - stats.dirty, elapsed);
    slow = elapsed >= std::chrono::milliseconds(10);
}

void shora_fs::drain_staged(std::uint64_t ino)
{
    if (!stage_)
    {
        return;
    }
    auto& s = *stage_;
    for (;;)
    {
        auto it = s.dirty.lower_bound({ino, 0});
        if (it == s.dirty.end() || (ino && it->first.first != ino))
        {
            return;
        }
        const auto limit = s.stats.capacity >= 1_MiB ? std::max(run_bytes, append_limit_) : run_bytes;
        s.destage(*this, it, limit);
    }
}

void shora_fs::discard_staged(std::uint64_t ino)
{
    if (stage_)
    {
        auto& s = *stage_;
        auto it = s.dirty.lower_bound({ino, 0});
        while (it != s.dirty.end() && it->first.first == ino)
        {
            s.erase(it++);
        }
    }
}

bool shora_fs::paced_gc() const
{
    return incremental_gc() && streams_.size() >= 20 && stage_ && stage_->paced();
}

// Recheck before publishing a large bypass window as well as on the
// staged path. Use the current request class: cumulative byte ratios
// remain stale for an entire burst after a long sequential transfer.
void shora_fs::pace_admission(bool streaming)
{
    if (!paced_gc())
    {
        return;
    }
    const auto& stats = stage_->stats;
    const auto admitted = stats.staged + stats.bypass_overwrites;
    if (streaming == streaming_ && (!admitted || admitted < gc_interval_))
    {
        return;
    }
    streaming_ = streaming;
    if (tails_.unreserved)
    {
        // At least one entire zone is available beyond the maximum
        // reserve. A paced pass would stop at the admission threshold.
        gc_interval_ = admitted + 1_MiB;
        return;
    }
    const auto reports = array_.report_volume(volume_);
    const auto capacity = reports.front().capacity;
    std::uint64_t largest = 0;
    for (const auto& z : reports)
    {
        largest = std::max(largest, z.capacity - (z.wp - z.start));
    }
    const auto margin = largest > capacity / 2 ? largest - capacity / 2 : 0;
    gc_interval_ = admitted + (margin <= capacity / 8 ? 256_KiB : 1_MiB);
    // Under sustained pressure, help between worker turns before the
    // loan floor closes ordinary drains. Leave key rediscovery and
    // the final publication with its full reference audit to the worker.
    const auto source = gc_hints_.source;
    const bool moving = !streaming && stats.dirty >= stats.threshold && source < reports.size()
                        && reports[source].generation == gc_hints_.generation;
    if (moving && (gc_hints_.pending.empty() || live_[source] * array_.block_size() <= append_limit_))
    {
        return;
    }
    if (moving && stats.dirty >= stats.threshold + staging::turn_bytes && margin <= capacity / 8)
    {
        gc_interval_ = admitted + 64_KiB;
    }
    if (maintain_for(0))
    {
        ++counters_.gc_paced_turns;
        counters_.stream_turns += streaming;
    }
}

bool shora_fs::staging_busy() const
{
    if (!stage_)
    {
        return false;
    }
    const auto& s = stage_->stats;
    return s.dirty >= s.threshold;
}

bool shora_fs::staged_collection() const
{
    return version_ == 3 && paced_gc() && !streaming_ && zone_capacity_bytes_ / 2 > 2 * append_limit_;
}

bool shora_fs::writeback_step()
{
    if (!stage_ || stage_->order.empty())
    {
        return false;
    }
    auto& s = *stage_;
    auto it = s.dirty.find(s.order.front());
    const auto age = std::chrono::milliseconds(s.stats.capacity >= 1_MiB ? 100 : 250);
    if (!staging_busy() && staging::clock::now() - it->second.since < age)
    {
        return false;
    }
    // Use one age- or pressure-driven worker turn for relocation if the
    // current backlog and one more writeback window risk exhausting
    // the funded space. Smaller zones have no room above the loan floor
    // for both a placement assist and a full publication.
    if (staged_collection())
    {
        try
        {
            if (maintain_for(0, gc_trigger::writeback))
            {
                return true;
            }
        }
        catch (const error& e)
        {
            // The optional move competes for the same space and resources
            // as idle maintenance. If it cannot start, still try to drain
            // the oldest dirty range. A failed drain must reach the owner.
            if ((e.code != errc::resource && e.code != errc::no_space) || array_.poisoned())
            {
                throw;
            }
        }
    }
    // Increase the coalescing budget as occupancy rises. Shorten ordinary
    // passes after a slow publication, except at the high-water mark.
    const bool urgent = s.stats.dirty >= s.stats.capacity - s.stats.capacity / 4;
    auto limit = urgent || s.stats.capacity >= 1_MiB ? run_bytes : staging_busy() && !s.slow ? 256_KiB : 64_KiB;
    if (s.paced() && append_limit_ > run_bytes && staging_busy())
    {
        limit = staging::worker_bytes;
    }
    // Include adjacent predecessors of the oldest page in the same pass.
    while (it != s.dirty.begin() && std::prev(it)->first.first == it->first.first
           && std::prev(it)->first.second + page == it->first.second
           && s.order.front().second - std::prev(it)->first.second < limit)
    {
        --it;
    }
    const auto previous = s.stats.dirty;
    s.destage(*this, it, limit);
    s.stats.proactive_bytes += previous - s.stats.dirty;
    ++s.stats.proactive;
    return true;
}

byte_buffer shora_fs::read(std::uint64_t ino, std::uint64_t offset, std::size_t length) const
{
    if (bounded_)
    {
        return bounded_read(ino, offset, length);
    }
    require_live();
    // Classify the original request before clipping at EOF or splitting
    // it around staged pages. A single clean fragment is not a new read.
    return read_overlay(ino, offset, length, length <= page - offset % page);
}

byte_buffer shora_fs::read_overlay(std::uint64_t ino, std::uint64_t offset, std::size_t length, bool demand) const
{
    if (ino == append_ino_ && !appending_.empty())
    {
        const auto end = window_offset_ + appending_.size();
        const auto start = std::max(offset, window_offset_);
        if (start >= end || start - offset >= length)
        {
            return read_clean(ino, offset, length, demand);
        }
        auto result = read_clean(ino, offset, start - offset, demand);
        auto tail = std::span(appending_).subspan(start - window_offset_);
        tail = tail.first(std::min(length - result.size(), tail.size()));
        result.insert(result.end(), tail.begin(), tail.end());
        if (result.size() < length)
        {
            auto suffix = read_clean(ino, end, length - result.size(), demand);
            result.insert(result.end(), suffix.begin(), suffix.end());
        }
        return result;
    }
    if (!stage_ || stage_->dirty.empty())
    {
        return read_clean(ino, offset, length, demand);
    }
    auto source = snapshot(ino);
    if (!length || offset >= source.size)
    {
        return {};
    }
    auto& s = *stage_;
    const auto end = offset + std::min<std::uint64_t>(length, source.size - offset);
    auto it = s.dirty.lower_bound({ino, offset / page * page});
    byte_buffer result;
    result.reserve(end - offset);
    while (offset < end)
    {
        auto next = it == s.dirty.end() || it->first.first != ino ? end : std::min(end, it->first.second);
        if (offset < next)
        {
            auto bytes = read_clean(ino, offset, next - offset, demand);
            result.insert(result.end(), bytes.begin(), bytes.end());
            offset = next;
            continue;
        }
        auto bytes = s.load(it->second);
        auto count = std::min(end - offset, page - offset % page);
        auto part = std::span(bytes).subspan(offset % page, count);
        result.insert(result.end(), part.begin(), part.end());
        s.stats.hits += count;
        offset += count;
        ++it;
    }
    return result;
}

void shora_fs::write(std::uint64_t ino, std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    require_writable();
    if (append_limit_ && !bytes.empty())
    {
        const auto info = require_value(stat(ino), errc::invalid, "missing inode");
        const bool append = offset == info.size;
        const bool overwrite = append_limit_ > run_bytes && info.allocated >= info.size && offset < info.size
                               && bytes.size() <= info.size - offset;
        // Only EOF appends use the optional window. Keep the pipeline's
        // overwrite, writeback and GC budgets independent of this choice.
        const auto limit = append && append_window_ ? append_window_ : append_limit_;
        const bool direct = append && !append_window_ && format_version() == 3 && bytes.size() >= run_bytes;
        bool eligible = !direct && !info.directory && (append || overwrite) && offset % page == 0
                        && bytes.size() >= 128_KiB && bytes.size() < limit && bytes.size() % page == 0
                        && bytes.size() <= INT64_MAX - offset;
        // An overwrite window cannot grow past the original EOF. Publish
        // it before an append, random update or any change of stream.
        if (!eligible || append_ino_ != ino || offset != window_offset_ + appending_.size()
            || appending_.size() > limit - bytes.size() || append != (window_offset_ == nodes_.at(ino).info.size))
        {
            drain_append();
        }
        const auto extra = bytes.size() / page + (appending_.empty() ? edge_slots : 0);
        if (eligible && (!can_defer(extra) || !can_defer_bytes(bytes.size())))
        {
            drain_append();
            drain_staged();
            eligible = can_defer(window_slots(bytes.size() / page)) && can_defer_bytes(bytes.size());
        }
        if (eligible)
        {
            if (overwrite)
            {
                pace_admission(true);
            }
            if (appending_.empty())
            {
                drain_staged(ino);
                if (cache_)
                {
                    cache_->retire(ino);
                }
                append_ino_ = ino;
                window_offset_ = offset;
            }
            const auto before = appending_.size();
            const auto after = before + bytes.size();
            bool publish = after == limit;
            if (!publish && append && align_window_ && tails_.cold != SIZE_MAX && streams_[tails_.cold] == stream::cold)
            {
                // A group spanning two zones needs separate data tickets
                // and a barrier before the extent edit. Only shorten it
                // at an exact request boundary. Read the in-memory write
                // pointer as a hint. Placement still revalidates the zone.
                const auto zone = array_.report_volume_zone(volume_, tails_.cold);
                const auto remaining = (zone.capacity - (zone.wp - zone.start)) * array_.block_size();
                const auto stripe = array_.stripe_bytes();
                // A whole-stripe window cannot clear an existing partial
                // stripe by itself. Realign once, before carrying the same
                // tail through every subsequent group and journal budget.
                publish =
                    remaining == after || (remaining % stripe && limit % stripe == 0 && remaining % limit == after);
            }
            appending_.insert(appending_.end(), bytes.begin(), bytes.end());
            if (publish)
            {
                try
                {
                    drain_append();
                }
                catch (...)
                {
                    // The last request has not been acknowledged.
                    appending_.resize(before);
                    throw;
                }
            }
            ++(append ? counters_.append_calls : counters_.overwrite_calls);
            if (stage_)
            {
                stage_->stats.bypass += bytes.size();
                if (overwrite)
                {
                    stage_->stats.bypass_overwrites += bytes.size();
                }
            }
            return;
        }
    }
    if (!stage_ || bytes.empty())
    {
        write_through(ino, offset, bytes);
        return;
    }
    auto& s = *stage_;
    auto source = snapshot(ino);
    require(offset <= INT64_MAX && bytes.size() <= INT64_MAX - offset, errc::bounds, "file offset overflow");
    const auto end = offset + bytes.size();
    const auto first = offset / page * page;
    const auto last = (end + page - 1) / page * page;
    const auto count = (last - first) / page;
    // Size changes are metadata operations. Preserve their existing ordering,
    // and keep large requests out of T1 regardless of access pattern.
    const bool expensive = bytes.size() == 64_KiB && s.stats.capacity < 1_MiB;
    bool bypass = end > source.size || bytes.size() > 64_KiB || expensive || last - first > s.stats.capacity / 2;
    if ((!bypass && !can_defer(count * staged_slots)) || !can_defer_bytes(last - first))
    {
        // Direct writes to a different inode must also leave enough
        // append space for earlier staged pages, including partial pages.
        drain_staged();
        bypass = bypass || !can_defer(count * staged_slots) || !can_defer_bytes(last - first);
    }
    if (bypass)
    {
        drain_staged(ino);
        write_through(ino, offset, bytes);
        s.stats.bypass += bytes.size();
        if (end <= source.size)
        {
            s.stats.bypass_overwrites += bytes.size();
        }
        return;
    }
    const auto slices = counters_.slices;
    pace_admission(false);
    // A stream can outrun the worker between wakeups. Apply a single
    // bounded drain before accepting more pages rather than leaving
    // the entire burst for the next fsync.
    if (s.paced() && s.stats.dirty >= s.stats.threshold + staging::pressure_bytes
        && !yield_pressure_drain(count, counters_.slices != slices))
    {
        s.destage(*this, s.dirty.find(s.order.front()), run_bytes);
        ++s.stats.paced;
    }
    while (s.free_slots < count)
    {
        s.destage(*this, s.dirty.find(s.order.front()), run_bytes);
        ++s.stats.pressure;
    }
    const bool recent = recent_writes_ && first == offset && bytes.size() == page;
    byte_buffer aligned;
    if (first != offset || last != end)
    {
        aligned = read_overlay(ino, first, last - first, false);
        aligned.resize(last - first);
        std::ranges::copy(bytes, std::span(aligned).subspan(offset - first).begin());
        bytes = aligned;
    }
    s.store(ino, first, bytes, recent);
    if (cache_)
    {
        cache_->retire(ino);
    }
}

void shora_fs::remember_writes(
    std::uint64_t ino,
    std::uint64_t first,
    std::span<const extent> runs,
    std::span<const std::uint8_t> data
)
{
    if (!stage_ || stage_->dirty.empty())
    {
        return;
    }
    try
    {
        // Only incoming extents in payload order. A merged predecessor
        // can contribute a prefix outside this publication.
        for (const auto& run : runs)
        {
            const auto start = std::max(run.offset, first);
            const auto skip = start - run.offset;
            const auto length = run.physical() - skip;
            if (length > data.size())
            {
                return;
            }
            for (auto it = stage_->dirty.lower_bound({ino, start});
                 it != stage_->dirty.end() && it->first.first == ino && it->first.second + page <= run.end();
                 ++it)
            {
                if (it->second.recent)
                {
                    const auto delta = it->first.second - start;
                    const auto bytes = data.subspan(delta, page);
                    if (crc32c(bytes) == it->second.crc)
                    {
                        cache_->remember_write(
                            ino,
                            it->first.second / page,
                            run.lba + (skip + delta) / array_.block_size(),
                            run.generation,
                            bytes
                        );
                    }
                }
            }
            data = data.subspan(length);
        }
    }
    catch (const power_cut_event&)
    {
        throw; // A simulated machine cut must still stop the owning operation.
    }
    catch (...)
    {
        // An optional clean copy cannot undo a completed publication.
        return;
    }
}
} // namespace tau::shora
