#include <tau/shora/cache/record_cache.hpp>

#include <algorithm>

namespace tau::shora
{
namespace
{
byte_buffer label(const storage_device& device, std::uint64_t slots)
{
    encoder e;
    e.string("tauSHORA-disposable-cache");
    e.u32(1);
    e.string(device.identity());
    e.u64(slots);
    auto bytes = frame(e.bytes);
    require(bytes.size() <= record_cache::page_size, errc::bounds, "cache label too large");
    bytes.resize(record_cache::page_size);
    return bytes;
}

byte_buffer key_bytes(const record_cache::cache_key& k)
{
    require(
        !k.owner.empty() && k.owner.size() <= 256 && !k.attachment.empty() && k.attachment.size() <= 64 && k.version,
        errc::invalid,
        "invalid cache key"
    );
    encoder e;
    e.string("tauSHORA-cache-record");
    e.u32(1);
    e.string(k.owner);
    e.string(k.attachment);
    e.u64(k.lba);
    e.u64(k.version);
    e.u32(k.checksum);
    return e.bytes;
}
} // namespace

std::uint64_t record_cache::media_size(std::uint64_t slots)
{
    require(slots && slots <= ((1ULL << 40) - header_size) / slot_size, errc::bounds, "invalid cache capacity");
    return header_size + slots * slot_size;
}

record_cache::record_cache(std::shared_ptr<storage_device> device)
    : device_(std::move(device))
{
    require(static_cast<bool>(device_), errc::invalid, "cache needs a device");
    lease_ = device_->try_acquire_writer();
    require(static_cast<bool>(lease_), errc::read_only, "cache needs exclusive writer ownership");
}

std::shared_ptr<record_cache> record_cache::create_empty(std::shared_ptr<storage_device> device, std::uint64_t slots)
{
    auto c = std::shared_ptr<record_cache>(new record_cache(std::move(device)));
    require(c->device_->size() == media_size(slots), errc::bounds, "cache device size mismatch");
    for (std::uint64_t at = 0; at < c->device_->size();)
    {
        auto length = static_cast<std::size_t>(std::min<std::uint64_t>(1_MiB, c->device_->size() - at));
        auto bytes = c->device_->read(at, length);
        require(
            bytes.size() == length && std::all_of(bytes.begin(), bytes.end(), [](auto v) { return v == 0; }),
            errc::invalid,
            "cache format requires entirely zero media"
        );
        at += length;
    }
    auto bytes = label(*c->device_, slots);
    for (std::uint64_t at : std::initializer_list<std::uint64_t>{0, page_size})
    {
        c->device_->write(at, bytes);
        c->device_->flush();
        require(c->device_->read(at, page_size) == bytes, errc::io, "cache label verification failed");
    }
    c->stats_.slots = slots;
    return c;
}

std::shared_ptr<record_cache> record_cache::open(std::shared_ptr<storage_device> device)
{
    auto c = std::shared_ptr<record_cache>(new record_cache(std::move(device)));
    std::optional<std::uint64_t> slots;
    for (std::uint64_t at : std::initializer_list<std::uint64_t>{0, page_size})
    {
        std::optional<std::uint64_t> candidate;
        try
        {
            auto payload = unframe(c->device_->read(at, page_size));
            decoder d{payload};
            require(
                d.string() == "tauSHORA-disposable-cache" && d.u32() == 1,
                errc::corrupt,
                "cache role/version mismatch"
            );
            require(d.string() == c->device_->identity(), errc::corrupt, "cache device identity mismatch");
            auto n = d.u64();
            d.end();
            require(media_size(n) == c->device_->size(), errc::corrupt, "cache geometry mismatch");
            candidate = n;
        }
        catch (const error&)
        {
            continue;
        }
        require(!slots || slots == candidate, errc::corrupt, "conflicting cache labels");
        slots = candidate;
    }
    c->stats_.slots = require_value(slots, errc::corrupt, "no valid disposable cache label");
    return c;
}

std::uint64_t record_cache::offset(std::span<const std::uint8_t> key, std::uint64_t slot) const
{
    if (slot != UINT64_MAX)
    {
        require(slot < stats_.slots, errc::bounds, "invalid record cache slot");
        return header_size + slot * slot_size;
    }
    std::uint64_t hash = 14695981039346656037ULL;
    for (auto b : key)
    {
        hash ^= b;
        hash *= 1099511628211ULL;
    }
    return header_size + (hash % stats_.slots) * slot_size;
}

std::optional<byte_buffer> record_cache::get(const cache_key& key)
{
    std::scoped_lock lock(mutex_);
    ++stats_.misses;
    if (!stats_.enabled)
    {
        return {};
    }
    try
    {
        auto encoded = key_bytes(key);
        byte_buffer bytes;
        try
        {
            bytes = device_->read(offset(encoded, key.slot), slot_size);
        }
        catch (const error&)
        {
            ++stats_.errors;
            stats_.enabled = false;
            return {};
        }
        try
        {
            require(bytes.size() == slot_size, errc::corrupt, "short cache record");
            // An empty slot is a normal miss, not media corruption.
            if (std::all_of(bytes.begin(), bytes.end(), [](auto v) { return v == 0; }))
            {
                return {};
            }
            if (unframe(std::span(bytes).first(page_size)) != encoded)
            {
                return {};
            }
            auto data = std::span(bytes).subspan(page_size);
            require(crc32c(data) == key.checksum, errc::corrupt, "cache data checksum mismatch");
            byte_buffer result(data.begin(), data.end());
            ++stats_.hits;
            --stats_.misses;
            return result;
        }
        catch (const error&)
        {
            ++stats_.corrupt;
            return {};
        }
    }
    catch (const std::bad_alloc&)
    {
        ++stats_.errors;
        stats_.enabled = false;
        return {};
    }
}

void record_cache::put(const cache_key& key, std::span<const std::uint8_t> data)
{
    std::scoped_lock lock(mutex_);
    if (!stats_.enabled)
    {
        return;
    }
    try
    {
        require(data.size() == page_size && crc32c(data) == key.checksum, errc::invalid, "invalid cache payload");
        auto encoded = key_bytes(key);
        auto at = offset(encoded, key.slot);
        auto bytes = frame(encoded);
        bytes.reserve(key.slot == UINT64_MAX ? page_size : slot_size);
        bytes.resize(page_size);
        // A torn or reordered overwrite is a miss: key and trusted HDD checksum
        // must both match. Never flush this optional copy for HDD durability.
        if (key.slot != UINT64_MAX)
        {
            // One aligned request for a random file fill. A torn new
            // header with an old payload still fails the trusted CRC.
            bytes.insert(bytes.end(), data.begin(), data.end());
            device_->write(at, bytes);
        }
        else
        {
            device_->write(at + page_size, data);
            device_->write(at, bytes);
        }
        ++stats_.writes;
    }
    catch (const error&)
    {
        ++stats_.errors;
        stats_.enabled = false;
    }
    catch (const std::bad_alloc&)
    {
        ++stats_.errors;
        stats_.enabled = false;
    }
}

void record_cache::enable_random_fills()
{
    const std::scoped_lock lock(mutex_);
    stats_.random_fills = true;
}

record_cache::statistics record_cache::stats() const
{
    std::scoped_lock lock(mutex_);
    return stats_;
}
} // namespace tau::shora
