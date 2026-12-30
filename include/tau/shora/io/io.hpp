#pragma once
// The asynchronous I/O interface (RFC 0023 7.1, S1-9): caller-owned intrusive requests, function-pointer
// completions and one queue per device. Part of the freestanding core (D11): no exceptions, no
// allocation, no RTTI. The hosted backends (inline, thread, simulated, and the optional io_uring backend
// of S1-10) and the synchronous batch helper are in io/engine.hpp.
//
// Semantics:
// - Requests on a queue are not ordered. A barrier means waiting for the completions it depends on, then
//   submitting `flush`.
// - A submitted request completes exactly once (its `done` runs), unless the backend abandons it: stop(),
//   or a fault of the backend itself (in hosted backends, a simulated power cut or any exception that is
//   not a device error). An abandoned request never completes and the backend never touches it again;
//   its owner learns about the fault from the backend's hosted state (io::engine::take_cut).
// - A completion is delivered to the thread that submitted the request: its `done` runs on that thread,
//   in a reap() it calls on the request's queue (S1-11). So any number of threads may submit to and reap
//   one queue at once, each reaping only its own requests; a reap never runs another thread's `done`.
// - A short or failed write is never retried; the owner decides what a failure poisons.
// - Writes to one sequential zone run one at a time, in submission order (zone_write_depth 1). On a zoned
//   device a zone operation joins its zone's order: it waits for the zone's writes in progress and later
//   writes wait for it, so the device's submitted write pointer is never stale (io_uring, S1-10).
#include <tau/shora/base/result.hpp>

#include <cstddef>
#include <cstdint>
#include <span>

namespace tau::shora::io
{
enum class opcode : std::uint8_t
{
    read,
    write,
    flush,
    zone_open,
    zone_close,
    zone_finish,
    zone_reset
};

struct request;
struct request_timing;
using completion = void (*)(request&) noexcept;

// Caller-owned; owned by the queue from submit() until `done` runs.
struct request
{
    opcode op = opcode::read;
    bool fua = false;                             // write only: durable when it completes
    std::uint64_t offset = 0;                     // device bytes; the zone index for zone operations
    std::span<std::uint8_t> data;                 // caller-owned until `done`; a write only reads it
    completion done = nullptr;                    // runs on the submitting thread, in its reap()
    void* context = nullptr;                      // for the caller
    status result{};                              // set before `done` runs
    std::uint32_t transferred = 0;                // bytes read or written
    request* link = nullptr;                      // queue-private
    const void* submitter = nullptr;              // queue-private: the thread whose reap delivers it
    request_timing* timing = nullptr;             // optional, owned by the submitter through completion
    std::span<const std::uint32_t> reset_bands{}; // dedicated reset queue only, caller-owned until done
};

// A FIFO of requests chained through `link`, for backends. Holds no storage of its own.
struct request_list
{
    request* head = nullptr;
    request* tail = nullptr;

    bool empty() const noexcept
    {
        return head == nullptr;
    }

    void push(request& r) noexcept
    {
        r.link = nullptr;
        if (tail != nullptr)
        {
            tail->link = &r;
        }
        else
        {
            head = &r;
        }
        tail = &r;
    }

    request* pop() noexcept
    {
        request* r = head;
        if (r != nullptr)
        {
            head = r->link;
            if (head == nullptr)
            {
                tail = nullptr;
            }
            r->link = nullptr;
        }
        return r;
    }
};

class queue
{
public:
    queue() = default;
    queue(const queue&) = delete;
    queue& operator=(const queue&) = delete;
    queue(queue&&) = delete;
    queue& operator=(queue&&) = delete;
    virtual ~queue() = default;

    // Thread-safe; never blocks and never fails for capacity. A failure is reported in the request.
    virtual void submit(request& r) noexcept = 0;
    // Runs the `done` of the calling thread's completed requests of this queue and returns how many ran.
    // With `wait` it first waits until one of them completes, unless the caller has none in flight here.
    virtual std::size_t reap(bool wait) noexcept = 0;
    // Abandons queued requests and stops the backend's threads; nothing completes after it returns.
    virtual void stop() noexcept = 0;
    // How many requests the backend has in progress at once (1 for inline, up to 8 for threaded reads; for simulated
    // ones the configured depth, the window of each submitter's oldest pending requests it reorders; the
    // ring size for io_uring); more may be submitted and wait their turn. Owners bound what they submit separately
    // (stripe_array: array_options::queue_depth, S1-12a).
    virtual std::uint32_t depth() const noexcept = 0;
    // Equal tokens identify queues whose `flush` drains the same volatile cache; never null.
    virtual const void* flush_domain() const noexcept = 0;
};
} // namespace tau::shora::io
