#pragma once

#include <tau/shora/io/path_timing.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>

namespace tau::shora::cli
{
enum class request_op
{
    read,
    write,
    sync,
    lookup,
    getattr,
    setattr,
    create,
    open,
    release,
    rename,
    unlink,
    statfs,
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
    // Optional second admission for an unlocked read hint. The first
    // critical section ends at unlocked. The second starts at ready.
    std::uint64_t unlocked = 0, hinted = 0, again = 0;
    // Additional demand rounds after the optional hint.
    std::uint64_t fetch_ns = 0, requeue_ns = 0, relock_ns = 0;
    bool uring = false;
    std::uint64_t intervening = 0;
    io::path_timing path{};

    std::uint64_t queue_ns() const
    {
        return head - entered + (again - hinted) + requeue_ns;
    }

    std::uint64_t lock_ns() const
    {
        return locked - head + (unlocked ? ready - again : 0) + relock_ns;
    }

    std::uint64_t enroll_ns() const
    {
        return unlocked ? 0 : ready - locked;
    }

    std::uint64_t wait_ns() const
    {
        return queue_ns() + lock_ns() + enroll_ns();
    }

    std::uint64_t hold_ns() const
    {
        return end - ready + (unlocked ? unlocked - locked : 0) - fetch_ns - requeue_ns - relock_ns;
    }
};

class request_stats
{
    struct totals
    {
        std::uint64_t count = 0, errors = 0, interrupted = 0, reply_errors = 0;
        std::uint64_t queue_ns = 0, lock_ns = 0, enroll_ns = 0, hold_ns = 0;
        std::uint64_t wait_max_ns = 0, hold_max_ns = 0;
        std::uint64_t wait_1s = 0, hold_1s = 0, total_1s = 0;
        std::uint64_t hints = 0, hint_ns = 0, hint_max_ns = 0, hint_1s = 0;
        std::uint64_t fetch_ns = 0;
        std::uint64_t uring = 0;
        request_sample worst;
        io::path_timing path{};
        std::uint64_t intervening = 0;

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
            fetch_ns += s.fetch_ns;
            if (s.unlocked)
            {
                if (!s.hinted)
                {
                    s.hinted = s.end;
                }
                if (!s.again)
                {
                    s.again = s.end;
                }
                const auto hint = s.hinted - s.unlocked;
                ++hints;
                hint_ns += hint;
                hint_max_ns = std::max(hint_max_ns, hint);
                hint_1s += hint >= second;
            }
            const auto wait = s.wait_ns();
            const auto hold = s.hold_ns();
            if (!count || s.end - s.entered > worst.end - worst.entered)
            {
                worst = s;
            }
            ++count;
            path.add(s.path);
            intervening += s.intervening;
            uring += s.uring;
            errors += s.code != 0;
            interrupted += s.code == EINTR;
            reply_errors += s.reply < 0;
            queue_ns += s.queue_ns();
            lock_ns += s.lock_ns();
            enroll_ns += s.enroll_ns();
            hold_ns += hold;
            wait_max_ns = std::max(wait_max_ns, wait);
            hold_max_ns = std::max(hold_max_ns, hold);
            wait_1s += wait >= second;
            hold_1s += hold >= second;
            total_1s += s.end - s.entered >= second;
        }

        void append(std::ostream& out, std::string_view name, bool transport, bool profile) const
        {
            const auto field = [&](std::string_view key, auto value)
            { out << ",\"request_" << name << '_' << key << "\":" << value; };
            field("count", count);
            if (transport)
            {
                field("uring", uring);
                field("worst_uring", static_cast<unsigned>(worst.uring));
            }
            if (profile)
            {
                field("intervening", intervening);
                field("worst_intervening", worst.intervening);
                for (std::size_t i = 0; i < path.ns.size(); ++i)
                {
                    auto phase = std::string(io::path_timing::names[i]) + "_ns";
                    field("path_" + phase, path.ns[i]);
                    field("worst_path_" + phase, worst.path.ns[i]);
                }
            }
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
            field("worst_wait_ns", worst.wait_ns());
            field("worst_queue_ns", worst.queue_ns());
            field("worst_lock_ns", worst.lock_ns());
            field("worst_enroll_ns", worst.enroll_ns());
            field("worst_hold_ns", worst.hold_ns());
            if (hints)
            {
                field("hints", hints);
                field("hint_ns", hint_ns);
                field("hint_max_ns", hint_max_ns);
                field("hint_1s", hint_1s);
                field("worst_hint_ns", worst.hinted - worst.unlocked);
            }
            if (fetch_ns)
            {
                field("fetch_ns", fetch_ns);
                field("worst_fetch_ns", worst.fetch_ns);
            }
            field("worst_errno", worst.code);
            field("worst_reply", worst.reply);
        }
    };

    // Lifetime-only metadata timing. Keep the read/write/sync admin
    // windows and their acquisition counters independent.
    struct metadata
    {
        std::uint64_t count = 0, wait = 0, hold = 0;
    };

    static constexpr std::array<std::string_view, 9>
        names{"lookup", "getattr", "setattr", "create", "open", "release", "rename", "unlink", "statfs"};
    std::array<metadata, names.size()> metadata_{};
    using series = std::array<totals, 3>;
    std::mutex mutex_;
    series by_op_{};

    // The admin socket can inspect one interval while the lifetime
    // counters continue unchanged. Never retain individual requests.
    friend struct request_timer;
    bool observed_ = false;
    const bool profile_;
    std::atomic<std::uint64_t> turns_{};
    std::atomic<unsigned> active_{};
    std::uint64_t generation_ = 0, started_ = 0, crossed_ = 0;
    series interval_{};

    void fields(std::ostream& out, const series& data, bool transport) const
    {
        data[0].append(out, "read", transport, profile_);
        data[1].append(out, "write", transport, profile_);
        data[2].append(out, "sync", transport, profile_);
    }

public:
    explicit request_stats(bool profile = false)
        : profile_(profile)
    {
    }

    bool profiling() const
    {
        return profile_;
    }

    // A ticket counts a successful acquisition by a measured caller.
    // A contender already waiting at entry can acquire before this one.
    std::uint64_t turns() const
    {
        return turns_.load(std::memory_order_relaxed);
    }

    std::uint64_t acquired_since(std::uint64_t start)
    {
        return turns_.fetch_add(1, std::memory_order_relaxed) - start;
    }

    // Set once, before the admin thread and FUSE workers start.
    void enable_observation()
    {
        observed_ = true;
    }

    // Only after releasing the maintenance guard, including on unwind.
    void record(request_op op, const request_sample& sample)
    {
        if (op != request_op::other)
        {
            const std::scoped_lock lock(mutex_);
            const auto index = static_cast<std::size_t>(op);
            if (op >= request_op::lookup)
            {
                auto& item = metadata_[index - static_cast<std::size_t>(request_op::lookup)];
                const auto ready = sample.ready ? sample.ready : sample.end;
                ++item.count;
                item.wait += ready - sample.entered;
                item.hold += sample.end - ready;
                return;
            }
            by_op_[index].add(sample);
            if (generation_)
            {
                interval_[index].add(sample);
                // A worker could have taken its timestamp just before a
                // new interval but registered the timer just after it.
                crossed_ += sample.entered < started_;
            }
        }
    }

    // Sample only the statistics lock. In particular an ongoing slow
    // request must not block the observer on the filesystem guard.
    std::optional<std::string> snapshot(bool begin, unsigned uring_depth)
    {
        series data;
        std::uint64_t generation;
        std::uint64_t started;
        std::uint64_t crossed;
        std::uint64_t now;
        unsigned active;
        {
            const std::scoped_lock lock(mutex_);
            active = active_.load();
            if (!observed_ || (begin && active))
            {
                return std::nullopt;
            }
            now = monotonic_ns();
            if (begin)
            {
                ++generation_;
                started_ = now;
                crossed_ = 0;
                interval_ = {};
            }
            generation = generation_;
            started = started_;
            crossed = crossed_;
            data = generation ? interval_ : by_op_;
        }
        std::ostringstream out;
        out << R"({"window":)" << generation << R"(,"started_ns":)" << started << R"(,"sampled_ns":)" << now
            << R"(,"in_flight":)" << active << R"(,"crossed":)" << crossed;
        if (uring_depth)
        {
            out << R"(,"fuse_uring_depth":)" << uring_depth;
        }
        fields(out, data, uring_depth != 0);
        out << '}';
        return out.str();
    }

    // Called after the FUSE loop has joined all workers.
    void append(std::ostream& out, bool transport = false) const
    {
        fields(out, by_op_, transport);
        for (std::size_t i = 0; profile_ && i < names.size(); ++i)
        {
            const auto& item = metadata_[i];
            out << ",\"request_" << names[i] << "_count\":" << item.count << ",\"request_" << names[i]
                << "_wait_ns\":" << item.wait << ",\"request_" << names[i] << "_hold_ns\":" << item.hold;
        }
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
        if (stats && op < request_op::lookup && stats->observed_)
        {
            ++stats->active_;
        }
    }

    request_timer(const request_timer&) = delete;
    request_timer& operator=(const request_timer&) = delete;

    ~request_timer()
    {
        if (stats)
        {
            stats->record(op, sample);
            if (op < request_op::lookup && stats->observed_)
            {
                --stats->active_;
            }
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
