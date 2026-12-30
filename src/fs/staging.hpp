#pragma once

#include <tau/shora/fs/shora_fs.hpp>

#include <chrono>
#include <list>
#include <tuple>

namespace tau::shora
{
// An independent traversal of one committed namespace. The stack stores
// only unvisited slot numbers and depths. It never pins an index page.
struct shora_fs::reference_audit
{
    explicit reference_audit(const shora_fs& fs, evacuation_hints hints);
    void add(const shora_fs& fs, std::uint64_t ino, const extent& run);
    void finish();

    std::vector<std::uint64_t> live;
    evacuation_hints next;
    // This ordering scratch is never a source of replay addresses.
    using position = std::tuple<bool, std::uint64_t, std::uint64_t, std::uint64_t>;
    std::vector<position> ordered;
    std::size_t cap = 0;

    std::size_t source = SIZE_MAX;
    std::uint64_t generation = 0, inode = 0;
    stripe_array::pair_scan scan;

    struct branch
    {
        std::uint32_t slot;
        unsigned depth;
    };

    std::array<branch, 48> pending{};
    std::size_t count = 0, visited = 0;
};

// All operations, including the worker, use the filesystem owner's guard.
// A slot is never overwritten while any acknowledged page still names it.
struct shora_fs::staging
{
    using clock = std::chrono::steady_clock;
    using address = std::pair<std::uint64_t, std::uint64_t>;
    using fifo = std::list<address>;

    struct entry
    {
        std::uint64_t slot = 0;
        std::uint32_t crc = 0;
        bool recent = false;
        clock::time_point since;
        fifo::iterator age;
    };

    using pages = std::map<address, entry>;
    std::shared_ptr<storage_device> device;
    std::shared_ptr<void> lease;
    static constexpr std::size_t worker_bytes = 2_MiB;
    static constexpr std::size_t pressure_bytes = 2_MiB;
    static constexpr std::size_t turn_bytes = 128_KiB;

    staging_statistics stats;
    bool syncing = false;
    std::size_t audit_nodes = 0;
    std::unique_ptr<reference_audit> audit;
    // A steady stream of edits must not keep GC and the drain behind it
    // from finishing. After this many discards, audit in a single turn.
    static constexpr unsigned max_audit_discards = 4;
    unsigned audit_discards = 0;
    pages dirty;
    fifo order;
    address previous{};

    // One bit per free page, with separate stacks for whole 64 KiB
    // groups and holes. Only a partial group needs a removal index.
    struct group
    {
        std::uint16_t mask = 0;
        std::size_t index = 0;
    };

    std::vector<group> groups;
    std::vector<std::size_t> whole, partial;
    std::size_t free_slots = 0;
    std::uint64_t ceiling = 0;
    std::uint64_t sample_bytes = 0, sample_ns = 0;
    bool slow = false;
    std::uint64_t staged_at_reset = 0; // Suppress a fresh lead for an unchanged queue.
    std::uint64_t drained_at_sync = 0; // Scheduling only. Updated after a successful barrier.

    explicit staging(std::shared_ptr<storage_device> scratch);
    std::uint64_t take_slot(bool wide);
    void release_slot(std::uint64_t slot);
    static void splice(shora_fs& fs, inode& item, std::span<const append> plan, std::span<const std::uint8_t> payload);
    bool pack(shora_fs& fs, pages::iterator first, std::size_t limit);
    void erase(pages::iterator it);
    byte_buffer load(const entry& e);
    void overlay(pages::iterator first, pages::iterator after, std::span<std::uint8_t> data);
    void store(std::uint64_t ino, std::uint64_t offset, std::span<const std::uint8_t> aligned, bool recent);

    bool paced() const
    {
        return stats.capacity >= 16_MiB;
    }

    void observe(std::uint64_t bytes, clock::duration elapsed);

    struct edit_too_wide : error
    {
        edit_too_wide()
            : error(errc::no_space, "shoraFS edit exceeds the clean index budget")
        {
        }
    };

    void publish_range(shora_fs& fs, pages::iterator first, std::size_t limit);
    void destage(shora_fs& fs, pages::iterator first, std::size_t limit);
};
} // namespace tau::shora
