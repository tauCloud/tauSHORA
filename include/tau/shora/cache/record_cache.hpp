#pragma once
#include <tau/shora/device/device.hpp>

namespace tau::shora
{
// Disposable, direct-mapped copies of completed records whose authoritative copy is
// on HDD (taken at write completion, before a FLUSH makes it durable; RFC 0023
// S1-8b). No dirty state, replay, persistence barrier, or capacity-sized RAM index
// is needed.
class record_cache
{
public:
    struct cache_key
    {
        std::string owner, attachment;
        std::uint64_t lba = 0, version = 0;
        std::uint32_t checksum = 0; // Expected checksum from the HDD-derived map.
        // Optional physical hint for a volatile file-page proof directory.
        // Key verification never depends on this hint.
        std::uint64_t slot = UINT64_MAX;
    };

    struct statistics
    {
        std::uint64_t hits = 0, misses = 0, writes = 0, corrupt = 0, errors = 0, slots = 0;
        bool enabled = true;
        bool random_fills = false;
    };

    static constexpr std::uint64_t page_size = 4096, slot_size = 8192, header_size = 8192;
    static std::uint64_t media_size(std::uint64_t slots);
    // Destructive initialization is restricted to an entirely zero device.
    static std::shared_ptr<record_cache> create_empty(std::shared_ptr<storage_device> device, std::uint64_t slots);
    static std::shared_ptr<record_cache> open(std::shared_ptr<storage_device> device);
    std::optional<byte_buffer> get(const cache_key& key);
    void put(const cache_key& key, std::span<const std::uint8_t> data);
    statistics stats() const;
    // Opt in for verified automatic file reads. Block cache policy is unchanged.
    void enable_random_fills();

private:
    explicit record_cache(std::shared_ptr<storage_device> device);
    std::shared_ptr<storage_device> device_;
    std::shared_ptr<void> lease_;
    statistics stats_;
    mutable std::mutex mutex_;
    std::uint64_t offset(std::span<const std::uint8_t> key, std::uint64_t slot) const;
};
} // namespace tau::shora
