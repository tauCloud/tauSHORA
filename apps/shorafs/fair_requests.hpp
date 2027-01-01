#pragma once

#include "log_loop.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace tau::shora::cli
{
// Foreground FUSE callbacks only. A waiting callback owns its queue node.
// Removing any node, including a canceled or failed head, leaves no gap.
class fair_requests
{
    struct waiter;

    std::mutex mutex_;
    waiter* head_ = nullptr;
    waiter* tail_ = nullptr;
    std::size_t pending_ = 0;
    std::size_t peak_ = 0;
    using clock = std::chrono::steady_clock;
    const std::chrono::milliseconds grace_;
    std::uint64_t passes_ = 0;

    struct waiter
    {
        fair_requests& gate;
        waiter* previous = nullptr;
        waiter* next = nullptr;
        std::condition_variable ready;
        clock::time_point joined{};
        bool admitted = false;

        explicit waiter(fair_requests& owner)
            : gate(owner)
        {
            const std::scoped_lock lock(gate.mutex_);
            // The nonmovable stack frame is the queue node. A new head
            // cannot lose its place before it leaves, so skip wait().
            previous = gate.tail_;
            if (previous)
            {
                previous->next = this;
            }
            else
            {
                gate.head_ = this;
                admitted = true;
            }
            gate.tail_ = this;
            ++gate.pending_;
            gate.peak_ = std::max(gate.peak_, gate.pending_);
            if (gate.grace_.count())
            {
                // Only newly arriving callbacks may race for the guard.
                // Check the oldest pending callback, including contenders
                // already blocked on the guard. Never promote a sleeper
                // except at the head. A pass does not remove its node.
                joined = clock::now();
                if (previous && joined - gate.head_->joined < gate.grace_)
                {
                    ++gate.passes_;
                    admitted = true;
                }
            }
        }

        waiter(const waiter&) = delete;
        waiter& operator=(const waiter&) = delete;

        ~waiter()
        {
            const std::scoped_lock lock(gate.mutex_);
            --gate.pending_;
            if (previous)
            {
                previous->next = next;
            }
            else
            {
                gate.head_ = next;
            }
            if (next)
            {
                next->previous = previous;
                if (!previous)
                {
                    // Notify while the successor's stack node is protected.
                    next->ready.notify_one();
                }
            }
            else
            {
                gate.tail_ = previous;
            }
        }

        template <class Interrupted>
        bool wait(Interrupted& interrupted)
        {
            std::unique_lock lock(gate.mutex_);
            while (gate.head_ != this)
            {
                // Never call libfuse under the queue mutex. Polling avoids
                // storing a callback pointer beyond this request's lifetime.
                yield_receiver();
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

    // A lambda type as the default argument can take the symbol of one of
    // the caller's own lambdas under GCC 13.
    struct no_head
    {
        void operator()() const
        {
        }
    };

    template <class Owner, class Interrupted, class Head = no_head>
    std::unique_lock<std::mutex> acquire(Owner& owner, Interrupted interrupted, Head head = {})
    {
        waiter turn(*this);
        if ((!turn.admitted && !turn.wait(interrupted)) || interrupted())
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
        return pending_;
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
