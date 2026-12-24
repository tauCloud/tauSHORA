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
        if (fs_.staging_busy())
        {
            wake_.notify_one();
        }
        ++activity_;
        return lock;
    }

private:
    shora_fs& fs_;
    std::uint64_t activity_ = 0;
    std::mutex mutex_;
    std::condition_variable_any wake_;
    std::exception_ptr failure_;
    std::jthread worker_;

    void run(shora_fs& fs, std::stop_token stop)
    {
        std::unique_lock lock(mutex_);
        std::uint64_t checked = 0;
        while (!stop.stop_requested())
        {
            // A pass can wait for durable media. Give foreground work
            // priority until an entire sampling interval passes idle.
            auto before = activity_;
            const auto busy = fs.staging_busy();
            auto interval = std::chrono::milliseconds(busy ? 1 : 25);
            wake_.wait_for(lock, stop, interval, [&] { return !busy && fs.staging_busy(); });
            if (stop.stop_requested())
            {
                return;
            }
            try
            {
                // Staging must make progress even during continuous foreground
                // traffic. Never let an unsuccessful drain look like idle GC.
                if (before == activity_)
                {
                    fs.drain_append();
                }
                fs.writeback_step();
            }
            catch (...)
            {
                failure_ = std::current_exception();
                return;
            }
            if (before != activity_ || checked == fs.transaction_ || fs.staging_busy())
            {
                continue;
            }
            try
            {
                // Check once per mutation burst, then one bounded batch
                // per tick until above the low-water mark.
                if (!fs.maintain())
                {
                    checked = fs.transaction_;
                }
            }
            catch (const error& e)
            {
                if (e.code == errc::resource || e.code == errc::no_space)
                {
                    checked = fs.transaction_;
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
