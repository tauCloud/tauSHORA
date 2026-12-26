#pragma once

#include <tau/shora/fs/shora_fs.hpp>

#include <condition_variable>
#include <thread>

namespace tau::shora
{
// While this owner exists, every foreground access takes acquire(). The
// worker never holds an extent pointer across requests. Stop and join
// before handing the filesystem back to the caller.
class fs_maintenance
{
public:
    explicit fs_maintenance(shora_fs& fs)
        : fs_(fs)
    {
        if (fs.writable())
        {
            worker_ = std::jthread([this, &fs](std::stop_token stop) { run(fs, stop); });
        }
    }

    std::unique_lock<std::mutex> acquire()
    {
        std::unique_lock lock(mutex_);
        if (failure_)
        {
            std::rethrow_exception(failure_);
        }
        if (fs_.staging_busy() || (fs_.incremental_gc() && checked_ != fs_.transaction_))
        {
            wake_.notify_one();
        }
        ++activity_;
        return lock;
    }

private:
    shora_fs& fs_;
    std::uint64_t activity_ = 0, checked_ = 0;
    std::mutex mutex_;
    std::condition_variable_any wake_;
    std::exception_ptr failure_;
    std::jthread worker_;

    void run(shora_fs& fs, std::stop_token stop)
    {
        std::unique_lock lock(mutex_);
        bool more = false;
        bool gc_turn = false;
        while (!stop.stop_requested())
        {
            // Always drop the guard between publications, including
            // consecutive slices of the same victim.
            const auto before = activity_;
            const bool busy = fs.staging_busy() || more;
            auto interval = std::chrono::milliseconds(busy ? 1 : 25);
            wake_.wait_for(
                lock,
                stop,
                interval,
                [&]
                {
                    return !busy
                           && (fs.staging_busy()
                               || (fs.incremental_gc() && checked_ != fs.transaction_ && before != activity_));
                }
            );
            if (stop.stop_requested())
            {
                return;
            }
            if (fs.enrolling_ || fs.job_failed_)
            {
                // Admission drained both write windows before handing the
                // native roster to the replacement worker.
                more = false;
                continue;
            }
            try
            {
                // Staging must make progress even during continuous foreground
                // traffic. Never let an unsuccessful drain look like idle GC.
                if (!busy && before == activity_)
                {
                    fs.drain_append();
                }
                const bool collect_first = gc_turn && fs.incremental_gc() && checked_ != fs.transaction_;
                if (!collect_first && fs.writeback_step())
                {
                    gc_turn = true;
                    continue;
                }
            }
            catch (...)
            {
                failure_ = std::current_exception();
                return;
            }
            more = false;
            gc_turn = false;
            if (checked_ == fs.transaction_ || (!fs.incremental_gc() && (before != activity_ || fs.staging_busy())))
            {
                continue;
            }
            try
            {
                // Pipelined mounts can service one bounded publication
                // under load. Legacy mounts still require an idle interval.
                const auto progress = fs.maintain();
                more = progress && fs.incremental_gc();
                if (!progress)
                {
                    checked_ = fs.transaction_;
                }
            }
            catch (const error& e)
            {
                if (e.code == errc::resource || e.code == errc::no_space)
                {
                    checked_ = fs.transaction_;
                    continue;
                }
                failure_ = std::current_exception();
                return;
            }
            catch (...)
            {
                failure_ = std::current_exception();
                return;
            }
        }
    }
};
} // namespace tau::shora
