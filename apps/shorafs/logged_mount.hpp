#pragma once

#include <tau/shora/fs/control.hpp>
#include <tau/shora/fs/logged_session.hpp>
#include "log_group.hpp"
#include "log_loop.hpp"
#include "log_policy.hpp"

#include <condition_variable>
#include <map>
#include <ostream>
#include <thread>

namespace tau::shora::cli
{
void report_log(std::ostream& out, const fs_log_stats& stats);
void report_images(std::ostream& out, const fs_image_stats& stats);

#if defined(TAU_SHORA_DISPATCH)
void trace_wait(const char* event);
void trace_installer(std::mutex& guard);
void park_at_unlock(std::mutex& guard, const char* variable);
#else
inline void trace_wait(const char*)
{
}
#endif

// The FUSE callbacks use the same operations and handle rules for both
// filesystems. Keep request retries, RAM copies and directory handles here.
class logged_mount
{
    friend class log_maintenance;
    logged_session session_;
    const bool writable_;
    const std::size_t max_write_;
    file_cache cache_;
    log_profile profile_;
    std::uint64_t last_turn_ = 0;
    using file = shora_fs::file;
    using listing = std::vector<shora_fs::directory_entry>;
    std::mutex mutex_;
    log_group group_;
    std::condition_variable_any wake_;
    bool serving_ = false, interruptible_ = false, stopped_ = false;
    shora_fs::statistics counters_{};
    static inline thread_local std::uint64_t thread_barrier_ns = 0;
    std::uint64_t batches_ = 0, pages_ = 0, copies_ = 0, retries_ = 0, background_ = 0;

    file_cache::file snapshot(std::uint64_t ino, logged_session::demand* work = nullptr);
    void account(const logged_session::drain_result& result);
    void record_turn(logged_session::drain_result& result, std::uint64_t start, std::uint64_t cpu, const char* reason);

public:
    logged_mount(
        const zoned_file_set& members,
        const std::string& volume,
        const std::vector<std::string>& legs,
        bool writable,
        std::size_t cache_bytes,
        bool automatic,
        logged_index_cache cache,
        bool direct = false
    );

    logged_mount(
        const zoned_file_set& members,
        const std::string& volume,
        const write_log::devices& logs,
        bool writable,
        std::size_t cache_bytes,
        bool automatic,
        logged_index_cache cache = {}
    );

    void check() const
    {
        session_.check();
    }

    std::uint32_t log_block() const
    {
        return session_.stats().log_block;
    }

    std::size_t entries() const
    {
        const auto s = session_.usage();
        return s.files - s.free_files - 1;
    }

    bool writable() const
    {
        return writable_;
    }

    void require_live() const
    {
        session_.check_health();
    }

    void wait_for_submission() const
    {
        if (session_.submitting())
        {
            session_.stats();
        }
    }

    static unsigned format_version()
    {
        return 3;
    }

    static bool pending_data(std::uint64_t)
    {
        return false;
    }

    std::size_t max_write() const
    {
        return max_write_;
    }

    auto work_counters() const
    {
        // Group waiters overlap. Charge a trace row only for time
        // spent in sync on the current callback thread.
        shora_fs::statistics result{};
        result.barrier_ns = thread_barrier_ns;
        return result;
    }

    auto stats() const
    {
        return session_.usage();
    }

    auto cache_stats() const
    {
        return cache_.stats();
    }

    auto tier_stats() const
    {
        return cache_.tier_stats();
    }

    auto stat(std::uint64_t ino) const
    {
        return session_.stat(ino);
    }

    auto lookup(const std::string& name, std::uint64_t parent) const
    {
        return session_.lookup(name, parent);
    }

    auto orphans() const
    {
        return session_.orphans();
    }

    bool directory_empty(std::uint64_t ino) const
    {
        return session_.directory_empty(ino);
    }

    auto seek(std::uint64_t ino, std::uint64_t offset, shora_fs::seek_target target) const
    {
        return session_.seek(ino, offset, target);
    }

    void open_directory(std::uint64_t ino, std::uint64_t handle);
    void read_directory(std::uint64_t ino, std::uint64_t handle, std::uint64_t offset, listing& out) const;
    void close_directory(std::uint64_t ino, std::uint64_t handle);
    file create(const std::string& name, std::uint64_t parent, std::optional<shora_fs::attributes> attrs);
    file mkdir(const std::string& name, std::uint64_t parent, std::optional<shora_fs::attributes> attrs);
    void rmdir(const std::string& name, std::uint64_t parent);
    void unlink(const std::string& name, std::uint64_t parent, bool keep);
    void rename(const std::string& from, const std::string& to, std::uint64_t parent, std::uint64_t dest, bool keep);
    void exchange(std::uint64_t first, std::uint64_t second);
    void reclaim(std::uint64_t ino);
    void touch_access(std::uint64_t ino);
    void set_attributes(std::uint64_t ino, const shora_fs::attribute_change& change);
    void truncate(std::uint64_t ino, std::uint64_t size);

    void truncate_zero(std::uint64_t ino)
    {
        truncate(ino, 0);
    }

    std::function<void()> prepare_read_hint(std::uint64_t ino, std::uint64_t offset, std::size_t length) const
    {
        if (length >= 128_KiB)
        {
            return session_.prepare_read_hint(ino, offset, length);
        }
        // Match file_cache's whole-page loads on either side of an
        // unaligned request. One side may already be pinned or dirty.
        constexpr auto page = file_cache::page_size;
        const auto prepare = [&](auto number) -> std::function<void()>
        {
            if (cache_.may_hit(ino, number))
            {
                return {};
            }
            return session_.prepare_read_hint(ino, number * page, length);
        };
        auto first = prepare(offset / page);
        if (offset % page)
        {
            if (auto last = prepare(offset / page + 1))
            {
                if (!first)
                {
                    return last;
                }
                return [first = std::move(first), last = std::move(last)]
                {
                    first();
                    last();
                };
            }
        }
        return first;
    }

    auto read_stats() const
    {
        return session_.read_stats();
    }

    byte_buffer read(
        std::uint64_t ino,
        std::uint64_t offset,
        std::size_t length,
        logged_session::demand* work = nullptr
    );

    auto prepare_image(std::uint64_t ino, std::uint64_t offset) const
    {
        return session_.prepare_image(ino, offset);
    }

    void write(
        std::uint64_t ino,
        std::uint64_t offset,
        std::span<const std::uint8_t> bytes,
        bool buffered,
        const write_log::prepared_page* prepared = nullptr,
        logged_session::demand* work = nullptr
    );
    void punch_hole(std::uint64_t ino, std::uint64_t offset, std::uint64_t length);
    void zero_range(std::uint64_t ino, std::uint64_t offset, std::uint64_t length, bool keep_size);
    std::size_t copy_range(
        std::uint64_t source,
        std::uint64_t from,
        std::uint64_t dest,
        std::uint64_t to,
        std::size_t length
    );
    void cache_file(
        std::uint64_t ino,
        shora_fs::selection action,
        std::uint64_t offset = 0,
        std::optional<std::uint64_t> length = {}
    );
    void collect_batch();
    void sync();

    // Set before starting the worker. Shutdown may abandon a private
    // installation only when the mount will leave its log attached.
    void allow_fast_close()
    {
        interruptible_ = true;
    }

    void finish(bool drain);
    fs_log_stats log_stats() const;
    fs_image_stats image_stats() const;
    void report(std::ostream& out) const;
};

// A single sequencer for foreground edits and log barriers. The
// installer borrows it only to freeze a cut and retire that cut.
class log_maintenance
{
    logged_mount& fs_;
    using clock = std::chrono::steady_clock;
    clock::time_point deadline_ = clock::time_point::max();
    clock::time_point next_turn() const;
    void reschedule();
    std::uint64_t turns_ = 0, started_ = 0;
    unsigned waiting_ = 0, resuming_ = 0, refusals_ = 0;
    retirement_clock pacing_;
    bool recovering_ = false;
    bool advance(std::unique_lock<std::mutex>& guard, bool& collected);

    static void record_wait(log_interval& total, const char* reason, std::uint64_t ns);

    struct refusal_timer
    {
        log_maintenance& owner;
        const char* reason;
        clock::time_point start = clock::now();

        // Include waits for a native flush and followers of an
        // ordered append, even when nobody needs a new turn.
        refusal_timer(log_maintenance& worker, const char* why)
            : owner(worker)
            , reason(why)
        {
            if (++owner.refusals_ == 1)
            {
                owner.fs_.session_.pause_scans(true);
            }
        }

        refusal_timer(const refusal_timer&) = delete;
        refusal_timer& operator=(const refusal_timer&) = delete;

        ~refusal_timer()
        {
            if (!--owner.refusals_)
            {
                owner.fs_.session_.pause_scans(false);
            }
            record_wait(
                owner.fs_.profile_.refused,
                reason,
                std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - start).count()
            );
        }
    };

    // Refused direct appends in order of arrival. Only the oldest waits
    // on the worker. The rest follow one by one as it leaves, so no
    // later append can take the space which a turn or flush releases.
    struct refused_append
    {
        bool waiting = false, resumed = false;
    };

    std::uint64_t arrivals_ = 0;
    std::map<std::uint64_t, refused_append> refused_;
    void resumed();
    bool retry_append(std::unique_lock<std::mutex>& guard, std::uint64_t arrival, bool& collected);
    std::exception_ptr failure_;
    std::jthread worker_;
    void run(std::stop_token stop);

public:
    explicit log_maintenance(logged_mount& fs);
    std::unique_lock<std::mutex> acquire(bool barrier = false, bool write = false, bool observe = false);

    // Retry at the callback boundary. An intervening edit may
    // change the lookup result, append offset or orphan decision.
    template <class F>
    void request(std::unique_lock<std::mutex>& guard, F invoke)
    {
        bool collected = false;
        const auto arrival = ++arrivals_;
        for (;;)
        {
            try
            {
                fs_.session_.hold_appends(!refused_.empty() && refused_.begin()->first < arrival);
                invoke();
                reschedule();
                return;
            }
            catch (const logged_session::append_retry& refusal)
            {
                const refusal_timer timer{*this, refusal.what()};
                trace_wait(refusal.what());
                if (!retry_append(guard, arrival, collected))
                {
                    throw;
                }
                trace_wait("retry");
            }
            catch (const logged_session::retry& refusal)
            {
                const refusal_timer timer{*this, refusal.what()};
                trace_wait(refusal.what());
                if (!advance(guard, collected))
                {
                    throw;
                }
                trace_wait("retry");
            }
        }
    }

    struct observation
    {
        log_maintenance& owner;

        auto acquire()
        {
            return owner.acquire(false, false, true);
        }
    };

    struct write_queue
    {
        log_maintenance& owner;

        auto acquire()
        {
            return owner.acquire(false, true);
        }
    };
};
} // namespace tau::shora::cli
