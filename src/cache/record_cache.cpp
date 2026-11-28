#include <tau/shora/cache/record_cache.hpp>
#include <algorithm>

namespace tau::shora {
namespace {
Bytes label(const Device& device, std::uint64_t slots) {
    Encoder e; e.string("tauSHORA-disposable-cache"); e.u32(1); e.string(device.identity()); e.u64(slots);
    auto bytes = frame(e.bytes);
    require(bytes.size() <= RecordCache::page_size, Errc::bounds, "cache label too large");
    bytes.resize(RecordCache::page_size); return bytes;
}
Bytes key_bytes(const RecordCache::Key& k) {
    require(!k.owner.empty() && k.owner.size() <= 256 && !k.attachment.empty() && k.attachment.size() <= 64 && k.version,
            Errc::invalid, "invalid cache key");
    Encoder e; e.string("tauSHORA-cache-record"); e.u32(1); e.string(k.owner); e.string(k.attachment);
    e.u64(k.lba); e.u64(k.version); e.u32(k.checksum); return e.bytes;
}
}
std::uint64_t RecordCache::media_size(std::uint64_t slots) {
    require(slots && slots <= ((1ULL << 40) - header_size) / slot_size, Errc::bounds, "invalid cache capacity");
    return header_size + slots * slot_size;
}
RecordCache::RecordCache(std::shared_ptr<Device> device) : device_(std::move(device)) {
    require(bool(device_), Errc::invalid, "cache needs a device");
    lease_ = device_->try_acquire_writer(); require(bool(lease_), Errc::read_only, "cache needs exclusive writer ownership");
}
std::shared_ptr<RecordCache> RecordCache::create_empty(std::shared_ptr<Device> device, std::uint64_t slots) {
    auto c = std::shared_ptr<RecordCache>(new RecordCache(std::move(device)));
    require(c->device_->size() == media_size(slots), Errc::bounds, "cache device size mismatch");
    for (std::uint64_t at = 0; at < c->device_->size();) {
        auto length = static_cast<std::size_t>(std::min<std::uint64_t>(1024 * 1024, c->device_->size() - at));
        auto bytes = c->device_->read(at, length);
        require(bytes.size() == length && std::all_of(bytes.begin(), bytes.end(), [](auto v) { return v == 0; }),
                Errc::invalid, "cache format requires entirely zero media");
        at += length;
    }
    auto bytes = label(*c->device_, slots);
    for (std::uint64_t at : std::initializer_list<std::uint64_t>{0, page_size}) {
        c->device_->write(at, bytes); c->device_->flush();
        require(c->device_->read(at, page_size) == bytes, Errc::io, "cache label verification failed");
    }
    c->stats_.slots = slots; return c;
}
std::shared_ptr<RecordCache> RecordCache::open(std::shared_ptr<Device> device) {
    auto c = std::shared_ptr<RecordCache>(new RecordCache(std::move(device)));
    std::optional<std::uint64_t> slots;
    for (std::uint64_t at : std::initializer_list<std::uint64_t>{0, page_size}) {
        std::optional<std::uint64_t> candidate;
        try {
            auto payload = unframe(c->device_->read(at, page_size)); Decoder d{payload};
            require(d.string() == "tauSHORA-disposable-cache" && d.u32() == 1, Errc::corrupt, "cache role/version mismatch");
            require(d.string() == c->device_->identity(), Errc::corrupt, "cache device identity mismatch");
            auto n = d.u64(); d.end();
            require(media_size(n) == c->device_->size(), Errc::corrupt, "cache geometry mismatch"); candidate = n;
        } catch (const Error&) { continue; }
        require(!slots || slots == candidate, Errc::corrupt, "conflicting cache labels"); slots = candidate;
    }
    require(bool(slots), Errc::corrupt, "no valid disposable cache label");
    c->stats_.slots = *slots; return c;
}
std::uint64_t RecordCache::offset(std::span<const std::uint8_t> key) const {
    std::uint64_t hash = 14695981039346656037ULL;
    for (auto b : key) { hash ^= b; hash *= 1099511628211ULL; }
    return header_size + (hash % stats_.slots) * slot_size;
}
std::optional<Bytes> RecordCache::get(const Key& key) {
    std::lock_guard lock(mutex_); ++stats_.misses;
    if (!stats_.enabled) return {};
    try {
        auto encoded = key_bytes(key); Bytes bytes;
        try { bytes = device_->read(offset(encoded), slot_size); }
        catch (const Error&) { ++stats_.errors; stats_.enabled = false; return {}; }
        try {
            require(bytes.size() == slot_size, Errc::corrupt, "short cache record");
            // An empty slot is a normal miss, not media corruption.
            if (std::all_of(bytes.begin(), bytes.end(), [](auto v) { return v == 0; })) return {};
            if (unframe(std::span(bytes).first(page_size)) != encoded) return {};
            auto data = std::span(bytes).subspan(page_size);
            require(crc32c(data) == key.checksum, Errc::corrupt, "cache data checksum mismatch");
            Bytes result(data.begin(), data.end()); ++stats_.hits; --stats_.misses; return result;
        } catch (const Error&) { ++stats_.corrupt; return {}; }
    } catch (const std::bad_alloc&) { ++stats_.errors; stats_.enabled = false; return {}; }
}
void RecordCache::put(const Key& key, std::span<const std::uint8_t> data) {
    std::lock_guard lock(mutex_); if (!stats_.enabled) return;
    try {
        require(data.size() == page_size && crc32c(data) == key.checksum, Errc::invalid, "invalid cache payload");
        auto encoded = key_bytes(key); auto at = offset(encoded); auto bytes = frame(encoded); bytes.resize(page_size);
        // A torn or reordered overwrite is a miss: key and trusted HDD checksum
        // must both match. Never flush this optional copy for HDD durability.
        device_->write(at + page_size, data); device_->write(at, bytes); ++stats_.writes;
    } catch (const Error&) { ++stats_.errors; stats_.enabled = false; }
      catch (const std::bad_alloc&) { ++stats_.errors; stats_.enabled = false; }
}
RecordCache::Stats RecordCache::stats() const { std::lock_guard lock(mutex_); return stats_; }
}
