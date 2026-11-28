#pragma once
#include <tau/shora/device/device.hpp>

namespace tau::shora {
// Disposable, direct-mapped copies of records already durable on HDD. No dirty
// state, replay, persistence barrier, or capacity-sized RAM index is needed.
class RecordCache {
public:
    struct Key {
        std::string owner, attachment;
        std::uint64_t lba = 0, version = 0;
        std::uint32_t checksum = 0; // Expected checksum from the HDD-derived map.
    };
    struct Stats {
        std::uint64_t hits = 0, misses = 0, writes = 0, corrupt = 0, errors = 0, slots = 0;
        bool enabled = true;
    };
    static constexpr std::uint64_t page_size = 4096, slot_size = 8192, header_size = 8192;
    static std::uint64_t media_size(std::uint64_t slots);
    // Destructive initialization is restricted to an entirely zero device.
    static std::shared_ptr<RecordCache> create_empty(std::shared_ptr<Device> device, std::uint64_t slots);
    static std::shared_ptr<RecordCache> open(std::shared_ptr<Device> device);
    std::optional<Bytes> get(const Key& key);
    void put(const Key& key, std::span<const std::uint8_t> data);
    Stats stats() const;
private:
    explicit RecordCache(std::shared_ptr<Device> device);
    std::shared_ptr<Device> device_;
    std::shared_ptr<void> lease_;
    Stats stats_;
    mutable std::mutex mutex_;
    std::uint64_t offset(std::span<const std::uint8_t> key) const;
};
}
