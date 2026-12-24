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
    available.reserve(stats.capacity / page);
    for (auto end = stats.capacity; end; end -= page)
    {
        available.push_back(end - page);
    }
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

void shora_fs::staging::erase(pages::iterator it)
{
    available.push_back(it->second.slot);
    order.erase(it->second.age);
    dirty.erase(it);
    stats.dirty -= page;
}

byte_buffer shora_fs::staging::load(const entry& e)
{
    try
    {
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
    auto remaining = available.size();
    while (!aligned.empty())
    {
        auto bytes = aligned.first(page);
        auto slot = available[--remaining];
        try
        {
            device->write(slot, bytes);
        }
        catch (...)
        {
            ++stats.failures;
            throw;
        }
        additions.emplace_back(ino, offset);
        auto age = std::prev(additions.end());
        next.emplace(*age, entry{slot, crc32c(bytes), now, age});
        aligned = aligned.subspan(page);
        offset += page;
    }
    available.resize(remaining);
    for (auto& item : next)
    {
        if (auto old = dirty.find(item.first); old != dirty.end())
        {
            // A frequently replaced page must still age out under a continuous load.
            item.second.since = old->second.since;
            additions.erase(item.second.age);
            item.second.age = old->second.age;
            available.push_back(old->second.slot);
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

void shora_fs::staging::destage(shora_fs& fs, pages::iterator first, std::size_t limit)
{
    auto start = clock::now();
    auto [ino, offset] = first->first;
    auto after = first;
    byte_buffer data;
    while (after != dirty.end() && after->first == address{ino, offset + data.size()} && data.size() < limit)
    {
        auto bytes = load(after->second);
        data.insert(data.end(), bytes.begin(), bytes.end());
        ++after;
    }
    // Do not publish padding beyond EOF. GC only moves the prior HDD
    // contents. A failed HDD publication leaves the overlay intact.
    const auto length = std::min<std::uint64_t>(data.size(), fs.nodes_.at(ino).info.size - offset);
    fs.write_through(ino, offset, std::span(data).first(length));
    while (first != after)
    {
        erase(first++);
    }
    ++stats.runs;
    stats.drained += data.size();
    slow = clock::now() - start >= std::chrono::milliseconds(10);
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
        s.destage(*this, it, run_bytes);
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
    return stage_ && stage_->stats.dirty >= stage_->stats.capacity / 2;
}

bool shora_fs::writeback_step()
{
    if (!stage_ || stage_->order.empty())
    {
        return false;
    }
    auto& s = *stage_;
    auto it = s.dirty.find(s.order.front());
    if (!staging_busy() && staging::clock::now() - it->second.since < std::chrono::milliseconds(250))
    {
        return false;
    }
    // Increase the coalescing budget as occupancy rises. Shorten ordinary
    // passes after a slow publication, except at the high-water mark.
    const bool urgent = s.stats.dirty >= s.stats.capacity - s.stats.capacity / 4;
    auto limit = urgent ? run_bytes : staging_busy() && !s.slow ? 256_KiB : 64_KiB;
    s.destage(*this, it, limit);
    ++s.stats.proactive;
    return true;
}

byte_buffer shora_fs::read(std::uint64_t ino, std::uint64_t offset, std::size_t length) const
{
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
    if (end > source.size || bytes.size() > 64_KiB || last - first > s.stats.capacity / 2)
    {
        drain_staged(ino);
        write_through(ino, offset, bytes);
        s.stats.bypass += bytes.size();
        return;
    }
    while (s.available.size() < count)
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
