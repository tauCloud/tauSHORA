#pragma once
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace tau::shora::cli
{
// Kernel references to regular files. An unlinked file can be reclaimed
// after its last open handle and lookup reference are both gone. Its own
// mutex lets ordinary FORGET requests avoid the filesystem guard.
class file_refs
{
    struct count
    {
        std::uint64_t lookups = 0, open = 0;
        bool direct = false;
    };

    mutable std::mutex mutex_;
    std::unordered_map<std::uint64_t, count> files_;
    std::unordered_set<std::uint64_t> unlinked_;

    // Returns true when the last reference to an unlinked file is gone.
    bool drop(std::uint64_t ino, std::uint64_t count::* member, std::uint64_t n)
    {
        const std::scoped_lock lock(mutex_);
        const auto it = files_.find(ino);
        if (it == files_.end())
        {
            return false;
        }
        auto& value = it->second.*member;
        value -= n < value ? n : value;
        if (it->second.lookups || it->second.open)
        {
            return false;
        }
        files_.erase(it);
        return unlinked_.contains(ino);
    }

public:
    void add_lookup(std::uint64_t ino)
    {
        const std::scoped_lock lock(mutex_);
        ++files_[ino].lookups;
    }

    // OPEN and CREATE serialize on the request guard. A concurrent
    // RELEASE can only remove a conflict. A mapping pins its open file.
    bool compatible(std::uint64_t ino, bool direct) const
    {
        const std::scoped_lock lock(mutex_);
        const auto it = files_.find(ino);
        return it == files_.end() || !it->second.open || it->second.direct == direct;
    }

    void add_open(std::uint64_t ino, bool direct)
    {
        const std::scoped_lock lock(mutex_);
        auto& entry = files_[ino];
        entry.direct = direct;
        ++entry.open;
    }

    bool forget(std::uint64_t ino, std::uint64_t n)
    {
        return drop(ino, &count::lookups, n);
    }

    bool close(std::uint64_t ino)
    {
        return drop(ino, &count::open, 1);
    }

    bool opened(std::uint64_t ino) const
    {
        const std::scoped_lock lock(mutex_);
        const auto it = files_.find(ino);
        return it != files_.end() && it->second.open;
    }

    bool referenced(std::uint64_t ino) const
    {
        const std::scoped_lock lock(mutex_);
        return files_.contains(ino);
    }

    void add_unlinked(std::uint64_t ino)
    {
        const std::scoped_lock lock(mutex_);
        unlinked_.insert(ino);
    }

    void reclaimed(std::uint64_t ino)
    {
        const std::scoped_lock lock(mutex_);
        unlinked_.erase(ino);
    }

    std::vector<std::uint64_t> reclaimable() const
    {
        const std::scoped_lock lock(mutex_);
        std::vector<std::uint64_t> out;
        for (const auto ino : unlinked_)
        {
            if (!files_.contains(ino))
            {
                out.push_back(ino);
            }
        }
        return out;
    }

    // The session has ended, so the kernel holds no references.
    void clear()
    {
        const std::scoped_lock lock(mutex_);
        files_.clear();
    }
};
} // namespace tau::shora::cli
