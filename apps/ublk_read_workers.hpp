#pragma once
#include <tau/shora/base/base.hpp>
#include <condition_variable>
#include <exception>
#include <functional>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace tau::shora::lab {
// One queue owner submits a bounded batch and waits for every read, including
// failures, before returning tags to Linux or allowing a following mutation.
class ReadWorkers {
public:
    using Read = std::function<Bytes()>;
    struct Result { Bytes bytes; std::exception_ptr error; };

    explicit ReadWorkers(unsigned count) {
        require(count > 0, Errc::invalid, "empty read worker pool");
        for (unsigned i = 0; i < count; ++i)
            workers_.emplace_back([this](std::stop_token stop) { worker(stop); });
    }
    std::vector<Result> run(std::span<const Read> requests) {
        std::vector<Result> output(requests.size());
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
    void worker(std::stop_token stop) {
        std::unique_lock lock(mutex_);
        while (ready_.wait(lock, stop, [&] { return next_ < requests_.size(); })) {
            const auto index = next_++;
            const auto& read = requests_[index];
            auto& output = results_[index];
            lock.unlock();
            try { output.bytes = read(); }
            catch (...) { output.error = std::current_exception(); }
            lock.lock();
            if (--remaining_ == 0) done_.notify_one();
        }
    }
    std::mutex mutex_;
    std::condition_variable_any ready_;
    std::condition_variable done_;
    std::span<const Read> requests_;
    std::span<Result> results_;
    std::size_t next_ = 0, remaining_ = 0;
    // Destroy and join the threads before destroying the condition variables.
    std::vector<std::jthread> workers_;
};
}
