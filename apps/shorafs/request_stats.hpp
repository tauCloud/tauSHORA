#pragma once

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <ostream>
#include <string_view>

namespace tau::shora::cli
{
enum class request_op
{
    read,
    write,
    sync,
    other
};

inline std::uint64_t monotonic_ns() noexcept
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// One stack record per callback. A failed admission leaves the later
// boundaries unset. In that case all remaining time belongs to the phase
// that actually failed, and no filesystem service time is invented.
struct request_sample
{
    std::uint64_t entered = 0, head = 0, locked = 0, ready = 0, end = 0;
    int code = 0, reply = 0;
};

class request_stats
{
    struct totals
    {
        std::uint64_t count = 0, errors = 0, interrupted = 0, reply_errors = 0;
        std::uint64_t queue_ns = 0, lock_ns = 0, enroll_ns = 0, hold_ns = 0;
        std::uint64_t wait_max_ns = 0, hold_max_ns = 0;
        std::uint64_t wait_1s = 0, hold_1s = 0, total_1s = 0;
        request_sample worst;

        void add(request_sample s)
        {
            constexpr std::uint64_t second = 1'000'000'000;
            if (!s.head)
            {
                s.head = s.end;
            }
            if (!s.locked)
            {
                s.locked = s.end;
            }
            if (!s.ready)
            {
                s.ready = s.end;
            }
            const auto wait = s.ready - s.entered;
            const auto hold = s.end - s.ready;
            if (!count || s.end - s.entered > worst.end - worst.entered)
            {
                worst = s;
            }
            ++count;
            errors += s.code != 0;
            interrupted += s.code == EINTR;
            reply_errors += s.reply < 0;
            queue_ns += s.head - s.entered;
            lock_ns += s.locked - s.head;
            enroll_ns += s.ready - s.locked;
            hold_ns += hold;
            wait_max_ns = std::max(wait_max_ns, wait);
            hold_max_ns = std::max(hold_max_ns, hold);
            wait_1s += wait >= second;
            hold_1s += hold >= second;
            total_1s += wait + hold >= second;
        }

        void append(std::ostream& out, std::string_view name) const
        {
            const auto field = [&](std::string_view key, auto value)
            { out << ",\"request_" << name << '_' << key << "\":" << value; };
            field("count", count);
            field("errors", errors);
            field("interrupted", interrupted);
            field("reply_errors", reply_errors);
            field("wait_ns", queue_ns + lock_ns + enroll_ns);
            field("queue_ns", queue_ns);
            field("lock_ns", lock_ns);
            field("enroll_ns", enroll_ns);
            field("hold_ns", hold_ns);
            field("wait_max_ns", wait_max_ns);
            field("hold_max_ns", hold_max_ns);
            field("wait_1s", wait_1s);
            field("hold_1s", hold_1s);
            field("total_1s", total_1s);
            field("total_max_ns", worst.end - worst.entered);
            field("worst_entered_ns", worst.entered);
            field("worst_wait_ns", worst.ready - worst.entered);
            field("worst_queue_ns", worst.head - worst.entered);
            field("worst_lock_ns", worst.locked - worst.head);
            field("worst_enroll_ns", worst.ready - worst.locked);
            field("worst_hold_ns", worst.end - worst.ready);
            field("worst_errno", worst.code);
            field("worst_reply", worst.reply);
        }
    };

    std::mutex mutex_;
    std::array<totals, 3> by_op_{};

public:
    // Only after releasing the maintenance guard, including on unwind.
    void record(request_op op, const request_sample& sample)
    {
        if (op != request_op::other)
        {
            const std::scoped_lock lock(mutex_);
            by_op_[static_cast<std::size_t>(op)].add(sample);
        }
    }

    // Called after the FUSE loop has joined all workers.
    void append(std::ostream& out) const
    {
        by_op_[0].append(out, "read");
        by_op_[1].append(out, "write");
        by_op_[2].append(out, "sync");
    }
};

struct request_timer
{
    request_stats* stats;
    request_op op;
    request_sample sample;

    request_timer(request_stats* destination, request_op operation, request_sample initial)
        : stats(destination)
        , op(operation)
        , sample(initial)
    {
    }

    request_timer(const request_timer&) = delete;
    request_timer& operator=(const request_timer&) = delete;

    ~request_timer()
    {
        if (stats)
        {
            stats->record(op, sample);
        }
    }

    void stop()
    {
        if (stats && !sample.end)
        {
            sample.end = monotonic_ns();
        }
    }

    // Declare after the guard, so errors thrown by the filesystem capture
    // the final timestamp before unlock, even if replying must happen later.
    struct scope
    {
        request_timer& timer;

        explicit scope(request_timer& owner)
            : timer(owner)
        {
        }

        scope(const scope&) = delete;
        scope& operator=(const scope&) = delete;

        ~scope()
        {
            timer.stop();
        }
    };
};
} // namespace tau::shora::cli
