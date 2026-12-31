#pragma once

#include <tau/shora/fs/logged_session.hpp>
#include "fair_requests.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace tau::shora::cli
{
// Count WRITE callbacks at the request mutex. A sync hands it to
// the waiting cohort, with a fixed admission target even under load.
// The last admission still owns the mutex until its edit is visible
// or refused. No request references pass from one thread to another.
class log_group
{
    std::atomic<unsigned> queued_ = 0;
    std::uint64_t admitted_ = 0, through_ = 0;
    std::condition_variable_any ready_;
    fair_requests writers_;

    struct admission
    {
        log_group& group;
        std::mutex& mutex;
        logged_session& session;

        auto acquire() const
        {
            std::unique_lock lock(mutex);
            --group.queued_;
            if (++group.admitted_ == group.through_)
            {
                group.ready_.notify_all();
            }
            // Only the head can wait on an unfinished submission.
            // Release its turn before pacing, I/O or a credit retry.
            session.stats();
            return lock;
        }
    };

public:
    std::unique_lock<std::mutex> acquire(std::mutex& mutex, logged_session& session)
    {
        ++queued_;
        admission head{*this, mutex, session};
        return writers_.acquire(head, [] { return false; });
    }

    unsigned queued() const
    {
        return queued_.load();
    }

    bool gathering() const
    {
        return admitted_ < through_;
    }

    void sync(logged_session& session, std::mutex& mutex)
    {
        const auto cut = session.stats();
        if (cut.visible == cut.committed)
        {
            return;
        }
        if (!through_)
        {
            through_ = admitted_ + queued();
        }
        const auto target = through_;
        if (admitted_ < target)
        {
            ready_.wait(mutex, [&] { return admitted_ >= target; });
        }
        if (through_ == target)
        {
            through_ = 0;
        }
        if (session.stats().committed < cut.visible)
        {
            session.sync();
        }
    }
};
} // namespace tau::shora::cli
