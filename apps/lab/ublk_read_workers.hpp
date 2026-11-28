#pragma once
#include <tau/shora/base/base.hpp>

#include <condition_variable>
#include <exception>
#include <functional>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace tau::shora::lab
{
// One queue owner submits a bounded batch and waits for every read, including
// failures, before returning tags to Linux or allowing a following mutation.
class read_workers
{
public:
    using read_function = std::function<byte_buffer()>;

    struct read_result
    {
        byte_buffer bytes;
        std::exception_ptr error;
    };

    explicit read_workers(unsigned count)
    {
        require(count > 0, errc::invalid, "empty read worker pool");
        for (unsigned i = 0; i < count; ++i)
        {
            workers_.emplace_back([this](std::stop_token stop) { worker(stop); });
        }
    }

    std::vector<read_result> run(std::span<const read_function> requests)
    {
        std::vector<read_result> output(requests.size());
        std::unique_lock lock(mutex_);
        requests_ = requests;
        results_ = output;
        next_ = 0;
        remaining_ = requests.size();
        ready_.notify_all();
        done_.wait(lock, [&] { return remaining_ == 0; });
        requests_ = {};
        results_ = {};
        return output;
    }

private:
    void worker(std::stop_token stop)
    {
        std::unique_lock lock(mutex_);
        while (ready_.wait(lock, stop, [&] { return next_ < requests_.size(); }))
        {
            const auto index = next_++;
            const auto& read = requests_[index];
            auto& output = results_[index];
            lock.unlock();
            try
            {
                output.bytes = read();
            }
            catch (...)
            {
                output.error = std::current_exception();
            }
            lock.lock();
            if (--remaining_ == 0)
            {
                done_.notify_one();
            }
        }
    }

    std::mutex mutex_;
    std::condition_variable_any ready_;
    std::condition_variable done_;
    std::span<const read_function> requests_;
    std::span<read_result> results_;
    std::size_t next_ = 0, remaining_ = 0;
    // Destroy and join the threads before destroying the condition variables.
    std::vector<std::jthread> workers_;
};
} // namespace tau::shora::lab
