// thread_queue (RFC 0023 7.2): one worker per device calling the synchronous API, the fallback without
// io_uring that gives file members concurrency. Completions run on the submitting thread's reap.
#include "queues.hpp"

#include <condition_variable>
#include <new>
#include <thread>

namespace tau::shora::io
{
namespace
{
class thread_queue final : public hosted_queue
{
public:
    thread_queue(engine::shared_state& state, std::shared_ptr<storage_device> device, zoned_device* zoned)
        : state_(state)
        , device_(std::move(device))
        , zoned_(zoned)
        , worker_([this] { work(); })
    {
    }

    thread_queue(const thread_queue&) = delete;
    thread_queue& operator=(const thread_queue&) = delete;
    thread_queue(thread_queue&&) = delete;
    thread_queue& operator=(thread_queue&&) = delete;

    ~thread_queue() override
    {
        stop();
    }

    void submit(request& r) noexcept override
    {
        if (state_.cut_pending())
        {
            return; // abandoned until the cut is taken
        }
        {
            const std::scoped_lock lock(mutex_);
            if (stopped_)
            {
                return;
            }
            if (!boxes_.submitted(r))
            {
                state_.record(std::make_exception_ptr(std::bad_alloc()));
                return;
            }
            inbox_.push(r);
        }
        wake_.notify_one();
    }

    std::size_t reap(bool wait) noexcept override
    {
        const void* me = this_submitter();
        request_list done;
        {
            std::unique_lock lock(mutex_);
            if (wait)
            {
                completed_.wait(lock, [&] { return boxes_.ready(me); });
            }
            done = boxes_.take(me);
        }
        std::size_t count = 0;
        while (request* r = done.pop())
        {
            r->done(*r);
            ++count;
        }
        return count;
    }

    void abandon() noexcept override
    {
        std::unique_lock lock(mutex_);
        drop();
        idle_.wait(lock, [&] { return !busy_; });
    }

    void stop() noexcept override
    {
        {
            const std::scoped_lock lock(mutex_);
            stopped_ = true;
            drop();
        }
        wake_.notify_all();
        if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id())
        {
            worker_.join();
        }
    }

    std::uint32_t depth() const noexcept override
    {
        return 1;
    }

    const void* flush_domain() const noexcept override
    {
        return device_flush_domain(*device_);
    }

private:
    // Forgets every request; one the worker is executing is dropped when it finishes. `mutex_` is held.
    void drop()
    {
        inbox_ = {};
        boxes_.clear();
        ++generation_;
        completed_.notify_all();
    }

    void work()
    {
        std::unique_lock lock(mutex_);
        for (;;)
        {
            wake_.wait(lock, [&] { return stopped_ || !inbox_.empty(); });
            if (stopped_)
            {
                return;
            }
            request& r = *inbox_.pop();
            const auto generation = generation_;
            busy_ = true;
            lock.unlock();
            std::exception_ptr cut;
            try
            {
                r.result = execute(*device_, zoned_, r);
            }
            catch (...)
            {
                cut = std::current_exception();
            }
            if (cut)
            {
                state_.record(cut);
            }
            lock.lock();
            busy_ = false;
            idle_.notify_all();
            if (cut)
            {
                drop(); // the cut abandons this queue's requests
            }
            else if (generation == generation_ && !stopped_)
            {
                boxes_.completed(r);
                completed_.notify_all();
            }
        }
    }

    engine::shared_state& state_;
    std::shared_ptr<storage_device> device_;
    zoned_device* zoned_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::condition_variable completed_;
    std::condition_variable idle_;
    request_list inbox_;
    mailboxes boxes_;              // completed requests by submitter, and what each has in flight
    std::uint64_t generation_ = 0; // advanced by every drop
    bool busy_ = false;            // the worker executes a request outside the lock
    bool stopped_ = false;
    std::thread worker_; // last: it starts once everything above is initialized
};
} // namespace

std::unique_ptr<hosted_queue> make_thread_queue(
    engine::shared_state& state,
    std::shared_ptr<storage_device> device,
    zoned_device* zoned
)
{
    return std::make_unique<thread_queue>(state, std::move(device), zoned);
}
} // namespace tau::shora::io
