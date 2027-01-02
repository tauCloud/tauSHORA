#define FUSE_USE_VERSION 312 // NOLINT(readability-identifier-naming) Required by libfuse.
#include "log_loop.hpp"

#include "receive_gap.hpp"

#include <array>
#include <cerrno>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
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

// One thread receives a burst. It can pass the turn from inside a
// callback, retaining its own buffer and req. The last worker to finish
// slow work is the next spare. The idle stack and turn transfers use
// mutex_. Only the receiver accesses the packet queue between transfers.
class receivers
{
    struct worker
    {
        receivers& pool;
        std::condition_variable turn;
        bool active = false;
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
        fuse_session_process_buf(session_, &buf);
        if (op == FUSE_INIT)
        {
            // INIT can change libfuse's receive buffer size.
            current->reset();
        }
    }

    int receive(worker& self)
    {
        receive_gap gaps;
        bool small = false;
        pass_receiver = pass;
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
            const int n = fuse_session_receive_buf(session_, &self.buffer);
            if (n > 0)
            {
                const auto& buf = self.buffer;
                const auto* in = static_cast<const fuse_in_header*>(buf.mem);
                const auto op = (buf.flags & FUSE_BUF_IS_FD) ? 0 : in->opcode;
                small = (op == FUSE_WRITE && buf.size == sizeof(fuse_in_header) + sizeof(fuse_write_in) + 4096)
                        || (op == FUSE_READ && buf.size == sizeof(fuse_in_header) + sizeof(fuse_read_in)
                            && reinterpret_cast<const fuse_read_in*>(in + 1)->size == 4096);
                if (!small)
                {
                    gaps = {};
                }
                dispatch(self.buffer);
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
            lock.unlock();
            const int error = receive(self);
            pass_receiver = nullptr;
            lock.lock();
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

    int loop(unsigned workers)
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
        std::vector<std::jthread> spares;
        try
        {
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

int log_loop(fuse_session* session, unsigned workers)
{
    receivers pool(session);
    return pool.loop(workers);
}
} // namespace tau::shora::cli
