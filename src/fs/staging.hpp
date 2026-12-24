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
        clock::time_point since;
        fifo::iterator age;
    };

    using pages = std::map<address, entry>;
    std::shared_ptr<storage_device> device;
    std::shared_ptr<void> lease;
    staging_statistics stats;
    pages dirty;
    fifo order;
    std::vector<std::uint64_t> available;
    std::size_t head = 0, free_slots = 0;
    std::uint64_t ceiling = 0;
    bool slow = false;

    explicit staging(std::shared_ptr<storage_device> scratch);
    std::uint64_t slot_at(std::size_t index) const;
    void release_slot(std::uint64_t slot);
    bool pack(shora_fs& fs, pages::iterator first, std::size_t limit);
    void erase(pages::iterator it);
    byte_buffer load(const entry& e);
    void overlay(pages::iterator first, pages::iterator after, std::span<std::uint8_t> data);
    void store(std::uint64_t ino, std::uint64_t offset, std::span<const std::uint8_t> aligned);

    bool paced() const
    {
        return stats.capacity >= 16_MiB;
    }

    void observe(std::uint64_t bytes, clock::duration elapsed);
    void destage(shora_fs& fs, pages::iterator first, std::size_t limit);
};
} // namespace tau::shora
