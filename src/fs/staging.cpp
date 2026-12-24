#include "staging.hpp"

#include <algorithm>

namespace tau::shora
{
shora_fs::~shora_fs() = default;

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
    available.reserve(free_slots);
    for (std::uint64_t slot = 0; slot < stats.capacity; slot += page)
    {
        available.push_back(slot);
    }
}

void shora_fs::staging::observe(std::uint64_t bytes, clock::duration elapsed)
{
    if (!paced() || bytes < 512_KiB)
    {
        return;
    }
    // Target about 100 ms of publication work. One slow seek or GC
    // must not permanently collapse the coalescing window.
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
    const auto sample = std::clamp<std::uint64_t>(
        std::min<std::uint64_t>(ns, 10'000'000'000ULL) * 1_MiB / bytes,
        1'000'000,
        100'000'000
    );
    auto& cost = stats.cost_ns_per_mib;
    cost = cost ? (cost * 7 + sample) / 8 : sample;
    stats.threshold = std::clamp<std::uint64_t>(100'000'000ULL * 1_MiB / cost / page * page, 4_MiB, 8_MiB);
}

void shora_fs::enable_append_batching(bool pipeline)
{
    require(writable_ && !per_request_durability, errc::unsupported, "append batching requires write-back mode");
    require(appending_.empty(), errc::resource, "append stream busy");
    const auto limit = pipeline ? 8_MiB : run_bytes;
    appending_.reserve(limit);
    append_limit_ = limit;
}

shora_fs::file shora_fs::visible(const file& info) const
{
    auto result = info;
    if (info.ino == append_ino_ && window_offset_ == info.size)
    {
        result.size += appending_.size();
        result.allocated += appending_.size();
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
    write_through(append_ino_, window_offset_, appending_);
    ++(append ? counters_.append_batches : counters_.overwrite_batches);
    (append ? counters_.append_bytes : counters_.overwrite_bytes) += appending_.size();
    appending_.clear();
    append_ino_ = 0;
}

void shora_fs::enable_staging(std::shared_ptr<storage_device> scratch)
{
    require(writable_ && !per_request_durability, errc::unsupported, "staging requires write-back mode");
    require(!stage_, errc::resource, "staging already attached");
    stage_ = std::make_unique<staging>(std::move(scratch));
}

shora_fs::staging_statistics shora_fs::staging_stats() const
{
    return stage_ ? stage_->stats : staging_statistics{};
}

// Recycle at the back. Rapid small replacements must not fragment
// every subsequent wide request while fresh contiguous slots remain.
std::uint64_t shora_fs::staging::slot_at(std::size_t index) const
{
    return available[(head + index) % available.size()];
}

void shora_fs::staging::release_slot(std::uint64_t slot)
{
    available[(head + free_slots) % available.size()] = slot;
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

void shora_fs::staging::store(std::uint64_t ino, std::uint64_t offset, std::span<const std::uint8_t> aligned)
{
    // Reserve fresh slots without changing the live map. On a short write
    // even an older, overlapping multi-page request remains wholly visible.
    pages next;
    fifo additions;
    auto now = clock::now();
    std::size_t taken = 0;
    while (!aligned.empty())
    {
        const auto slot = slot_at(taken++);
        std::size_t size = page;
        while (stats.capacity >= 1_MiB && size < 64_KiB && size < aligned.size() && slot_at(taken) == slot + size)
        {
            size += page;
            ++taken;
        }
        auto bytes = aligned.first(size);
        try
        {
            ++stats.slot_writes;
            device->write(slot, bytes);
        }
        catch (...)
        {
            ++stats.failures;
            throw;
        }
        for (std::size_t i = 0; i < size; i += page)
        {
            additions.emplace_back(ino, offset + i);
            auto age = std::prev(additions.end());
            next.emplace(*age, entry{slot + i, crc32c(bytes.subspan(i, page)), now, age});
        }
        aligned = aligned.subspan(size);
        offset += size;
    }
    head = (head + taken) % available.size();
    free_slots -= taken;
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

// Publish a bounded set of disjoint overwrites in one physical append.
// Only bridge fully mapped ranges with trusted page CRCs. Every other
// case falls back to the ordinary single-range drain.
bool shora_fs::staging::pack(shora_fs& fs, pages::iterator first, std::size_t limit)
{
    const auto [ino, start] = first->first;
    auto& item = fs.nodes_.at(ino);
    if (item.info.allocated < item.info.size || item.data.empty())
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
        if (offset + page > item.info.size || offset - start >= 16_MiB)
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
    auto it = item.data.upper_bound(start);
    if (it == item.data.begin())
    {
        return false;
    }
    --it;
    std::size_t records = 0;
    for (auto pos = start; pos < end; ++it)
    {
        if (it == item.data.end() || it->first > pos || it->second.end() <= pos || it->second.prefixes.empty()
            || ++records > 256)
        {
            return false;
        }
        pos = it->second.end();
    }
    // Do not spend the GC reserve or change the zone during a splice.
    auto space = fs.stats();
    if (space.capacity - space.written - space.reserve < bytes
        || fs.free_.size() + fs.limit_ - fs.high_ < 2 * ranges.size())
    {
        return false;
    }
    byte_buffer data(bytes);
    auto plan = fs.place(data, stream::hot);
    if (plan.front().lba / fs.zone_length_ != plan.back().lba / fs.zone_length_)
    {
        return false;
    }
    const auto lba = plan.front().lba;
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
    fs.replace(item, start, end, item.info.size, plan, data);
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
    if (bridge)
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
    fs.write_through(ino, offset, std::span(data).first(length));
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

bool shora_fs::staging_busy() const
{
    if (!stage_)
    {
        return false;
    }
    const auto& s = stage_->stats;
    return s.dirty >= s.threshold;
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
    // Increase the coalescing budget as occupancy rises. Shorten ordinary
    // passes after a slow publication, except at the high-water mark.
    const bool urgent = s.stats.dirty >= s.stats.capacity - s.stats.capacity / 4;
    auto limit = urgent || s.stats.capacity >= 1_MiB ? run_bytes : staging_busy() && !s.slow ? 256_KiB : 64_KiB;
    if (s.paced() && append_limit_ > run_bytes && staging_busy())
    {
        limit = 2_MiB;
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
    if (ino == append_ino_ && !appending_.empty())
    {
        const auto end = window_offset_ + appending_.size();
        const auto start = std::max(offset, window_offset_);
        if (start >= end || start - offset >= length)
        {
            return read_clean(ino, offset, length);
        }
        auto result = read_clean(ino, offset, start - offset);
        auto tail = std::span(appending_).subspan(start - window_offset_);
        tail = tail.first(std::min(length - result.size(), tail.size()));
        result.insert(result.end(), tail.begin(), tail.end());
        if (result.size() < length)
        {
            auto suffix = read_clean(ino, end, length - result.size());
            result.insert(result.end(), suffix.begin(), suffix.end());
        }
        return result;
    }
    if (!stage_ || stage_->dirty.empty())
    {
        return read_clean(ino, offset, length);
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
            auto bytes = read_clean(ino, offset, next - offset);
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
    if (append_limit_ && !bytes.empty())
    {
        const auto info = require_value(stat(ino), errc::invalid, "missing inode");
        const bool append = offset == info.size;
        const bool overwrite = append_limit_ > run_bytes && info.allocated >= info.size && offset < info.size
                               && bytes.size() <= info.size - offset;
        const bool eligible = !info.directory && (append || overwrite) && offset % page == 0 && bytes.size() >= 128_KiB
                              && bytes.size() < append_limit_ && bytes.size() % page == 0
                              && bytes.size() <= INT64_MAX - offset;
        // An overwrite window cannot grow past the original EOF. Publish
        // it before an append, random update or any change of stream.
        if (!eligible || append_ino_ != ino || offset != window_offset_ + appending_.size()
            || bytes.size() > append_limit_ - appending_.size()
            || append != (window_offset_ == nodes_.at(ino).info.size))
        {
            drain_append();
        }
        if (eligible)
        {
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
            appending_.insert(appending_.end(), bytes.begin(), bytes.end());
            if (appending_.size() == append_limit_)
            {
                try
                {
                    drain_append();
                }
                catch (...)
                {
                    // The last request has not been acknowledged.
                    appending_.resize(append_limit_ - bytes.size());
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
    if (end > source.size || bytes.size() > 64_KiB || expensive || last - first > s.stats.capacity / 2)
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
    // A stream can outrun the worker between wakeups. Apply a single
    // bounded drain before accepting more pages rather than leaving
    // the entire burst for the next fsync.
    if (s.paced() && s.stats.dirty >= s.stats.threshold + 2_MiB)
    {
        s.destage(*this, s.dirty.find(s.order.front()), run_bytes);
        ++s.stats.paced;
    }
    while (s.free_slots < count)
    {
        s.destage(*this, s.dirty.find(s.order.front()), run_bytes);
        ++s.stats.pressure;
    }
    byte_buffer aligned;
    if (first != offset || last != end)
    {
        aligned = read(ino, first, last - first);
        aligned.resize(last - first);
        std::ranges::copy(bytes, std::span(aligned).subspan(offset - first).begin());
        bytes = aligned;
    }
    s.store(ino, first, bytes);
    if (cache_)
    {
        cache_->retire(ino);
    }
}
} // namespace tau::shora
