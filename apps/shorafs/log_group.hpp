#pragma once

#include <tau/shora/fs/logged_session.hpp>
#include "fair_requests.hpp"
#include "log_loop.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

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
    // A contender holds this only until it acquires the request guard,
    // never during a callback or a wait for the installer. The installer
    // crosses it *without* the guard at retirement slice boundaries.
    std::mutex handoff_;
    unsigned fast_ = 0;

    struct admission
    {
        log_group& group;
        std::mutex& mutex;
        logged_session& session;

        auto acquire() const
        {
            auto lock = group.enter(mutex);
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

    // Passing reception costs two context switches, more than a small
    // commit to a fast log. Keep the turn if nobody else waits for it.
    // Overlap with a larger group or the next packet, and for eight
    // commits after a slow one. A stuck log must not hold up reads.
    void commit(logged_session& session, bool foreground)
    {
        using clock = std::chrono::steady_clock;
        const bool keep = pass_receiver && fast_ == 8 && session.short_sync() && receiver_quiet();
        const auto start = clock::now();
        session.sync(foreground && !keep);
        fast_ = clock::now() - start < std::chrono::microseconds{100} ? std::min(8U, fast_ + 1) : 0;
    }

public:
    std::unique_lock<std::mutex> enter(std::mutex& mutex)
    {
        std::unique_lock guard(mutex, std::try_to_lock);
        if (!guard)
        {
            const std::scoped_lock turn(handoff_);
            guard.lock();
        }
        return guard;
    }

    void between_slices(unsigned slice)
    {
        std::this_thread::yield();
        // A yield alone can let us take the guard dozens of times
        // while a woken receiver is still waiting to run.
        // Cross periodically. Doing so on every short slice can
        // force a pair of context switches per 128 retirements.
        if (slice % 8 == 0)
        {
            const std::scoped_lock turn(handoff_);
        }
    }

    std::unique_lock<std::mutex> acquire(std::mutex& mutex, logged_session& session)
    {
        // Skip the FIFO node only when no writer is waiting. Recheck
        // under the guard so we cannot consume another cohort's turn.
        if (!queued())
        {
            std::unique_lock lock(mutex, std::try_to_lock);
            if (lock && !queued())
            {
                session.stats();
                return lock;
            }
        }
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
        // Gathering can pass the receive turn before we start I/O.
        const bool foreground = pass_receiver != nullptr;
        if (!through_ && !queued())
        {
            commit(session, foreground);
            return;
        }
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
            yield_receiver();
            ready_.wait(mutex, [&] { return admitted_ >= target; });
        }
        if (through_ == target)
        {
            through_ = 0;
        }
        if (session.stats().committed < cut.visible)
        {
            commit(session, foreground);
        }
    }
};
} // namespace tau::shora::cli
