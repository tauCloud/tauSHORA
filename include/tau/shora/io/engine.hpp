#pragma once
// The hosted side of the io module (RFC 0023 7.2, S1-9, S1-10): the inline, thread and simulated backends
// of io::queue over the synchronous device API, the optional io_uring backend over descriptor access, the
// engine that gives each device of an array its queue, and the batch the journal barrier, its FUA writes
// and reclaim resets run through.
#include <tau/shora/device/zoned_device.hpp>
#include <tau/shora/io/io.hpp>

#include <chrono>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

namespace tau::shora::io
{
// Queue time ends at synchronous execution or SQE preparation. Service
// ends on return or CQE, excluding the submitter's delay before reap().
struct request_timing
{
    using clock = std::chrono::steady_clock;
    clock::time_point submitted, started, finished;
    flush_sample flush;
};

// Runs one request on `device` synchronously and returns its status. Zone operations need `zoned`
// (errc::unsupported otherwise). A device error (tau::shora::error) becomes the status, with its code and
// a fixed message naming the operation. Anything else, a simulated power cut (power_cut_event) above all,
// propagates: the backends record it as the engine's cut and abandon the request.
status execute(storage_device& device, zoned_device* zoned, request& r);

enum class backend : std::uint8_t
{
    // For devices that allow independent member I/O, an io_uring queue when the device has descriptor
    // access (direct_access: Linux members) and io_uring is built in and works, else a thread_queue;
    // inline for the other devices: the behaviour of the synchronous member phases this replaces.
    automatic,
    // Executes on submit; completions run on reap, on the caller's thread. Deterministic.
    inline_only,
    // Synchronous calls with up to eight readers on concurrent zoned devices.
    threads,
    // Executes nothing on submit. Each reap(true) on any queue of the engine executes and completes one
    // of the calling thread's requests on any of them, chosen in a seeded order, so a reap may complete
    // another queue's request; reap(false) completes nothing. Writes and zone operations of one zone of
    // a zoned device execute in submission order (7.1); everything else is reordered.
    simulated,
    // An io_uring queue for every device with descriptor access (regular files too), falling back as
    // automatic does when the device has none or io_uring is unavailable.
    uring
};

// True when the io_uring backend is built in (the xmake option `uring`) and the kernel lets this process
// set up a ring.
bool uring_available();

// One submission or completion of the simulated backend, in the order they happened.
struct sim_event
{
    bool completion = false;
    const storage_device* device = nullptr;
    opcode op = opcode::read;
    bool fua = false;
    std::uint64_t offset = 0;
};

class hosted_queue; // the backends' common base, private to the io module

// A sector-aligned I/O buffer (RFC 0023 7.3, S1-12a). io_uring submits only buffers aligned to the
// device's logical block size; any other buffer takes the helper thread (7.2). Its storage is aligned to
// `alignment` bytes and its capacity is a multiple of it. Move-only; the contents start unspecified.
class buffer
{
public:
    static constexpr std::size_t alignment = 4096;

    buffer() = default;
    explicit buffer(std::size_t bytes);

    std::span<std::uint8_t> span() noexcept
    {
        return {data_.get(), size_};
    }

    std::span<const std::uint8_t> span() const noexcept
    {
        return {data_.get(), size_};
    }

    std::size_t size() const noexcept
    {
        return size_;
    }

    std::size_t capacity() const noexcept
    {
        return capacity_;
    }

    // Within the capacity only.
    void resize(std::size_t bytes);

private:
    struct release
    {
        void operator()(std::uint8_t* bytes) const noexcept;
    };

    std::unique_ptr<std::uint8_t[], release> data_;
    std::size_t size_ = 0, capacity_ = 0;
};

// The buffer pools of 7.3: released buffers are kept for reuse, at most `limit` bytes of capacity, and
// the rest is freed. Thread-safe.
class buffer_pool
{
public:
    explicit buffer_pool(std::size_t limit)
        : limit_(limit)
    {
    }

    // A buffer of `bytes`, reused when a kept one is large enough.
    buffer acquire(std::size_t bytes);
    void release(buffer b) noexcept;

private:
    std::mutex mutex_;
    std::vector<buffer> kept_;
    std::size_t limit_, held_ = 0;
};

// Writes io_uring queues started, by path: the ring, or the synchronous helper thread for a request the
// descriptor cannot take (an unaligned buffer, offset or length).
struct uring_paths
{
    std::uint64_t ring_writes = 0, helper_writes = 0; // FUA writes included
    std::uint64_t ring_fua = 0, helper_fua = 0;
};

// Optional issuer-side measurement of SQE preparation to CQE consumption.
// Called concurrently by different queues. Never block or call into the engine.
struct ring_observer
{
    virtual ~ring_observer() = default;
    virtual void sample(const storage_device& device, opcode op, std::uint64_t nanoseconds) noexcept = 0;
};

// Queue creations after backend selection and fallback, including queues since released.
struct queue_counts
{
    std::uint64_t inline_queues = 0;
    std::uint64_t simulated = 0;
    std::uint64_t threads = 0;
    std::uint64_t uring = 0;
};

// The queues of one array, one per device. queue_for, release, trace and the cut
// are thread-safe, and any number of threads may run batches at once: each reaps only its own
// completions (io.hpp, S1-11). A queue keeps its device alive until release() or the engine's
// destruction.
//
// The cut: when a backend meets an exception that is not a device error (a simulated power cut,
// bad_alloc), it records the first one here and abandons the request; inline and simulated queues then
// abandon everything submitted until the cut is taken, and a thread queue abandons its own queue. Only
// hosted code (batch) rethrows it, so power_cut_event never crosses the core interface (RFC 0023 9).
class engine
{
public:
    // `depth` is what a simulated queue reports and the number of requests an io_uring queue keeps in the
    // ring. It also caps the threaded backend's concurrent readers.
    explicit engine(
        backend kind = backend::automatic,
        std::uint64_t seed = 0,
        std::uint32_t depth = 32,
        std::shared_ptr<ring_observer> observer = {}
    );
    engine(const engine&) = delete;
    engine& operator=(const engine&) = delete;
    engine(engine&&) = delete;
    engine& operator=(engine&&) = delete;
    ~engine();

    backend kind() const
    {
        return kind_;
    }

    queue_counts queues_created() const;
    queue& queue_for(const std::shared_ptr<storage_device>& device);
    // Stops and drops the queue of `device`, if any, so the engine no longer holds it (a detached member,
    // a closed array). Nothing may be in flight on it.
    void release(const storage_device* device);
    std::size_t queues() const;
    bool serves(const storage_device* device) const;

    // Quiesces every queue: queued and completed requests are abandoned, and once it returns no backend
    // thread touches any of them. A batch calls it before it lets an exception out. It drops every
    // thread's requests, not only the caller's: the other threads' batches then fail with errc::io.
    void abandon_all() noexcept;
    bool cut_pending() const;
    // The recorded cut, which is then cleared; null when there is none.
    std::exception_ptr take_cut();

    // Simulated backend: every submission and completion so far.
    std::vector<sim_event> trace() const;
    // io_uring backend: the paths its writes took so far.
    uring_paths paths() const;

    struct shared_state;

private:
    struct entry
    {
        std::shared_ptr<storage_device> device;
        std::unique_ptr<hosted_queue> q;
    };

    backend kind_;
    queue_counts counts_;
    mutable std::mutex mutex_;
    std::unique_ptr<shared_state> state_;
    std::vector<entry> entries_;
};

// Requests submitted together and waited for together, on queues of one engine: run() submits the
// requests in the order added, then reaps until all have completed, and throws error for the first
// failure in that order. A failure seen while submitting stops the submission of the rest. When the
// engine records a cut, or anything throws, run() first quiesces the engine (abandon_all) and then
// rethrows: nothing is in flight when run() returns or throws, and the batch's memory is never touched
// afterwards. A batch runs once.
//
// Every member zone operation of the array goes through batches (S1-11); foreground data writes go through
// the queues as tickets (S1-12a), and member reads through batches run with run_each() (S1-15).
class batch
{
public:
    explicit batch(engine& owner)
        : engine_(owner)
    {
    }

    batch(const batch&) = delete;
    batch& operator=(const batch&) = delete;
    batch(batch&&) = delete;
    batch& operator=(batch&&) = delete;
    ~batch() = default;

    void add(queue& q, opcode op, std::uint64_t offset = 0);
    // Dedicated worker queues only. All bands stay claimed through run().
    void add_resets(queue& q, std::span<const std::uint32_t> bands);
    // A write; the queue only reads `bytes`.
    void add_write(queue& q, std::uint64_t offset, std::span<const std::uint8_t> bytes, bool fua);
    // A read into `bytes`, which must stay valid until the batch has run.
    void add_read(queue& q, std::uint64_t offset, std::span<std::uint8_t> bytes);

    // The sample is caller-owned and must survive run().
    void time_last(request_timing& sample)
    {
        require(!ran_ && !entries_.empty(), errc::invalid, "expected a pending batch entry");
        // Reusing a record for an uninstrumented device or a direct SQE
        // must not carry over file-specific flush timings.
        sample = {};
        entries_.back().r.timing = &sample;
    }

    // Submission includes nonblocking reaps (and inline device execution).
    // Wait measures the remaining completion tail after all submissions.
    struct timing
    {
        std::uint64_t submit_ns = 0, wait_ns = 0;
    };

    void run(timing* elapsed = nullptr);
    // Like run(), but submits every request whatever fails and throws only for a cut: each request's
    // outcome is result(i), in the order added (S1-15: a read falls back per shard).
    // An optional visitor runs on the submitter during reap, with the
    // completed entry's index. Do not issue I/O from it. A thrown
    // exception stops visits and propagates after joining every request.
    void run_each(const std::function<void(std::size_t)>& visit = {});

    const status& result(std::size_t i) const
    {
        return entries_[i].r.result;
    }

    std::size_t size() const
    {
        return entries_.size();
    }

private:
    struct entry
    {
        batch* owner = nullptr;
        queue* target = nullptr;
        request r;
        bool completed = false;
    };

    static void complete(request& r) noexcept;
    void wait(timing* elapsed);
    void rethrow_cut();
    engine& engine_;
    std::vector<entry> entries_;
    std::size_t outstanding_ = 0;
    bool failed_ = false; // some completed request failed
    bool ran_ = false;
    const std::function<void(std::size_t)>* visit_ = nullptr;
    std::exception_ptr failure_;
    bool each_ = false; // run_each(): a failure stops nothing
};
} // namespace tau::shora::io
