#include <tau/shora/base/ranked_mutex.hpp>

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>

namespace tau::shora
{
namespace
{
void default_handler(lock_rank acquired, lock_rank held) noexcept
{
    std::fprintf(
        stderr,
        "lock order violation: rank %u acquired while holding rank %u (RFC 0023 6.1)\n",
        static_cast<unsigned>(acquired),
        static_cast<unsigned>(held)
    );
    std::abort();
}

std::atomic<lock_rank_handler> handler{&default_handler};

// The locks this thread holds, in acquisition order. The deepest nesting in the engine is a handful of
// locks; deeper stacks are counted but not checked.
struct held_locks
{
    struct entry
    {
        const void* lock = nullptr;
        lock_rank rank = lock_rank::array_jobs;
    };

    std::array<entry, 16> entries;
    std::size_t size = 0;
    std::size_t overflow = 0;
    unsigned suspended = 0;
};

thread_local held_locks held;
} // namespace

lock_rank_handler set_lock_rank_handler(lock_rank_handler next) noexcept
{
    return handler.exchange(next != nullptr ? next : &default_handler);
}

void detail::rank_record(lock_rank rank, const void* lock) noexcept
{
    if (held.size == held.entries.size())
    {
        ++held.overflow;
        return;
    }
    held.entries[held.size++] = {lock, rank};
}

void detail::rank_acquire(lock_rank rank, const void* lock) noexcept
{
    if (held.suspended == 0 && held.size > 0 && rank <= held.entries[held.size - 1].rank)
    {
        handler.load()(rank, held.entries[held.size - 1].rank);
    }
    rank_record(rank, lock);
}

void detail::rank_release(const void* lock) noexcept
{
    // Locks may be released out of order (a unique_lock released early, a condition wait).
    for (std::size_t i = held.size; i-- > 0;)
    {
        if (held.entries[i].lock == lock)
        {
            for (std::size_t j = i; j + 1 < held.size; ++j)
            {
                held.entries[j] = held.entries[j + 1];
            }
            --held.size;
            return;
        }
    }
    if (held.overflow > 0)
    {
        --held.overflow;
    }
}

lock_rank_suspension::lock_rank_suspension() noexcept
{
    ++held.suspended;
}

lock_rank_suspension::~lock_rank_suspension()
{
    --held.suspended;
}

void ranked_shared_mutex::lock()
{
    detail::rank_acquire(rank_, this);
    std::unique_lock lock(mutex_);
    ++waiting_writers_;
    writers_.wait(lock, [&] { return !writer_ && active_readers_ == 0; });
    --waiting_writers_;
    writer_ = true;
}

bool ranked_shared_mutex::try_lock()
{
    const std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock || writer_ || waiting_writers_ || active_readers_)
    {
        return false;
    }
    writer_ = true;
    detail::rank_record(rank_, this);
    return true;
}

void ranked_shared_mutex::unlock()
{
    detail::rank_release(this);
    {
        const std::scoped_lock lock(mutex_);
        writer_ = false;
    }
    writers_.notify_one();
    readers_.notify_all();
}

void ranked_shared_mutex::lock_shared()
{
    detail::rank_acquire(rank_, this);
    std::unique_lock lock(mutex_);
    readers_.wait(lock, [&] { return !writer_ && waiting_writers_ == 0; });
    ++active_readers_;
}

void ranked_shared_mutex::unlock_shared()
{
    detail::rank_release(this);
    bool last = false;
    {
        const std::scoped_lock lock(mutex_);
        last = --active_readers_ == 0;
    }
    if (last)
    {
        writers_.notify_one();
    }
}
} // namespace tau::shora
