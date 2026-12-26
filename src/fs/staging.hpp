#pragma once

#include <tau/shora/fs/shora_fs.hpp>

#include <chrono>
#include <list>

namespace tau::shora
{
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
