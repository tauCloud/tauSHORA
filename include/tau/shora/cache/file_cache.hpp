#pragma once
#include <tau/shora/base/base.hpp>

#include <functional>
#include <memory>

namespace tau::shora
{
class record_cache;

// Clean, process-local copies of verified file data. Use one cache per file-ID namespace.
// Callers bind each operation to an immutable snapshot, including its backing reader.
class file_cache
{
public:
    struct file
    {
        std::uint64_t id = 0, version = 0, size = 0;
        // Return exactly the requested bytes or throw. Called synchronously without the cache lock.
        std::function<byte_buffer(std::uint64_t offset, std::size_t length)> read_at;
        // Optional trusted CRC32C per page number, zero-padding the final page to 4 KiB.
        // Without an explicit or learned checksum the external tier is bypassed.
        std::function<std::uint32_t(std::uint64_t)> page_checksum = {};
        // Opt in only for a loader verifying every extent. Learn expected
        // page checksums from verified fills, never from the external tier.
        bool verified_reads = false;
        // False for internal reads or fragments of a larger caller request.
        // Restricts single-page statistics and published-write probes to demand reads.
        bool demand = true;
        // Optional trusted test of an immutable, complete published page.
        // Arguments are file page, volume LBA and zone generation.
        std::function<bool(std::uint64_t, std::uint64_t, std::uint64_t)> mapped = {};
    };

    struct statistics
    {
        std::size_t capacity_bytes = 0, resident_bytes = 0, pinned_bytes = 0, history_pages = 0;
        std::uint64_t hits = 0, misses = 0, promotions = 0, evictions = 0;
    };

    struct tier_statistics
    {
        bool enabled = false;
        std::uint64_t slots = 0, hits = 0, misses = 0, writes = 0, errors = 0, corrupt = 0;
        std::uint64_t eligible = 0, eligible_hits = 0;
    };

    tier_statistics tier_stats() const;

    static constexpr std::size_t page_size = 4_KiB;
    // Round down to whole pages. With automatic admission, a second touch of a recently missed
    // page promotes it. The history holds at most as many keys as there are data slots.
    explicit file_cache(std::size_t capacity_bytes, bool automatic = true, std::shared_ptr<record_cache> tier = {});
    ~file_cache();
    file_cache(const file_cache&) = delete;
    file_cache& operator=(const file_cache&) = delete;
    file_cache(file_cache&&) = delete;
    file_cache& operator=(file_cache&&) = delete;

    // Exact, in-bounds byte ranges. Increase version on every change, including truncation and ID
    // reuse. Observing a newer version retires all older pages and pins for that file.
    byte_buffer read(const file& source, std::uint64_t offset, std::size_t length);

    // Warm complete pages intersecting the selection. By default select the entire file.
    // Prefetch is evictable. Pin is idempotent and excludes the pages from eviction until unpin,
    // version change, invalidate or clear. A range too large to coexist with other pins fails.
    void prefetch(const file& source, std::uint64_t offset = 0, std::optional<std::uint64_t> length = {});
    void pin(const file& source, std::uint64_t offset = 0, std::optional<std::uint64_t> length = {});
    void unpin(const file& source, std::uint64_t offset = 0, std::optional<std::uint64_t> length = {});
    // The owner guarantees this version can never be used again.
    void retire(std::uint64_t id);
    void invalidate(std::uint64_t id);
    void clear();
    statistics stats() const;

    // False positives only suppress speculative I/O. Never load or promote.
    bool may_hit(std::uint64_t id, std::uint64_t number) const;

private:
    friend class shora_fs;
    void remember_write(
        std::uint64_t id,
        std::uint64_t number,
        std::uint64_t lba,
        std::uint64_t generation,
        std::span<const std::uint8_t> bytes
    );
    struct implementation;
    std::unique_ptr<implementation> impl_;
};
} // namespace tau::shora
