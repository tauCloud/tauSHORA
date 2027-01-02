#pragma once

#include <tau/shora/base/base.hpp>

#include <compare>
#include <memory>

namespace tau::shora
{
// One serialized, committed view per binding. The owner supplies times in
// milliseconds and complete transactions in LSN order, including copies.
class dirty_set
{
public:
    static constexpr std::uint64_t page_size = 4_KiB;

    struct key
    {
        std::uint64_t ino = 0;
        std::uint64_t offset = 0;
        auto operator<=>(const key&) const = default;
    };

    struct page
    {
        key id{};
        std::uint64_t lsn = 0;
        std::uint64_t user_lsn = 0;
        std::uint64_t first_ms = 0;
        std::uint64_t last_ms = 0;
        std::uint32_t rewrites = 0;
        bool hot = false;

        bool operator==(const page&) const = default;
    };

    struct interval
    {
        std::uint64_t ino = 0;
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        auto operator<=>(const interval&) const = default;
    };

    struct policy
    {
        std::uint64_t batch_ms = 1000;
        std::uint64_t promote_ms = 10000;
        std::uint64_t decay_ms = 60000;
        std::uint64_t idle_ms = 60000;
        std::uint64_t max_age_ms = 1800000;
        std::uint32_t promote_rewrites = 1;
        bool retain_hot = true;
        unsigned low_percent = 50;
        unsigned high_percent = 70;
        unsigned critical_percent = 85;
        // Cold backlog needed to start work, independent of alignment
        // and of a smaller service budget on an individual turn.
        std::size_t batch_pages = 1;
        std::size_t stripe_pages = 32;
        std::size_t ticket_pages = 256;
        std::size_t prefix_pages = 2048;
        std::size_t pin_intervals = 128;
        std::size_t pinned_pages = UINT32_MAX;
        // Once a deadline fires, also take hot neighbours due this soon.
        std::uint64_t hot_batch_ms = 0;
    };

    struct request
    {
        // Last LSN of the oldest segment, or another whole-frame prefix.
        std::uint64_t through = 0;
        std::uint64_t now_ms = 0;
        unsigned ring_percent = 0;
        unsigned reserved_percent = 0;
        std::size_t tail_pages = 0; // already occupied
        bool sweep = false;
        bool drain = false;
        bool clock_uncertain = false;
        // A caller may lower the ticket for this turn. A forced turn
        // can spend the remainder on a partial stripe.
        std::size_t max_pages = SIZE_MAX;
        bool sort_writes = true;
        // A grouped trial cannot carry a partial stripe or isolated
        // second touches. Retain repeated, active rewrites.
        bool wide = false;
    };

    struct readiness
    {
        std::uint64_t due_ms = UINT64_MAX;
        bool cleaning = false, force = false, ready = false;
    };

    // Check the same triggers as select without walking the log. Crossing
    // the low watermark ends cleaning even when no prefix needs a visit.
    readiness service(const request& turn, std::size_t cold_pages = 0);

    struct pack
    {
        bool cleaning = false;
        // Zero means wait. Otherwise every live page through this LSN
        // appears exactly once, even on a carry-only or metadata turn.
        std::uint64_t through = 0;
        std::vector<page> write;
        std::vector<page> carry;
    };

    explicit dirty_set(std::size_t capacity);
    dirty_set(std::size_t capacity, const policy& options);
    ~dirty_set();

    // On an empty table, defer building the ordered index until
    // recovery ends or the first range query. LSN order, page
    // accounting and rewrite statistics are maintained throughout.
    void begin_replay();
    void finish_replay();

    std::size_t size() const;
    std::size_t hot_pages() const;
    std::size_t pinned_pages() const;
    // Total and hot pages in a half-open range, from subtree summaries.
    std::pair<std::size_t, std::size_t> counts(
        std::uint64_t ino,
        std::uint64_t first = 0,
        std::uint64_t end = UINT64_MAX
    ) const;
    std::optional<page> find(key id, std::uint64_t now_ms) const;

    // A live slot is stable through rotations and replacement. Erasure
    // releases it for reuse. Zero denotes a miss.
    std::uint32_t slot_for(key id) const;
    // Supply the recorded first dirty time when replay starts mid-life.
    std::uint32_t write(
        key id,
        std::uint64_t lsn,
        std::uint64_t now_ms,
        std::optional<std::uint64_t> first_ms = {},
        std::uint32_t hint = 0
    );
    // Reconstruct a surviving copy whose source is below the replay floor.
    std::uint32_t restore(const page& value);
    bool carry(key id, std::uint64_t source_lsn, std::uint64_t copy_lsn);
    // After durable placement, or invalidation by a truncate or deletion.
    bool erase(key id, std::uint64_t source_lsn);

    // Half-open byte ranges rounded out. UINT64_MAX extends through future EOF.
    void pin(key start, std::uint64_t length = UINT64_MAX);
    void unpin(key start, std::uint64_t length = UINT64_MAX);
    bool pinned(key id) const;
    std::span<const interval> pins() const;

    // Updates hysteresis only. A sweep requests progress even without a
    // ready stripe. Recheck LSNs and pins under the sequencer before use.
    pack select(const request& turn);

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};
} // namespace tau::shora
