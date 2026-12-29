#pragma once
// Ranked locks (RFC 0023 6.1, rule R5, S1-11). Every lock of the native engine's hierarchy has a rank,
// and a thread acquires locks in strictly increasing rank only (a try_lock is exempt: it never waits). Each thread
// keeps the ranks it holds on a small thread-local stack; an acquisition at or below the highest rank held is a
// violation, which runs the violation handler (by default: print and abort). The check is always on: it costs a
// thread-local push and pop per acquisition.
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace tau::shora
{
// The ranks of RFC 0023 6.1. Gaps leave room; only the order matters.
enum class lock_rank : std::uint8_t
{
    array_jobs = 34,     // L3d: stripe_array administration and jobs, one at a time (held across I/O)
    array_commit = 36,   // L3e: the one commit or checkpoint in flight (held across I/O)
    array_state = 40,    // L4: stripe_array::state_lock_ (never across foreground I/O)
    zone = 50,           // L5: zone_runtime::lock
    bands = 60,          // L6: band_allocator::mutex_
    index_stage = 68,    // L7a: an embedded index's staging lock (apply and record one change set)
    index = 70,          // L7: paged_index::mutex_
    journal_pending = 80 // L8: completion numbers, coverage, waiters, dirty sets
};

// Called with the rank being acquired and the highest rank held. Must not return to a caller that then
// relies on the order; the default prints both and aborts.
using lock_rank_handler = void (*)(lock_rank acquired, lock_rank held) noexcept;
// Installs `handler` (nullptr restores the default) and returns the previous one. For tests.
lock_rank_handler set_lock_rank_handler(lock_rank_handler next) noexcept;

namespace detail
{
void rank_acquire(lock_rank rank, const void* lock) noexcept;
void rank_record(lock_rank rank, const void* lock) noexcept;
void rank_release(const void* lock) noexcept;
} // namespace detail

// Suspends the rank check on this thread while it lives. Only for a nested call whose locks no other
// thread can hold at that point; the reason belongs at the use. The one sanctioned use is the tests' B1
// audit, which assembles a separate array inside a device call of the audited one.
class lock_rank_suspension
{
public:
    lock_rank_suspension() noexcept;
    lock_rank_suspension(const lock_rank_suspension&) = delete;
    lock_rank_suspension& operator=(const lock_rank_suspension&) = delete;
    lock_rank_suspension(lock_rank_suspension&&) = delete;
    lock_rank_suspension& operator=(lock_rank_suspension&&) = delete;
    ~lock_rank_suspension();
};

// A std::mutex with a rank. Lockable, so std::scoped_lock, std::unique_lock and
// std::condition_variable_any work with it.
class ranked_mutex
{
public:
    explicit ranked_mutex(lock_rank rank) noexcept
        : rank_(rank)
    {
    }

    ranked_mutex(const ranked_mutex&) = delete;
    ranked_mutex& operator=(const ranked_mutex&) = delete;
    ranked_mutex(ranked_mutex&&) = delete;
    ranked_mutex& operator=(ranked_mutex&&) = delete;
    ~ranked_mutex() = default;

    void lock()
    {
        detail::rank_acquire(rank_, this);
        mutex_.lock();
    }

    bool try_lock()
    {
        if (!mutex_.try_lock())
        {
            return false;
        }
        // A try never waits, so it cannot close a cycle: it is recorded, not checked.
        detail::rank_record(rank_, this);
        return true;
    }

    void unlock()
    {
        detail::rank_release(this);
        mutex_.unlock();
    }

private:
    std::mutex mutex_;
    lock_rank rank_;
};

// A ranked reader-writer lock that prefers writers: once a writer waits, new readers wait too, so a
// capture (L4 exclusive) is never starved by a stream of admissions. Not recursive in either mode.
class ranked_shared_mutex
{
public:
    explicit ranked_shared_mutex(lock_rank rank) noexcept
        : rank_(rank)
    {
    }

    ranked_shared_mutex(const ranked_shared_mutex&) = delete;
    ranked_shared_mutex& operator=(const ranked_shared_mutex&) = delete;
    ranked_shared_mutex(ranked_shared_mutex&&) = delete;
    ranked_shared_mutex& operator=(ranked_shared_mutex&&) = delete;
    ~ranked_shared_mutex() = default;

    void lock();
    bool try_lock();
    void unlock();
    void lock_shared();
    void unlock_shared();

private:
    std::mutex mutex_;
    std::condition_variable readers_;
    std::condition_variable writers_;
    std::uint32_t active_readers_ = 0, waiting_writers_ = 0;
    bool writer_ = false;
    lock_rank rank_;
};
} // namespace tau::shora
