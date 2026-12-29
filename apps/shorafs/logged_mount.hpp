#pragma once

#include <tau/shora/fs/control.hpp>
#include <tau/shora/fs/logged_session.hpp>
#include "log_group.hpp"

#include <condition_variable>
#include <ostream>
#include <thread>

namespace tau::shora::cli
{
void report_log(std::ostream& out, const fs_log_stats& stats);

// The FUSE callbacks use the same operations and handle rules for both
// filesystems. Keep request retries, RAM copies and directory handles here.
class logged_mount
{
    friend class log_maintenance;
    logged_session session_;
    const bool writable_;
    const std::size_t max_write_;
    file_cache cache_;
    using file = shora_fs::file;
    using listing = std::vector<shora_fs::directory_entry>;
    using view = std::shared_ptr<const listing>;
    std::map<std::pair<std::uint64_t, std::uint64_t>, view> directories_;
    std::map<std::uint64_t, view> current_;
    std::mutex mutex_;
    log_group group_;
    std::condition_variable_any wake_;
    bool serving_ = false, waiting_ = false;
    bool await_step();
    shora_fs::statistics counters_{};
    static inline thread_local std::uint64_t thread_barrier_ns = 0;
    std::uint64_t batches_ = 0, pages_ = 0, copies_ = 0, retries_ = 0, background_ = 0;

    file_cache::file snapshot(std::uint64_t ino);
    bool step(bool force);
    void account(const logged_session::drain_result& result);

    // Retry only the refused logical operation. No reply, handle change
    // or second resolution of O_APPEND is inside this loop.
    template <class F>
    auto mutate(F fn)
    {
        bool collected = false;
        for (;;)
        {
            try
            {
                return fn();
            }
            catch (const error& e)
            {
                if (e.code != errc::no_space)
                {
                    throw;
                }
                if (!await_step() && !step(true))
                {
                    if (collected || !session_.collect())
                    {
                        throw;
                    }
                    collected = true;
                }
                ++retries_;
            }
        }
    }

public:
    logged_mount(
        const zoned_file_set& members,
        const std::string& volume,
        const std::vector<std::string>& legs,
        bool writable,
        std::size_t cache_bytes,
        bool automatic
    );

    void check() const
    {
        session_.check();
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
        session_.stats();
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

    byte_buffer read(std::uint64_t ino, std::uint64_t offset, std::size_t length);
    void write(std::uint64_t ino, std::uint64_t offset, std::span<const std::uint8_t> bytes);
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
    void finish(bool drain);
    fs_log_stats log_stats() const;
    void report(std::ostream& out) const;
};

// A single sequencer for foreground edits and log barriers. The
// installer borrows it only to freeze a cut and retire that cut.
class log_maintenance
{
    logged_mount& fs_;
    bool pressure_ = false;
    std::exception_ptr failure_;
    std::jthread worker_;
    void run(std::stop_token stop);

public:
    explicit log_maintenance(logged_mount& fs);
    std::unique_lock<std::mutex> acquire(bool barrier = false, bool write = false);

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
