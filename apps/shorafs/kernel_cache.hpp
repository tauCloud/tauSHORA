#pragma once

#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <list>
#include <mutex>
#include <thread>

#include <fuse_lowlevel.h>

namespace tau::shora::cli
{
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
