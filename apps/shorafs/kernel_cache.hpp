#pragma once
#include <tau/shora/base/base.hpp>

#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <list>
#include <mutex>
#include <thread>
#include <unordered_map>

#include <fuse_lowlevel.h>

namespace tau::shora::cli
{
// Linux shares directory pages by inode, but resumes from an ordinal
// in the handle's view on a cache miss. Only one handle may use them.
// All calls hold the request guard.
class directory_cache
{
    struct slot
    {
        std::uint64_t owner = 0;
        bool populated = false;
    };

    std::unordered_map<fuse_ino_t, slot> entries_;

public:
    void claim(fuse_ino_t ino, fuse_file_info& file)
    {
        const auto [it, first] = entries_.try_emplace(ino);
        auto& entry = it->second;
        if (entry.owner)
        {
            return;
        }
        // If an edit happened between owners, fuse_dir_open drops the
        // previous pages before this new handle can use the cache.
        file.keep_cache = first || entry.populated;
        file.cache_readdir = true;
        entry.owner = file.fh;
    }

    void start(fuse_ino_t ino, std::uint64_t handle)
    {
        const auto it = entries_.find(ino);
        if (it != entries_.end() && it->second.owner == handle)
        {
            it->second.populated = true;
        }
    }

    void release(fuse_ino_t ino, std::uint64_t handle)
    {
        const auto it = entries_.find(ino);
        if (it != entries_.end() && it->second.owner == handle)
        {
            it->second.owner = 0;
        }
    }

    void removed(fuse_ino_t ino)
    {
        entries_.erase(ino);
    }

    // A partial fill survives close and has no version check at rewind.
    // With an active owner drop its pages before the first edit, while
    // the VFS excludes getdents. Directory pages cannot start writeback.
    void invalidate(fuse_session* session, fuse_ino_t ino)
    {
        const auto it = entries_.find(ino);
        if (it != entries_.end() && it->second.populated)
        {
            if (it->second.owner)
            {
                const int rc = fuse_lowlevel_notify_inval_inode(session, ino, 0, 0);
                require(!rc, errc::io, "directory cache invalidation failed");
            }
            it->second.populated = false;
        }
    }
};

// A range copy need not expire the source atime in Linux. A dirty
// MAP_SHARED page can reach us without a corresponding write(2) at all.
// Both operations return a byte count. Hand off the reply as well, so
// the next syscall cannot race ahead of the attribute invalidation.
// No FUSE worker waits for this thread, even in a single-worker loop.
class attribute_replies
{
public:
    struct reply
    {
        fuse_req_t req;
        fuse_ino_t ino;
        std::size_t count;
    };

    using batch = std::list<reply>;

    explicit attribute_replies(fuse_session* session)
        : worker_(
              [this, session](std::stop_token stop)
              {
                  std::unique_lock lock(mutex_);
                  for (;;)
                  {
                      ready_.wait(lock, stop, [&] { return !queue_.empty(); });
                      if (queue_.empty())
                      {
                          return;
                      }
                      const auto item = queue_.front();
                      queue_.pop_front();
                      lock.unlock();
                      // Negative offset never flushes or evicts pages.
                      const int rc = fuse_lowlevel_notify_inval_inode(session, item.ino, -1, 0);
                      if (rc && rc != -ENOENT)
                      {
                          // The data edit succeeded. Linux still needs
                          // the count to invalidate the destination.
                          std::fprintf(stderr, "shorafs: attribute invalidation failed (%d)\n", rc);
                      }
                      fuse_reply_write(item.req, item.count);
                      lock.lock();
                  }
              }
          )
    {
    }

    // Allocate the queue node before editing the file. No allocation or
    // round trip to the kernel under the filesystem guard.
    int submit(batch& pending)
    {
        const std::scoped_lock lock(mutex_);
        queue_.splice(queue_.end(), pending);
        ready_.notify_one();
        return 0;
    }

private:
    std::mutex mutex_;
    std::condition_variable_any ready_;
    batch queue_;
    // Join and drain before destroying the queue or unmounting the session.
    std::jthread worker_;
};
} // namespace tau::shora::cli
