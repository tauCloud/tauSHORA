#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <list>
#include <mutex>

namespace tau::shora::cli
{
// Foreground FUSE callbacks only. A waiting callback owns its queue node.
// Removing any node, including a canceled or failed head, leaves no gap.
class fair_requests
{
    struct waiter;
    using queue = std::list<waiter*>;

    std::mutex mutex_;
    queue pending_;
    std::size_t peak_ = 0;
    using clock = std::chrono::steady_clock;
    const std::chrono::milliseconds grace_;
    std::uint64_t passes_ = 0;

    struct waiter
    {
        fair_requests& gate;
        queue::iterator entry;
        std::condition_variable ready;
        clock::time_point joined{};
        bool pass = false;

        explicit waiter(fair_requests& owner)
            : gate(owner)
        {
            const std::scoped_lock lock(gate.mutex_);
            entry = gate.pending_.insert(gate.pending_.end(), this);
            gate.peak_ = std::max(gate.peak_, gate.pending_.size());
            if (gate.grace_.count())
            {
                // Only newly arriving callbacks may race for the guard.
                // Check the oldest pending callback, including contenders
                // already blocked on the guard. Never promote a sleeper
                // except at the head. A pass does not remove its node.
                joined = clock::now();
                const auto* first = gate.pending_.front();
                if (first != this && joined - first->joined < gate.grace_)
                {
                    ++gate.passes_;
                    pass = true;
                }
            }
        }

        waiter(const waiter&) = delete;
        waiter& operator=(const waiter&) = delete;

        ~waiter()
        {
            const std::scoped_lock lock(gate.mutex_);
            const bool head = gate.pending_.front() == this;
            gate.pending_.erase(entry);
            // Notify while the successor's stack node is still protected.
            if (head && !gate.pending_.empty())
            {
                gate.pending_.front()->ready.notify_one();
            }
        }

        template <class Interrupted>
        bool wait(Interrupted& interrupted)
        {
            std::unique_lock lock(gate.mutex_);
            while (gate.pending_.front() != this)
            {
                // Never call libfuse under the queue mutex. Polling avoids
                // storing a callback pointer beyond this request's lifetime.
                if (ready.wait_for(lock, poll) == std::cv_status::timeout)
                {
                    lock.unlock();
                    if (interrupted())
                    {
                        return false;
                    }
                    lock.lock();
                }
            }
            return true;
        }
    };

public:
    static constexpr auto poll = std::chrono::milliseconds(20);

    explicit fair_requests(std::chrono::milliseconds grace = {})
        : grace_(grace)
    {
    }

    template <class Owner, class Interrupted, class Head = decltype([] {})>
    std::unique_lock<std::mutex> acquire(Owner& owner, Interrupted interrupted, Head head = {})
    {
        waiter turn(*this);
        if ((!turn.pass && !turn.wait(interrupted)) || interrupted())
        {
            return {};
        }
        // Never wait for maintenance with the queue mutex held. Drop the
        // turn on return, before enrollment can release and retake the guard.
        head();
        return owner.acquire();
    }

    std::size_t pending()
    {
        const std::scoped_lock lock(mutex_);
        return pending_.size();
    }

    std::chrono::milliseconds grace() const
    {
        return grace_;
    }

    std::uint64_t passes()
    {
        const std::scoped_lock lock(mutex_);
        return passes_;
    }

    std::size_t peak()
    {
        const std::scoped_lock lock(mutex_);
        return peak_;
    }
};
} // namespace tau::shora::cli
