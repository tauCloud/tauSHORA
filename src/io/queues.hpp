#pragma once
// Backends private to the io module (RFC 0023 7.2); engine creates them.
#include <tau/shora/io/engine.hpp>

#include <algorithm>
#include <atomic>
#include <condition_variable>

namespace tau::shora::io
{
// The token flush_domain() reports for `device`: its own when it has one, else the device itself.
inline const void* device_flush_domain(const storage_device& device)
{
    const void* domain = device.flush_domain();
    return domain != nullptr ? domain : &device;
}

// The fixed message a failed request reports, by operation.
inline const char* failure_message(const request& r)
{
    switch (r.op)
    {
        case opcode::read:
            return "member read failed";
        case opcode::write:
            return r.fua ? "member FUA write failed" : "member write failed";
        case opcode::flush:
            return "member flush failed";
        default:
            return "member zone operation failed";
    }
}

// The calling thread's token. Completions are delivered to the thread that submitted them (7.1, S1-11).
inline const void* this_submitter() noexcept
{
    thread_local const char token = 0;
    return &token;
}

// Completed requests waiting for their submitters, and how many requests each submitter has in flight.
// The owning queue's mutex guards it. Bounded by the requests in flight and the submitting threads.
class mailboxes
{
public:
    // Records `r` as the calling thread's. False, with nothing recorded, when the bookkeeping cannot
    // allocate; the caller then treats it as a cut.
    bool submitted(request& r) noexcept
    {
        r.submitter = this_submitter();
        for (auto& [owner, count] : counts_)
        {
            if (owner == r.submitter)
            {
                ++count;
                return true;
            }
        }
        try
        {
            counts_.emplace_back(r.submitter, 1);
        }
        catch (...)
        {
            return false;
        }
        return true;
    }

    void completed(request& r) noexcept
    {
        done_.push(r);
    }

    // Takes the completed requests `submitter` owns, in completion order.
    request_list take(const void* submitter) noexcept
    {
        request_list mine;
        request_list others;
        std::size_t taken = 0;
        while (request* r = done_.pop())
        {
            if (r->submitter == submitter)
            {
                mine.push(*r);
                ++taken;
            }
            else
            {
                others.push(*r);
            }
        }
        done_ = others;
        if (taken > 0)
        {
            for (auto it = counts_.begin(); it != counts_.end(); ++it)
            {
                if (it->first == submitter)
                {
                    it->second -= taken;
                    if (it->second == 0)
                    {
                        *it = counts_.back();
                        counts_.pop_back();
                    }
                    break;
                }
            }
        }
        return mine;
    }

    // `submitter` has a completed request here, or nothing in flight.
    bool ready(const void* submitter) const noexcept
    {
        for (const request* r = done_.head; r != nullptr; r = r->link)
        {
            if (r->submitter == submitter)
            {
                return true;
            }
        }
        return std::none_of(counts_.begin(), counts_.end(), [&](const auto& c) { return c.first == submitter; });
    }

    // Forgets every request (abandonment).
    void clear() noexcept
    {
        done_ = {};
        counts_.clear();
    }

private:
    request_list done_;
    std::vector<std::pair<const void*, std::size_t>> counts_;
};

class hosted_queue : public queue
{
public:
    // Drops every queued and completed request and returns once no backend thread touches any of them;
    // the queue stays usable.
    virtual void abandon() noexcept = 0;
};

// What the queues of one engine share: the cut, and for the simulated backend the requests not yet
// executed, the seeded order and the trace.
struct engine::shared_state
{
    std::shared_ptr<ring_observer> observer;
    mutable std::mutex cut_mutex;
    std::exception_ptr cut; // the first exception a backend met that is not a device error

    // Keeps the first cut.
    void record(std::exception_ptr e) noexcept
    {
        const std::scoped_lock lock(cut_mutex);
        if (!cut)
        {
            cut = std::move(e);
        }
    }

    bool cut_pending() const noexcept
    {
        const std::scoped_lock lock(cut_mutex);
        return static_cast<bool>(cut);
    }

    // Writes an io_uring queue started, by the path they took (S1-12a).
    std::atomic<std::uint64_t> ring_writes{0}, helper_writes{0}, ring_fua{0}, helper_fua{0};

    void count_write(bool ring, bool fua) noexcept
    {
        ++(ring ? ring_writes : helper_writes);
        if (fua)
        {
            ++(ring ? ring_fua : helper_fua);
        }
    }

    // Guards everything below; inline and simulated queues execute under it.
    std::mutex mutex;
    std::uint64_t random = 0;
    std::uint32_t depth = 0;

    // Simulated: submitted and not executed, with a submission number for the band order.
    struct pending_request
    {
        hosted_queue* owner = nullptr;
        request* r = nullptr;
        std::uint64_t sequence = 0;
    };

    std::vector<pending_request> pending;
    std::uint64_t submissions = 0;
    std::condition_variable executed; // a pending request left `pending`
    std::vector<sim_event> trace;

    // splitmix64
    std::uint64_t next() noexcept
    {
        random += 0x9e3779b97f4a7c15ULL;
        auto z = random;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }
};

// One worker thread executing the device's requests in submission order.
std::unique_ptr<hosted_queue> make_thread_queue(
    engine::shared_state& state,
    std::shared_ptr<storage_device> device,
    zoned_device* zoned
);

// An io_uring queue keeping up to `depth` requests in its ring; null when the device has no descriptor
// access, io_uring is not built in, or the ring cannot be set up.
std::unique_ptr<hosted_queue> make_uring_queue(
    engine::shared_state& state,
    const std::shared_ptr<storage_device>& device,
    zoned_device* zoned,
    std::uint32_t depth
);
} // namespace tau::shora::io
