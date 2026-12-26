// uring_queue (RFC 0023 7.2, S1-10): io_uring for devices with descriptor access (direct_access).
//
// One issuer thread owns the ring: it alone submits to it and reaps it. submit() pushes onto a
// mutex-protected intrusive inbox and wakes the issuer through an eventfd whose read the issuer keeps
// armed in the ring. Writes to one band (a sequential zone) enter the ring one at a time, in submission
// order, so the device's submitted write pointer sees them in order. Zone operations, and requests whose
// buffer, offset or length the descriptor cannot take, run synchronously on a helper thread. As with
// every backend, completions run on the submitting thread's reap, and a fault that is not a device error is
// recorded as the engine's cut and abandons this queue. Abandoning waits until the kernel has finished
// every request it was given: their buffers stay in use until then.
//
// Without the xmake option `uring`, make_uring_queue returns null and the engine falls back.
#include <tau/shora/device/member_timing.hpp>
#include "queues.hpp"

#if defined(TAU_SHORA_URING)
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <new>
#include <thread>

#include <liburing.h>
#include <sys/eventfd.h>
#include <unistd.h>
#endif

namespace tau::shora::io
{
#if defined(TAU_SHORA_URING)
namespace
{
constexpr std::uint64_t wake_tag = UINT64_MAX; // user_data of the eventfd read
constexpr std::uint32_t no_band = direct_access::no_band;

class uring_queue final : public hosted_queue
{
public:
    uring_queue(
        engine::shared_state& state,
        std::shared_ptr<storage_device> device,
        zoned_device* zoned,
        direct_access& direct,
        std::uint32_t depth
    )
        : state_(state)
        , device_(std::move(device))
        , zoned_(zoned)
        , direct_(direct)
        , slots_(depth)
    {
        if (auto* source = dynamic_cast<member_io_source*>(device_.get()))
        {
            timing_ = {&source->io_timing(), zoned_ == nullptr};
        }
        free_.reserve(depth);
        for (std::uint32_t i = depth; i-- > 0;)
        {
            free_.push_back(i);
        }
        bands_.reserve(depth + 1);
    }

    uring_queue(const uring_queue&) = delete;
    uring_queue& operator=(const uring_queue&) = delete;
    uring_queue(uring_queue&&) = delete;
    uring_queue& operator=(uring_queue&&) = delete;

    ~uring_queue() override
    {
        stop();
        if (wake_fd_ >= 0)
        {
            ::close(wake_fd_);
        }
    }

    // Starts the issuer, which sets up the ring itself (IORING_SETUP_SINGLE_ISSUER), and the helper;
    // false when the ring cannot be set up.
    bool start()
    {
        wake_fd_ = ::eventfd(0, EFD_CLOEXEC);
        if (wake_fd_ < 0)
        {
            return false;
        }
        issuer_ = std::thread([this] { issue(); });
        bool ready = false;
        {
            std::unique_lock lock(mutex_);
            setup_.wait(lock, [&] { return setup_done_; });
            ready = ring_ready_;
        }
        if (!ready)
        {
            issuer_.join();
            return false;
        }
        helper_ = std::thread([this] { help(); });
        return true;
    }

    void submit(request& r) noexcept override
    {
        if (state_.cut_pending())
        {
            return; // abandoned until the cut is taken
        }
        bool signal = false;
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
            signal = !signaled_;
            signaled_ = true;
        }
        if (signal)
        {
            wake();
        }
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
        idle_.wait(lock, [&] { return active_ == 0 && !helper_busy_; });
    }

    void stop() noexcept override
    {
        {
            const std::scoped_lock lock(mutex_);
            stopped_ = true;
            drop();
        }
        helper_wake_.notify_all();
        if (wake_fd_ >= 0)
        {
            wake();
        }
        for (auto* thread : {&issuer_, &helper_})
        {
            if (thread->joinable() && thread->get_id() != std::this_thread::get_id())
            {
                thread->join();
            }
        }
    }

    std::uint32_t depth() const noexcept override
    {
        return static_cast<std::uint32_t>(slots_.size());
    }

    const void* flush_domain() const noexcept override
    {
        return device_flush_domain(*device_);
    }

private:
    // A request the issuer took for the ring, from schedule() until finish().
    struct slot
    {
        request* r = nullptr;
        std::uint32_t band = no_band;
        std::uint64_t generation = 0;
        std::uint64_t position = 0; // file offset from begin_*
        std::uint64_t token = 0;    // from begin_flush
        std::chrono::steady_clock::time_point start{};
        member_io_timer timer{};
        bool begun = false; // the device accepted it; end_* follows
    };

    enum class path : std::uint8_t
    {
        ring,
        helper,
        wait // a write whose band has a write in progress
    };

    void wake() const noexcept
    {
        const std::uint64_t one = 1;
        [[maybe_unused]] const auto written = ::write(wake_fd_, &one, sizeof one);
    }

    // Forgets every request not in the kernel or on the helper; those finish but are not delivered.
    // `mutex_` is held.
    void drop() noexcept
    {
        inbox_ = {};
        deferred_ = {};
        helper_list_ = {};
        boxes_.clear();
        ++generation_;
        bands_.clear();
        for (const auto& s : slots_)
        {
            if (s.r != nullptr && s.band != no_band)
            {
                bands_.push_back(s.band);
            }
        }
        if (helper_busy_ && helper_band_ != no_band)
        {
            bands_.push_back(helper_band_);
        }
        completed_.notify_all();
    }

    bool direct(const request& r) const
    {
        if (r.op == opcode::flush)
        {
            return true;
        }
        if ((r.op != opcode::read && r.op != opcode::write) || r.data.size() > UINT32_MAX)
        {
            return false; // the helper runs zone operations and reports oversized transfers
        }
        const auto address = reinterpret_cast<std::uintptr_t>(r.data.data());
        return (address | r.offset | r.data.size()) % direct_.alignment() == 0;
    }

    // A write takes the band the device names. On a zoned device a zone operation takes its zone's band,
    // so it waits for that band's writes in progress and holds back later ones (RFC 0023 7.1).
    std::uint32_t band_of(const request& r) const
    {
        if (r.op == opcode::write)
        {
            return direct_.write_band(r.offset);
        }
        const bool zone_operation = r.op != opcode::read && r.op != opcode::flush;
        return zone_operation && zoned_ != nullptr && r.offset < no_band ? static_cast<std::uint32_t>(r.offset)
                                                                         : no_band;
    }

    // `mutex_` is held.
    path classify(const request& r) const
    {
        const auto band = band_of(r);
        if (band != no_band && std::ranges::find(bands_, band) != bands_.end())
        {
            return path::wait;
        }
        return direct(r) ? path::ring : path::helper;
    }

    // `mutex_` is held; a path::ring request needs a free slot.
    void start(request& r, path to, std::vector<std::uint32_t>& ready)
    {
        if (to == path::wait)
        {
            deferred_.push(r);
            return;
        }
        const auto band = band_of(r);
        if (band != no_band)
        {
            bands_.push_back(band);
        }
        if (r.op == opcode::write)
        {
            state_.count_write(to == path::ring, r.fua);
        }
        if (to == path::helper)
        {
            helper_list_.push(r);
            helper_wake_.notify_one();
            return;
        }
        const auto index = free_.back();
        free_.pop_back();
        slots_[index] = {.r = &r, .band = band, .generation = generation_};
        ++active_;
        ready.push_back(index);
    }

    // Starts what it can of the deferred writes, then of the inbox, in order. The first request that
    // needs a slot when none is free ends the pass, so writes to one band never overtake each other.
    // `mutex_` is held.
    void schedule(std::vector<std::uint32_t>& ready)
    {
        bool blocked = false;
        auto deferred = std::exchange(deferred_, {});
        while (request* r = deferred.pop())
        {
            const auto to = classify(*r);
            blocked = blocked || (to == path::ring && free_.empty());
            if (blocked)
            {
                deferred_.push(*r);
                continue;
            }
            start(*r, to, ready);
        }
        while (!blocked && !inbox_.empty())
        {
            const auto to = classify(*inbox_.head);
            if (to == path::ring && free_.empty())
            {
                break;
            }
            start(*inbox_.pop(), to, ready);
        }
    }

    // `mutex_` is held.
    void release_band(std::uint32_t band)
    {
        if (band == no_band)
        {
            return;
        }
        auto it = std::ranges::find(bands_, band);
        if (it != bands_.end())
        {
            *it = bands_.back();
            bands_.pop_back();
        }
    }

    // Ends the request in slot `index`: reports the outcome to the device, frees the slot and its band
    // and delivers the completion unless the request was abandoned meanwhile. Issuer thread.
    void finish(std::uint32_t index, status result, std::uint32_t transferred) noexcept
    {
        auto& s = slots_[index];
        request& r = *s.r;
        if (s.begun && r.op == opcode::write)
        {
            direct_.end_write(r.offset, static_cast<bool>(result));
        }
        else if (s.begun && r.op == opcode::flush)
        {
            direct_.end_flush(s.token, static_cast<bool>(result));
        }
        const std::scoped_lock lock(mutex_);
        release_band(s.band);
        if (s.generation == generation_)
        {
            r.result = result;
            r.transferred = transferred;
            boxes_.completed(r);
            completed_.notify_all();
        }
        s = {};
        free_.push_back(index);
        if (--active_ == 0 && !helper_busy_)
        {
            idle_.notify_all();
        }
    }

    // Has the device accept the request in slot `index` and queues its SQE; false when it finished
    // without one. Issuer thread.
    bool prepare(io_uring& ring, std::uint32_t index) noexcept
    {
        auto& s = slots_[index];
        const request& r = *s.r;
        bool abandoned = false;
        {
            const std::scoped_lock lock(mutex_);
            abandoned = s.generation != generation_;
        }
        if (abandoned)
        {
            finish(index, fail(errc::io, failure_message(r)), 0); // never reaches the device
            return false;
        }
        if (r.timing)
        {
            r.timing->started = request_timing::clock::now();
        }
        const auto length = static_cast<unsigned>(r.data.size());
        try
        {
            switch (r.op)
            {
                case opcode::read:
                    s.position = direct_.begin_read(r.offset, length);
                    break;
                case opcode::write:
                    s.position = direct_.begin_write(r.offset, length);
                    s.begun = true;
                    break;
                default:
                    s.token = direct_.begin_flush();
                    s.begun = true;
                    break;
            }
        }
        catch (const error& e)
        {
            finish(index, fail(e.code, failure_message(r)), 0);
            return false;
        }
        catch (...)
        {
            state_.record(std::current_exception());
            {
                const std::scoped_lock lock(mutex_);
                drop(); // the cut abandons this queue's requests
            }
            finish(index, fail(errc::io, failure_message(r)), 0);
            return false;
        }
        io_uring_sqe* sqe = next_sqe(ring);
        if (sqe == nullptr)
        {
            // Not submitted; the device still learns it failed (a Linux member then invalidates the band).
            finish(index, fail(errc::io, failure_message(r)), 0);
            return false;
        }
        const int fd = direct_.descriptor();
        switch (r.op)
        {
            case opcode::read:
                io_uring_prep_read(sqe, fd, r.data.data(), length, s.position);
                break;
            case opcode::write:
                io_uring_prep_write(sqe, fd, r.data.data(), length, s.position);
                sqe->rw_flags = r.fua ? RWF_DSYNC : 0;
                break;
            default:
                io_uring_prep_fsync(sqe, fd, IORING_FSYNC_DATASYNC);
                break;
        }
        io_uring_sqe_set_data64(sqe, index);
        s.timer = member_io_timer(timing_.timing);
        if (state_.observer)
        {
            s.start = std::chrono::steady_clock::now();
        }
        return true;
    }

    // A completion from the ring. A short transfer fails and is never retried. Issuer thread.
    void complete(std::uint32_t index, int result) noexcept
    {
        const request& r = *slots_[index].r;
        if (r.timing)
        {
            r.timing->finished = request_timing::clock::now();
        }
        // Synchronous helpers instrument their adapter directly. Only
        // a prepared descriptor request with a CQE reaches this path.
        const auto op = r.op == opcode::read    ? timing_.read()
                        : r.op == opcode::write ? timing_.write(r.fua)
                                                : member_io_op::flush;
        slots_[index].timer.finish(op, r.op == opcode::flush ? 0 : r.data.size(), result);
        if (state_.observer)
        {
            const auto elapsed = std::chrono::steady_clock::now() - slots_[index].start;
            state_.observer
                ->sample(*device_, r.op, std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
        }
        if (result < 0)
        {
            finish(index, fail(errc::io, failure_message(r)), 0);
            return;
        }
        const auto transferred = static_cast<std::uint32_t>(result);
        if (r.op != opcode::flush && transferred != r.data.size())
        {
            finish(
                index,
                fail(errc::io, r.op == opcode::read ? "short member read" : "short member write"),
                transferred
            );
            return;
        }
        finish(index, {}, r.op == opcode::flush ? 0 : transferred);
    }

    // A free SQE; null only if submitting the queued ones does not free one (at most depth + 1 are
    // queued between submissions, so it should not happen).
    static io_uring_sqe* next_sqe(io_uring& ring) noexcept
    {
        io_uring_sqe* sqe = io_uring_get_sqe(&ring);
        if (sqe == nullptr)
        {
            io_uring_submit(&ring);
            sqe = io_uring_get_sqe(&ring);
        }
        return sqe;
    }

    // Puts the wake read in the ring; the issuer retries while it is not.
    void arm(io_uring& ring) noexcept
    {
        io_uring_sqe* sqe = next_sqe(ring);
        if (sqe == nullptr)
        {
            return;
        }
        io_uring_prep_read(sqe, wake_fd_, &wake_value_, sizeof wake_value_, 0);
        io_uring_sqe_set_data64(sqe, wake_tag);
        armed_ = true;
    }

    // io_uring_enter failed for a reason other than an interruption: a fault of this backend. It is
    // recorded once as the engine's cut, which abandons this queue's requests. The issuer keeps trying,
    // because requests already in the kernel must be reaped before anything is torn down.
    void enter_failed() noexcept
    {
        if (enter_failed_)
        {
            return;
        }
        enter_failed_ = true;
        try
        {
            state_.record(std::make_exception_ptr(error(errc::io, "io_uring_enter failed")));
        }
        catch (...)
        {
            state_.record(std::current_exception());
        }
        const std::scoped_lock lock(mutex_);
        drop();
    }

    static bool setup(io_uring& ring, unsigned entries) noexcept
    {
        // DEFER_TASKRUN (6.1) and SINGLE_ISSUER (6.0) suit one issuer; older kernels refuse them.
        for (const unsigned flags :
             {IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN, unsigned{IORING_SETUP_SINGLE_ISSUER}, 0U})
        {
            io_uring_params params{};
            params.flags = flags;
            if (io_uring_queue_init_params(entries, &ring, &params) == 0)
            {
                return true;
            }
        }
        return false;
    }

    // The issuer thread: the only one to touch the ring.
    void issue() noexcept
    {
        io_uring ring{};
        const bool ready = setup(ring, static_cast<unsigned>(slots_.size()) + 1);
        {
            const std::scoped_lock lock(mutex_);
            setup_done_ = true;
            ring_ready_ = ready;
        }
        setup_.notify_all();
        if (!ready)
        {
            return;
        }
        arm(ring);
        std::vector<std::uint32_t> ready_slots;
        ready_slots.reserve(slots_.size());
        for (;;)
        {
            bool stopping = false;
            bool idle = false;
            {
                const std::scoped_lock lock(mutex_);
                if (stopped_ && !armed_ && active_ == 0)
                {
                    break;
                }
                stopping = stopped_;
                if (!stopping)
                {
                    schedule(ready_slots);
                }
                idle = active_ == 0;
            }
            if (!stopping && !armed_)
            {
                arm(ring);
            }
            // A request that finished without reaching the ring freed its band: schedule again before
            // waiting, or a write deferred behind it would wait for an unrelated completion.
            bool rescan = false;
            for (const auto index : ready_slots)
            {
                rescan = !prepare(ring, index) || rescan;
            }
            ready_slots.clear();
            // Otherwise something is in the ring to wait for: the wake read, or requests in the kernel.
            const bool wait = !rescan && (armed_ || !idle);
            const int entered = io_uring_submit_and_wait(&ring, wait ? 1 : 0);
            if (entered < 0 && entered != -EINTR && entered != -EAGAIN && entered != -EBUSY)
            {
                enter_failed();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            else if (!wait && !rescan)
            {
                std::this_thread::yield(); // the wake read could not be armed; retry
            }
            io_uring_cqe* cqe = nullptr;
            while (io_uring_peek_cqe(&ring, &cqe) == 0)
            {
                const auto tag = cqe->user_data;
                const auto result = cqe->res;
                io_uring_cqe_seen(&ring, cqe);
                if (tag != wake_tag)
                {
                    complete(static_cast<std::uint32_t>(tag), result);
                    continue;
                }
                armed_ = false;
                {
                    const std::scoped_lock lock(mutex_);
                    signaled_ = false;
                }
            }
        }
        io_uring_queue_exit(&ring);
    }

    // The helper thread: zone operations and requests the descriptor cannot take, synchronously.
    void help() noexcept
    {
        std::unique_lock lock(mutex_);
        for (;;)
        {
            helper_wake_.wait(lock, [&] { return stopped_ || !helper_list_.empty(); });
            if (stopped_)
            {
                return;
            }
            request& r = *helper_list_.pop();
            const auto generation = generation_;
            helper_busy_ = true;
            helper_band_ = band_of(r);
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
            helper_busy_ = false;
            release_band(helper_band_);
            if (cut)
            {
                drop(); // the cut abandons this queue's requests
            }
            else if (generation == generation_)
            {
                boxes_.completed(r);
                completed_.notify_all();
            }
            if (active_ == 0)
            {
                idle_.notify_all();
            }
            if (!deferred_.empty() && !signaled_)
            {
                signaled_ = true; // a deferred write may start now that its band is free
                wake();
            }
        }
    }

    engine::shared_state& state_;
    std::shared_ptr<storage_device> device_;
    zoned_device* zoned_;
    direct_access& direct_;
    member_io_view timing_;
    int wake_fd_ = -1;
    std::uint64_t wake_value_ = 0; // the armed eventfd read's buffer
    bool armed_ = false;           // issuer only: the wake read is in the ring
    bool enter_failed_ = false;    // issuer only

    std::mutex mutex_; // guards everything below
    std::condition_variable setup_;
    std::condition_variable completed_;
    std::condition_variable idle_;
    std::condition_variable helper_wake_;
    bool setup_done_ = false;
    bool ring_ready_ = false;
    bool stopped_ = false;
    bool signaled_ = false; // an eventfd write the issuer has not consumed
    request_list inbox_;    // submitted, not yet scheduled
    request_list deferred_; // writes waiting for their band
    request_list helper_list_;
    mailboxes boxes_;              // completed requests by submitter, and what each has in flight
    std::uint64_t generation_ = 0; // advanced by every drop
    std::vector<slot> slots_;
    std::vector<std::uint32_t> free_;  // free slot indices
    std::vector<std::uint32_t> bands_; // bands with a write in the ring or on the helper
    std::size_t active_ = 0;           // slots in use
    bool helper_busy_ = false;
    std::uint32_t helper_band_ = no_band;
    std::thread issuer_; // started by start(), once everything above is initialized
    std::thread helper_;
};
} // namespace

bool uring_available()
{
    static const bool available = []
    {
        io_uring ring{};
        if (io_uring_queue_init(2, &ring, 0) != 0)
        {
            return false;
        }
        io_uring_queue_exit(&ring);
        return true;
    }();
    return available;
}

std::unique_ptr<hosted_queue> make_uring_queue(
    engine::shared_state& state,
    const std::shared_ptr<storage_device>& device,
    zoned_device* zoned,
    std::uint32_t depth
)
{
    auto* direct = dynamic_cast<direct_access*>(device.get());
    if (direct == nullptr || !uring_available())
    {
        return nullptr;
    }
    auto q = std::make_unique<uring_queue>(state, device, zoned, *direct, depth);
    if (!q->start())
    {
        return nullptr;
    }
    return q;
}
#else
bool uring_available()
{
    return false;
}

std::unique_ptr<hosted_queue> make_uring_queue(
    engine::shared_state& /*state*/,
    const std::shared_ptr<storage_device>& /*device*/,
    zoned_device* /*zoned*/,
    std::uint32_t /*depth*/
)
{
    return nullptr;
}
#endif
} // namespace tau::shora::io
