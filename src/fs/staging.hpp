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
        std::uint64_t slot;
        std::uint32_t crc;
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
    bool slow = false;

    explicit staging(std::shared_ptr<storage_device> scratch);
    void erase(pages::iterator it);
    byte_buffer load(const entry& e);
    void store(std::uint64_t ino, std::uint64_t offset, std::span<const std::uint8_t> aligned);
    void destage(shora_fs& fs, pages::iterator first, std::size_t limit);
};
} // namespace tau::shora
