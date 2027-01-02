#define FUSE_USE_VERSION 312 // NOLINT(readability-identifier-naming) Required by libfuse.
#include "log_loop.hpp"

#include <tau/shora/meta/write_log.hpp>
#include "receive_gap.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <linux/fuse.h>
#include <poll.h>
#include <sys/stat.h>

#include <fuse_lowlevel.h>

namespace tau::shora::cli
{
namespace
{
constexpr fuse_buf empty_buffer{}; // NOLINT(bugprone-invalid-enum-default-initialization) Zero denotes memory.

// During a burst the guard owner consumes the queue. The second
// receiver never enters libfuse dispatch or waits for the guard.
// Publish one whole packet at a time and stop at the first successor
// so that only the owner ever looks past a barrier.
class write_queue
{
    struct entry
    {
        fuse_buf buffer = empty_buffer;
        std::optional<write_log::prepared_page> image;
        int result = 0;

        entry() = default;
        entry(const entry&) = delete;
        entry& operator=(const entry&) = delete;
        entry(entry&&) = delete;
        entry& operator=(entry&&) = delete;

        ~entry()
        {
            std::free(buffer.mem);
        }
    };
    enum class phase
    {
        idle,
        requested,
        reading,
        stop
    };
    fuse_session* session_;
    std::array<entry, 16> slots_;
    alignas(64) std::atomic<unsigned> head_{0};
    alignas(64) std::atomic<unsigned> tail_{0};
    std::atomic<phase> state_{phase::idle};
    std::jthread helper_;

    void produce()
    {
        auto tail = tail_.load(std::memory_order_relaxed);
        while (tail - head_.load(std::memory_order_acquire) < slots_.size())
        {
            auto& slot = slots_[tail % slots_.size()];
            slot.result = fuse_session_receive_buf(session_, &slot.buffer);
            if (slot.result == -EAGAIN || slot.result == -EINTR)
            {
                return;
            }
            // A terminal error or EOF follows all earlier packets.
            if (slot.result > 0 && eligible(slot.buffer))
            {
                const auto* in = static_cast<const fuse_in_header*>(slot.buffer.mem);
                const auto* write = reinterpret_cast<const fuse_write_in*>(in + 1);
                const auto* data = reinterpret_cast<const std::uint8_t*>(write + 1);
                try
                {
                    slot.image.emplace(std::span(data, 4096), in->nodeid, write->offset);
                }
                catch (const std::exception&)
                {
                    // Deliver the original packet. The ordinary callback
                    // retries preparation and owns all error replies.
                    slot.image.reset();
                }
            }
            const bool last = !slot.image;
            tail_.store(++tail, std::memory_order_release);
            if (last)
            {
                return;
            }
        }
    }

    void run()
    {
        for (;;)
        {
            state_.wait(phase::idle);
            auto request = phase::requested;
            if (state_.compare_exchange_strong(request, phase::reading))
            {
                produce();
                if (state_.exchange(phase::idle) == phase::stop)
                {
                    return;
                }
            }
            else if (request == phase::stop)
            {
                return;
            }
        }
    }

public:
    explicit write_queue(fuse_session* session)
        : session_(session)
        , helper_([this] { run(); })
    {
    }

    ~write_queue()
    {
        state_.store(phase::stop);
        state_.notify_one();
    }

    static bool eligible(const fuse_buf& buf)
    {
        if ((buf.flags & FUSE_BUF_IS_FD) || buf.size != sizeof(fuse_in_header) + sizeof(fuse_write_in) + 4096)
        {
            return false;
        }
        const auto* in = static_cast<const fuse_in_header*>(buf.mem);
        const auto* body = reinterpret_cast<const fuse_write_in*>(in + 1);
        return in->opcode == FUSE_WRITE && in->len == buf.size && body->size == 4096 && !(body->offset % 4096)
               && !(body->fh >> 63) && !(body->write_flags & FUSE_WRITE_CACHE) && (body->flags & O_DIRECT)
               && !(body->flags & (O_APPEND | O_SYNC | O_DSYNC));
    }

    void start()
    {
        state_.store(phase::requested);
        state_.notify_one();
    }

    bool ready() const
    {
        return head_.load(std::memory_order_relaxed) != tail_.load(std::memory_order_acquire);
    }

    int result() const
    {
        return slots_[head_.load(std::memory_order_relaxed) % slots_.size()].result;
    }

    bool prepared() const
    {
        return ready() && slots_[head_.load(std::memory_order_relaxed) % slots_.size()].image.has_value();
    }

    // Called without the request guard. Reclaim an unstarted receive
    // turn immediately. An active reader uses only nonblocking reads.
    bool pending()
    {
        for (;;)
        {
            auto phase_now = state_.load();
            if (ready())
            {
                return true;
            }
            if (phase_now == phase::idle
                || (phase_now == phase::requested && state_.compare_exchange_strong(phase_now, phase::idle)))
            {
                return false;
            }
            std::this_thread::yield();
        }
    }

    const write_log::prepared_page* pop(fuse_buf& buffer, std::optional<write_log::prepared_page>& image)
    {
        auto head = head_.load(std::memory_order_relaxed);
        auto& slot = slots_[head % slots_.size()];
        std::swap(buffer, slot.buffer);
        const write_log::prepared_page* result = nullptr;
        if (slot.image)
        {
            result = &image.emplace(*slot.image);
            slot.image.reset();
        }
        head_.store(head + 1, std::memory_order_release);
        return result;
    }
};

// One thread owns dispatch. It can pass the turn from inside a
// callback, retaining its own buffer and req. The last worker to finish
// slow work is the next spare. The idle stack and turn transfers use
// mutex_. Only the receiver accesses the packet queue between transfers.
class receivers
{
    struct worker
    {
        receivers& pool;
        std::condition_variable turn;
        bool active = false, reading = false;
        fuse_buf buffer = empty_buffer;

        explicit worker(receivers& owner)
            : pool(owner)
        {
        }

        worker(const worker&) = delete;
        worker& operator=(const worker&) = delete;
        worker(worker&&) = delete;
        worker& operator=(worker&&) = delete;

        void reset()
        {
            // Public fuse_session_receive_buf uses malloc.
            std::free(buffer.mem);
            buffer = empty_buffer;
        }

        ~worker()
        {
            reset();
        }
    };

    static inline thread_local worker* current = nullptr;
    fuse_session* session_;
    const int fd_;
    std::mutex mutex_;
    std::vector<worker*> idle_;
    bool vacant_ = false, stopped_ = false;
    int result_ = 0;
    std::unique_ptr<write_queue> queue_;

    struct deferred_read
    {
        std::vector<unsigned char> bytes;
        bool point;
    };

    std::deque<deferred_read> deferred_;
    unsigned readers_ = 0, limit_ = 0, at_receive_ = 0;

    // Only the receiver touches these. Save complete FSYNC packets before
    // libfuse creates a request. Let already readable small writes join the
    // cut. Bound the lookahead even with a permanently readable queue.
    struct barrier
    {
        fuse_in_header header;
        fuse_fsync_in body;
    };

    std::array<barrier, 32> pending_{};
    unsigned first_ = 0, count_ = 0, budget_ = 0;
    fuse_buf following_ = empty_buffer;

    static void pass()
    {
        auto& self = *current;
        auto& pool = self.pool;
        pass_receiver = nullptr;
        std::scoped_lock lock(pool.mutex_);
        self.active = false;
        if (self.reading)
        {
            ++pool.readers_;
        }
        if (pool.idle_.empty())
        {
            // The first finisher takes the turn, even if all workers
            // were inside callbacks when this one needed to block.
            pool.vacant_ = true;
            return;
        }
        auto* next = pool.idle_.back();
        pool.idle_.pop_back();
        next->active = true;
        next->turn.notify_one();
    }

    static bool quiet()
    {
        const auto& pool = current->pool;
        return !pool.count_ && !pool.following_.mem && !(pool.queue_ && pool.queue_->ready()) && pool.ready(0) == 0;
    }

    void sync_one()
    {
        // Only this packet belongs to the callback. Publish the remaining
        // queue before it can wait and hand reception to another worker.
        auto request = pending_[first_++];
        if (first_ == count_)
        {
            first_ = count_ = 0;
        }
        fuse_buf packet = empty_buffer;
        packet.mem = &request;
        packet.size = sizeof(request);
        fuse_session_process_buf(session_, &packet);
    }

    int ready(int timeout) const
    {
        pollfd pfd{fd_, POLLIN, 0};
        return ::poll(&pfd, 1, timeout);
    }

    void wait_for_packet(receive_gap& gaps, bool small) const
    {
        using clock = std::chrono::steady_clock;
        const auto start = clock::now();
        const auto until = start + gaps.budget();
        // Only the owner of reception gets here. No guard or pool lock.
        while (small && clock::now() < until)
        {
            if (ready(0) != 0)
            {
                gaps.observe(clock::now() - start);
                return;
            }
        }
        // A signal can land on any thread. Recheck exit even when idle.
        while (!fuse_session_exited(session_) && ready(250) == 0)
        {
        }
        if (small)
        {
            gaps.observe(clock::now() - start);
        }
    }

    // Leave a receiver for writes, sync and FORGET. At saturation copy
    // the packet before libfuse creates a request. A finishing reader
    // takes the next packet even if reception is asleep or has ended.
    void read_packet(fuse_buf& buf, bool point)
    {
        // Only the receiver can increase the count, and only on handoff.
        // A resident image needs no pool lock.
        const auto cap = !point && limit_ > 1 ? limit_ - 1 : limit_;
        if (at_receive_ >= cap)
        {
            const std::scoped_lock lock(mutex_);
            at_receive_ = readers_;
            if (at_receive_ >= cap)
            {
                const auto* data = static_cast<const unsigned char*>(buf.mem);
                deferred_.push_back({{data, data + buf.size}, point});
                return;
            }
        }
        current->reading = true;
        fuse_session_process_buf(session_, &buf);
        current->reading = !current->active;
    }

    void finish_read(std::unique_lock<std::mutex>& lock)
    {
        // The last point slot may pass directly to another point.
        while (!deferred_.empty() && (readers_ < limit_ || limit_ == 1 || deferred_.front().point))
        {
            auto saved = std::move(deferred_.front().bytes);
            deferred_.pop_front();
            lock.unlock();
            fuse_buf packet = empty_buffer;
            packet.mem = saved.data();
            packet.size = saved.size();
            fuse_session_process_buf(session_, &packet);
            lock.lock();
        }
        --readers_;
        current->reading = false;
    }

    void dispatch(fuse_buf& buf)
    {
        const auto* in = static_cast<const fuse_in_header*>(buf.mem);
        const auto op = (buf.flags & FUSE_BUF_IS_FD) ? 0 : in->opcode;
        if (op == FUSE_FSYNC && buf.size == sizeof(barrier))
        {
            if (!count_)
            {
                if (ready(0) != 1)
                {
                    fuse_session_process_buf(session_, &buf);
                    return;
                }
                budget_ = pending_.size();
            }
            std::memcpy(&pending_[count_++], buf.mem, sizeof(barrier));
            return;
        }
        if (count_ && (op != FUSE_WRITE || buf.size > sizeof(fuse_in_header) + sizeof(fuse_write_in) + 4096))
        {
            budget_ = 0;
            // A read or metadata observation needs no barrier result.
            // Service it even if the entire pool would wait on that cut.
            // Keep an ordered successor with the receive turn, never on
            // a sleeping callback's stack. This loop uses memory buffers.
            if (op != FUSE_READ && op != FUSE_GETATTR && op != FUSE_LOOKUP && op != FUSE_STATFS
                && !(buf.flags & FUSE_BUF_IS_FD))
            {
                std::swap(buf, following_);
                return;
            }
        }
        if (op == FUSE_READ && buf.size == sizeof(fuse_in_header) + sizeof(fuse_read_in))
        {
            read_packet(buf, reinterpret_cast<const fuse_read_in*>(in + 1)->size == 4096);
            return;
        }
        if (op == FUSE_WRITE && buf.size >= sizeof(fuse_in_header) + sizeof(fuse_write_in))
        {
            const auto* write = reinterpret_cast<const fuse_write_in*>(in + 1);
            if (write->offset % 4096 || write->size % 4096 || (write->flags & O_APPEND))
            {
                read_packet(buf, false);
                return;
            }
        }
        fuse_session_process_buf(session_, &buf);
        if (op == FUSE_INIT)
        {
            // INIT can change libfuse's receive buffer size.
            current->reset();
        }
    }

    // Keep one receive turn and at most one guard through a bounded
    // batch. Never poll, wait for preparation or send a success reply
    // with the guard held. A callback can still yield the turn.
    void combine(worker& self, const write_log::prepared_page* first)
    {
        write_batch batch;
        batch.image = first;
        std::array<fuse_req_t, 16> replies{};
        unsigned count = 0;
        std::optional<write_log::prepared_page> next;
        for (;;)
        {
            combining = &batch;
            fuse_session_process_buf(session_, &self.buffer);
            combining = nullptr;
            if (!batch.reply)
            {
                break;
            }
            replies[count++] = std::exchange(batch.reply, nullptr);
            if (!self.active || count == replies.size() || !queue_->prepared())
            {
                break;
            }
            batch.image = queue_->pop(self.buffer, next);
        }
        if (batch.guard)
        {
            batch.guard.unlock();
        }
        for (auto* req : std::span(replies).first(count))
        {
            fuse_reply_write(req, 4096);
        }
    }

    int receive(worker& self)
    {
        receive_gap gaps;
        bool small = false;
        pass_receiver = pass;
        receiver_quiet = quiet;
        while (self.active && !fuse_session_exited(session_))
        {
            if (count_ && budget_)
            {
                --budget_;
            }
            if (count_ && (first_ || !budget_ || ready(0) != 1))
            {
                sync_one();
                continue;
            }
            if (following_.mem)
            {
                std::swap(self.buffer, following_);
                std::free(following_.mem);
                following_ = empty_buffer;
                dispatch(self.buffer);
                continue;
            }
            if (queue_ && queue_->pending())
            {
                if (const int result = queue_->result(); result <= 0)
                {
                    return result;
                }
                std::optional<write_log::prepared_page> image;
                if (const auto* first = queue_->pop(self.buffer, image))
                {
                    combine(self, first);
                }
                else
                {
                    dispatch(self.buffer);
                }
                small = false;
                gaps = {};
                continue;
            }
            const int n = fuse_session_receive_buf(session_, &self.buffer);
            if (n > 0)
            {
                const auto& buf = self.buffer;
                const auto* in = static_cast<const fuse_in_header*>(buf.mem);
                const auto op = (buf.flags & FUSE_BUF_IS_FD) ? 0 : in->opcode;
                small = (op == FUSE_WRITE && buf.size == sizeof(fuse_in_header) + sizeof(fuse_write_in) + 4096)
                        || (op == FUSE_READ && buf.size == sizeof(fuse_in_header) + sizeof(fuse_read_in)
                            && reinterpret_cast<const fuse_read_in*>(in + 1)->size == 4096)
                        || op == FUSE_FSYNC;
                if (!small)
                {
                    gaps = {};
                }
                if (queue_ && !count_ && write_queue::eligible(buf) && ready(0) == 1)
                {
                    queue_->start();
                    combine(self, nullptr);
                }
                else
                {
                    dispatch(self.buffer);
                }
            }
            else if (n == -EAGAIN)
            {
                if (count_)
                {
                    sync_one();
                }
                else
                {
                    wait_for_packet(gaps, small);
                }
            }
            else if (n != -EINTR)
            {
                if (!count_)
                {
                    return n;
                }
                budget_ = 0;
                sync_one();
            }
        }
        return 0;
    }

    void stop(int error)
    {
        stopped_ = true;
        result_ = error;
        for (auto* spare : idle_)
        {
            spare->turn.notify_one();
        }
    }

    void run(worker& self)
    {
        current = &self;
        std::unique_lock lock(mutex_);
        while (!stopped_)
        {
            if (!self.active && !vacant_)
            {
                idle_.push_back(&self);
                self.turn.wait(lock, [&] { return self.active || stopped_; });
                continue;
            }
            vacant_ = false;
            self.active = true;
            at_receive_ = readers_; // Upper bound for this receive turn.
            lock.unlock();
            const int error = receive(self);
            pass_receiver = nullptr;
            lock.lock();
            if (self.reading)
            {
                finish_read(lock);
            }
            if (self.active)
            {
                stop(error);
            }
        }
        current = nullptr;
    }

public:
    explicit receivers(fuse_session* session)
        : session_(session)
        , fd_(fuse_session_fd(session))
    {
    }

    int loop(unsigned workers, unsigned limit)
    {
        struct stat status{};
        if (::fstat(fd_, &status) < 0)
        {
            return -errno;
        }
        if (S_ISCHR(status.st_mode) || S_ISSOCK(status.st_mode))
        {
            const int flags = ::fcntl(fd_, F_GETFL);
            if (flags < 0 || ::fcntl(fd_, F_SETFL, flags | O_NONBLOCK) < 0)
            {
                return -errno;
            }
        }
        limit_ = workers - 1;
        std::vector<std::jthread> spares;
        try
        {
            if (limit == 2)
            {
                if (!S_ISCHR(status.st_mode) && !S_ISSOCK(status.st_mode))
                {
                    return -EINVAL;
                }
                queue_ = std::make_unique<write_queue>(session_);
            }
            idle_.reserve(workers);
            spares.reserve(workers - 1);
            for (unsigned i = 1; i < workers; ++i)
            {
                spares.emplace_back(
                    [this]
                    {
                        worker spare(*this);
                        run(spare);
                    }
                );
            }
        }
        catch (...)
        {
            std::scoped_lock lock(mutex_);
            stop(-EAGAIN);
            return result_;
        }
        worker first(*this);
        first.active = true;
        run(first);
        spares.clear();
        std::free(following_.mem);
        return result_;
    }
};
} // namespace

int log_loop(fuse_session* session, unsigned workers, unsigned limit)
{
    receivers pool(session);
    return pool.loop(workers, limit);
}
} // namespace tau::shora::cli
