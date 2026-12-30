// RFC 0023 S1-9: the io module's request list, backends (inline, thread, simulated), engine and batches.
#include <tau/shora/io/engine.hpp>
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <new>

namespace tau::shora::test
{
namespace
{
std::shared_ptr<memory_device> memory(const std::string& id, const std::shared_ptr<simulation_scheduler>& scheduler)
{
    return std::make_shared<memory_device>(std::make_shared<media_image>(id, 64_KiB), scheduler);
}

// Counts the completions it is the context of, and the thread they ran on.
struct tally
{
    std::size_t done = 0;
    std::thread::id thread;

    static void complete(io::request& r) noexcept
    {
        auto& t = *static_cast<tally*>(r.context);
        ++t.done;
        t.thread = std::this_thread::get_id();
    }
};

io::request make(io::opcode op, std::uint64_t offset, std::span<std::uint8_t> data, tally& t, bool fua = false)
{
    io::request r;
    r.op = op;
    r.fua = fua;
    r.offset = offset;
    r.data = data;
    r.done = &tally::complete;
    r.context = &t;
    return r;
}

// Reaps `q` until `t` counted `count` completions.
void drain(io::queue& q, const tally& t, std::size_t count)
{
    for (int i = 0; t.done < count; ++i)
    {
        check(i < 1000, "the queue completes its requests");
        q.reap(true);
    }
}

// Takes the engine's cut and rethrows it: true when it was a power cut.
bool cut_rethrown(io::engine& engine)
{
    try
    {
        if (auto cut = engine.take_cut())
        {
            std::rethrow_exception(cut);
        }
    }
    catch (const power_cut_event&)
    {
        return true;
    }
    return false;
}

// A memory device that records the thread and order of its writes and claims independent member I/O.
class recording_device final : public storage_device
{
public:
    explicit recording_device(std::shared_ptr<storage_device> inner)
        : inner_(std::move(inner))
    {
    }

    const std::string& identity() const override
    {
        return inner_->identity();
    }

    std::uint64_t size() const override
    {
        return inner_->size();
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const override
    {
        return inner_->read(offset, length);
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        offsets.push_back(offset);
        thread = std::this_thread::get_id();
        inner_->write(offset, bytes);
    }

    void flush() override
    {
        inner_->flush();
    }

    bool independent_member_io() const override
    {
        return true;
    }

    std::vector<std::uint64_t> offsets;
    std::thread::id thread;

private:
    std::shared_ptr<storage_device> inner_;
};

// A device with independent I/O whose writes either sleep or throw, for batches over thread queues.
class scripted_device final : public storage_device
{
public:
    enum class mode : std::uint8_t
    {
        slow,
        cut,
        bad_alloc
    };

    scripted_device(std::shared_ptr<storage_device> inner, mode m)
        : inner_(std::move(inner))
        , mode_(m)
    {
    }

    const std::string& identity() const override
    {
        return inner_->identity();
    }

    std::uint64_t size() const override
    {
        return inner_->size();
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const override
    {
        return inner_->read(offset, length);
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        if (mode_ == mode::cut)
        {
            throw power_cut_event();
        }
        if (mode_ == mode::bad_alloc)
        {
            throw std::bad_alloc();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        inner_->write(offset, bytes);
        writes.fetch_add(1);
    }

    void flush() override
    {
        inner_->flush();
    }

    bool independent_member_io() const override
    {
        return true;
    }

    std::atomic<int> writes{0};

private:
    std::shared_ptr<storage_device> inner_;
    mode mode_;
};

void request_list_order()
{
    std::array<io::request, 3> r{};
    io::request_list list;
    check(list.empty() && list.pop() == nullptr, "an empty list pops nothing");
    for (auto& item : r)
    {
        list.push(item);
    }
    check(list.pop() == r.data() && list.pop() == &r[1], "a request list is FIFO");
    list.push(r[0]);
    check(list.pop() == &r[2] && list.pop() == r.data() && list.empty() && list.tail == nullptr, "pushes after pops");
}

void inline_backend()
{
    auto scheduler = std::make_shared<simulation_scheduler>();
    auto device = memory("m0", scheduler);
    io::engine engine(io::backend::inline_only);
    auto& q = engine.queue_for(device);
    check(&engine.queue_for(device) == &q && q.depth() == 1, "one queue per device");
    check(q.flush_domain() == device.get(), "a device without a token is its own flush domain");
    byte_buffer bytes(4096, 7);
    tally t;
    auto write = make(io::opcode::write, 4096, bytes, t, true);
    q.submit(write);
    check(scheduler->events == 1 && t.done == 0, "inline: executes on submit, completes on reap");
    check(device->unpersisted().empty(), "a FUA write is durable when it executes");
    check(q.reap(false) == 1 && t.done == 1 && t.thread == std::this_thread::get_id(), "completes on the reaper");
    check(write.result.has_value() && write.transferred == 4096, "the write succeeded in full");
    byte_buffer out(4096);
    auto read = make(io::opcode::read, 4096, out, t);
    auto flush = make(io::opcode::flush, 0, {}, t);
    q.submit(read);
    q.submit(flush);
    check(q.reap(true) == 2 && out == bytes && read.transferred == 4096, "reads fill the caller's buffer");
    check(q.reap(true) == 0, "nothing in flight: reap returns at once");
    // Failures become statuses with a fixed message; zone operations need a zoned device.
    auto beyond = make(io::opcode::write, 64_KiB, bytes, t);
    auto zone = make(io::opcode::zone_reset, 0, {}, t);
    q.submit(beyond);
    q.submit(zone);
    q.reap(false);
    check(!beyond.result && beyond.result.code() == errc::bounds, "an out-of-range write fails with its code");
    check(std::string(beyond.result.message()) == "member write failed", "the message names the operation");
    check(!zone.result && zone.result.code() == errc::unsupported, "zone operations need a zoned device");
    // Zone operations address the zone index.
    auto zoned = std::make_shared<memory_zoned_device>(
        std::make_shared<zoned_media_image>("z0", physical_geometry{512, 32, 28, 2, 4}, 4),
        scheduler
    );
    zoned->write(32ULL * 512, byte_buffer(512, 1));
    io::batch reset(engine);
    reset.add(engine.queue_for(zoned), io::opcode::zone_reset, 1);
    reset.run();
    check(zoned->report_zone(1).wp == 0, "a zone reset through the queue");
    rejects([&] { reset.run(); });
    // A batch throws its first failure once everything submitted completed; on inline queues the
    // failure stops the submission of the rest, as the synchronous member phases did.
    io::batch mixed(engine);
    mixed.add_write(q, 0, bytes, false);
    mixed.add_write(q, 64_KiB, bytes, false);
    mixed.add_write(q, 8192, bytes, false);
    bool thrown = false;
    try
    {
        mixed.run();
    }
    catch (const error& e)
    {
        thrown = e.code == errc::bounds;
    }
    check(thrown && device->read(0, 4096) == bytes, "a batch reports its first failure");
    check(device->read(8192, 4096) != bytes, "nothing is submitted after an inline failure");
    q.stop();
    auto late = make(io::opcode::flush, 0, {}, t);
    const auto before = t.done;
    q.submit(late);
    check(q.reap(true) == 0 && t.done == before, "a stopped queue abandons what it is given");
}

// A power cut stops every inline queue of the engine: nothing queued after it executes, the next reap
// rethrows it once, and the engine works again afterwards.
void inline_power_cut()
{
    auto scheduler = std::make_shared<simulation_scheduler>();
    std::vector<std::shared_ptr<memory_device>> devices;
    io::engine engine(io::backend::inline_only);
    io::batch writes(engine);
    byte_buffer bytes(512, 3);
    for (int i = 0; i < 3; ++i)
    {
        devices.push_back(memory("m" + std::to_string(i), scheduler));
        writes.add_write(engine.queue_for(devices.back()), 0, bytes, true);
    }
    scheduler->plan = fault_plan{1, fault_kind::crash_before, 0};
    bool cut = false;
    try
    {
        writes.run();
    }
    catch (const power_cut_event&)
    {
        cut = true;
    }
    check(cut && scheduler->events == 2, "the cut propagates and nothing after it executes");
    check(devices[2]->read(0, 512) != bytes, "the request after the cut never reached its device");
    scheduler->plan.reset();
    io::batch again(engine);
    again.add_write(engine.queue_for(devices[2]), 0, bytes, true);
    again.run();
    check(devices[2]->read(0, 512) == bytes, "the engine serves new requests after the cut");
}

// The simulated backend executes nothing on submit; each reap executes and completes one request of
// any queue of the engine, in a seeded order.
void simulated_backend()
{
    std::set<std::vector<std::uint64_t>> orders;
    for (std::uint64_t seed = 0; seed < 16; ++seed)
    {
        std::vector<std::vector<std::uint64_t>> runs;
        for (int repeat = 0; repeat < 2; ++repeat)
        {
            auto scheduler = std::make_shared<simulation_scheduler>();
            io::engine engine(io::backend::simulated, seed);
            std::vector<std::shared_ptr<memory_device>> devices;
            std::array<io::request, 6> requests{};
            byte_buffer bytes(512, 5);
            tally t;
            for (std::size_t i = 0; i < requests.size(); ++i)
            {
                if (i < 3)
                {
                    devices.push_back(memory("m" + std::to_string(i), scheduler));
                }
                requests[i] = make(io::opcode::write, i * 512, bytes, t, i % 2 == 0);
                engine.queue_for(devices[i % 3]).submit(requests[i]);
            }
            check(scheduler->events == 0 && t.done == 0, "simulated: nothing executes on submit");
            auto& q = engine.queue_for(devices[0]);
            check(q.depth() == 32, "a simulated queue reports its configured depth");
            check(q.reap(false) == 0 && scheduler->events == 0, "simulated: only a waiting reap executes");
            for (std::size_t i = 0; i < requests.size(); ++i)
            {
                check(q.reap(true) == 1 && t.done == i + 1, "each reap completes one request of any queue");
            }
            check(q.reap(true) == 0, "nothing left");
            std::vector<std::uint64_t> order;
            for (const auto& e : engine.trace())
            {
                if (e.completion)
                {
                    order.push_back(e.offset);
                }
            }
            check(order.size() == requests.size() && engine.trace().size() == 2 * requests.size(), "the trace");
            runs.push_back(order);
        }
        check(runs[0] == runs[1], "a seed fixes the order");
        orders.insert(runs[0]);
    }
    check(orders.size() > 8, "seeds reorder the completions");
    // A power cut abandons the rest and propagates once.
    auto scheduler = std::make_shared<simulation_scheduler>();
    io::engine engine(io::backend::simulated, 3);
    auto device = memory("m0", scheduler);
    auto& q = engine.queue_for(device);
    byte_buffer bytes(512, 9);
    tally t;
    std::array<io::request, 3> requests{};
    for (std::size_t i = 0; i < requests.size(); ++i)
    {
        requests[i] = make(io::opcode::write, i * 512, bytes, t);
        q.submit(requests[i]);
    }
    scheduler->plan = fault_plan{1, fault_kind::crash_before, 0};
    check(q.reap(true) == 1 && q.reap(true) == 0 && engine.cut_pending(), "reap records the cut and returns");
    check(q.reap(true) == 0, "a pending cut stops every simulated queue");
    engine.abandon_all();
    const bool cut = cut_rethrown(engine);
    check(cut && t.done == 1 && q.reap(true) == 0 && scheduler->events == 2, "a cut abandons the queued requests");
    check(!engine.cut_pending() && engine.take_cut() == nullptr, "a cut is taken once");
}

// The automatic backend keeps synchronous member I/O inline unless a device allows independent I/O.
void automatic_backend()
{
    // One scheduler per device: a simulation_scheduler is not thread-safe, and the devices run on
    // different threads.
    auto plain = memory("m0", std::make_shared<simulation_scheduler>());
    auto independent = std::make_shared<recording_device>(memory("m1", std::make_shared<simulation_scheduler>()));
    io::engine engine;
    byte_buffer bytes(512, 1);
    io::batch writes(engine);
    writes.add_write(engine.queue_for(plain), 0, bytes, false);
    writes.add_write(engine.queue_for(independent), 0, bytes, false);
    writes.run();
    (void)engine.queue_for(plain);
    const auto queues = engine.queues_created();
    check(
        queues.inline_queues == 1 && queues.threads == 1 && queues.uring == 0 && queues.simulated == 0,
        "automatic counts created queues after fallback, not lookups"
    );
    check(independent->thread != std::this_thread::get_id(), "independent devices get a worker thread");
    check(plain->read(0, 512) == bytes && independent->read(0, 512) == bytes, "both writes ran");
}

// A cut or a foreign exception on one thread queue ends the batch only after every other queue of the
// engine has quiesced: a slow write in progress on another queue finishes first, queued ones are
// dropped, and nothing touches the freed batch afterwards (RFC 0023 7.1). Run it under ASan.
void batch_quiesces_on_cut()
{
    for (const auto failing : {scripted_device::mode::cut, scripted_device::mode::bad_alloc})
    {
        for (const auto kind : {io::backend::threads, io::backend::automatic})
        {
            // One scheduler per device, as the devices run on different threads.
            auto slow = std::make_shared<scripted_device>(
                memory("slow", std::make_shared<simulation_scheduler>()),
                scripted_device::mode::slow
            );
            auto broken =
                std::make_shared<scripted_device>(memory("broken", std::make_shared<simulation_scheduler>()), failing);
            auto plain = memory("plain", std::make_shared<simulation_scheduler>());
            io::engine engine(kind);
            byte_buffer bytes(512, 4);
            bool thrown = false;
            {
                auto writes = std::make_unique<io::batch>(engine);
                writes->add_write(engine.queue_for(slow), 0, bytes, false);
                writes->add_write(engine.queue_for(slow), 512, bytes, false);
                writes->add_write(engine.queue_for(broken), 0, bytes, false);
                writes->add_write(engine.queue_for(plain), 0, bytes, false);
                try
                {
                    writes->run();
                }
                catch (const power_cut_event&)
                {
                    thrown = failing == scripted_device::mode::cut;
                }
                catch (const std::bad_alloc&)
                {
                    thrown = failing == scripted_device::mode::bad_alloc;
                }
            }
            check(thrown && !engine.cut_pending(), "the batch rethrows the cut once");
            const auto settled = slow->writes.load();
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
            check(slow->writes.load() == settled, "no worker runs a request of the freed batch");
            // The engine serves new batches afterwards.
            io::batch again(engine);
            again.add_write(engine.queue_for(slow), 1024, bytes, false);
            again.add_write(engine.queue_for(plain), 512, bytes, false);
            again.run();
            check(slow->read(1024, 512) == bytes && plain->read(512, 512) == bytes, "the engine still works");
        }
    }
}

void completion_failure()
{
    io::engine engine(io::backend::simulated, 42);
    auto& q = engine.queue_for(memory("m0", std::make_shared<simulation_scheduler>()));
    std::array<std::array<std::uint8_t, 512>, 4> pages{};
    io::batch batch(engine);
    for (auto& bytes : pages)
    {
        batch.add_read(q, 0, bytes);
    }
    unsigned visits = 0;
    rejects(
        [&]
        {
            batch.run_each(
                [&](std::size_t i)
                {
                    ++visits;
                    check(batch.result(i) && engine.trace().size() == pages.size() + 1, "verify on first completion");
                    throw error(errc::corrupt, "failed verification");
                }
            );
        }
    );
    check(visits == 1 && engine.trace().size() == 2 * pages.size(), "failed visitor joins remaining reads");
}

// release() drops a device's queue and the engine's references to it.
void engine_release()
{
    auto scheduler = std::make_shared<simulation_scheduler>();
    for (const auto kind : {io::backend::inline_only, io::backend::threads, io::backend::simulated})
    {
        auto device = memory("m0", scheduler);
        io::engine engine(kind);
        (void)engine.queue_for(device);
        check(engine.serves(device.get()) && engine.queues() == 1, "a queue holds its device");
        check(device.use_count() > 1, "the engine pins the device");
        engine.release(device.get());
        check(!engine.serves(device.get()) && engine.queues() == 0 && device.use_count() == 1, "released");
        engine.release(device.get());
    }
}

// An array that shares its engine drops the queue of a member that leaves the roster, and every queue
// when it is destroyed, so the engine never pins closed members; the same engine then serves a reopen.
void engine_member_release()
{
    native_rig source({raid_layout::raid5, 3});
    {
        stripe_array a(source.metadata.create(), source.devices, 3, 1024);
        a.append(1, byte_buffer(4 * 512ULL, 3));
        a.flush();
    }
    native_replacement_rig rig(source);
    auto engine = std::make_shared<io::engine>();
    array_options options;
    options.io = engine;
    const std::weak_ptr<zoned_device> old = rig.base.devices[0];
    {
        stripe_array a(checkpoint_store::assemble(rig.base.metadata.devices), rig.base.devices, options);
        a.append(2, byte_buffer(4 * 512ULL, 5));
        a.flush();
        check(engine->serves(old.lock().get()), "a member's flushes go through its queue");
        const auto pinned = old.use_count();
        a.begin_replacement(rig.replacements);
        finish_native_rebuild(a);
        check(a.redundancy_restored() && !engine->serves(old.lock().get()), "a replaced member's queue is dropped");
        check(old.use_count() <= pinned - 2, "the engine no longer pins the replaced member");
    }
    check(engine->queues() == 0, "a destroyed array leaves no queue behind");
    // rig.base.devices, rig.base.simulated and rig.data.
    check(old.use_count() == 3, "only the rig holds the replaced member");
    stripe_array again(checkpoint_store::assemble(rig.metadata), rig.data, options);
    const auto zones = again.report_zones();
    check(
        again.read(zones[1].start, 4) == byte_buffer(4 * 512ULL, 3)
            && again.read(zones[2].start, 4) == byte_buffer(4 * 512ULL, 5),
        "the same engine serves a reopen"
    );
}
} // namespace

void io_queue_tests()
{
    request_list_order();
    inline_backend();
    inline_power_cut();
    simulated_backend();
    automatic_backend();
    batch_quiesces_on_cut();
    completion_failure();
    engine_release();
    engine_member_release();
}

// Two reads can execute together, but neither can overlap a mutation.
// A waiting writer also fences subsequent readers.
static void read_barriers()
{
    native_rig rig({raid_layout::mirror, 2});
    auto counts = std::make_shared<native_io_counts>();
    counts->subrange_reads = true;
    std::mutex mutex;
    std::condition_variable ready;
    unsigned arrived = 0;
    counts->before_read = [&]
    {
        std::unique_lock lock(mutex);
        ++arrived;
        ready.notify_all();
        ready.wait_for(lock, std::chrono::seconds(5), [&] { return arrived >= 2; });
    };
    io::engine engine(io::backend::threads, 0, 2);
    auto& q = engine.queue_for(std::make_shared<counted_zoned_device>(rig.devices[0], counts));
    check(q.depth() == 2, "thread readers ignored engine depth");
    io::batch batch(engine);
    std::array<io::request_timing, 7> times{};
    std::array<std::array<std::uint8_t, 512>, 4> reads{};
    const byte_buffer data(512, 7);
    batch.add_read(q, 0, reads[0]);
    batch.time_last(times[0]);
    batch.add_read(q, 0, reads[1]);
    batch.time_last(times[1]);
    batch.add_write(q, 0, data, false);
    batch.time_last(times[2]);
    batch.add(q, io::opcode::flush);
    batch.time_last(times[3]);
    batch.add_read(q, 0, reads[2]);
    batch.time_last(times[4]);
    batch.add(q, io::opcode::zone_reset);
    batch.time_last(times[5]);
    batch.add_read(q, 0, reads[3]);
    batch.time_last(times[6]);
    batch.run();
    check(
        std::max(times[0].started, times[1].started) < std::min(times[0].finished, times[1].finished)
            && times[0].finished <= times[2].started && std::ranges::equal(reads[2], data),
        "expected overlapping reads followed by a write"
    );
    for (std::size_t i = 2; i < times.size(); ++i)
    {
        check(times[i - 1].finished <= times[i].started, "member operation overtook a barrier");
    }
}

// Completions on the reaping thread, waits, stop and a power cut in the worker.
void io_thread_queue_tests()
{
    read_barriers();
    {
        auto slow = std::make_shared<scripted_device>(
            memory("timing", std::make_shared<simulation_scheduler>()),
            scripted_device::mode::slow
        );
        io::engine engine(io::backend::threads);
        auto& queue = engine.queue_for(slow);
        io::request_timing write;
        io::request_timing flush;
        flush.flush.fsync_ns = 9;
        flush.flush.merged = true;
        io::batch batch(engine);
        const byte_buffer bytes(512, 1);
        rejects([&] { batch.time_last(write); });
        batch.add_write(queue, 0, bytes, false);
        batch.time_last(write);
        batch.add(queue, io::opcode::flush);
        batch.time_last(flush);
        batch.run();
        rejects([&] { batch.time_last(flush); });
        check(!flush.flush.fsync_ns && !flush.flush.merged, "no stale file timing on simulated media");
        check(
            write.submitted <= write.started && write.finished - write.started >= std::chrono::milliseconds(50)
                && flush.started >= write.finished && flush.started >= flush.submitted
                && flush.finished >= flush.started,
            "separate slow worker service from queue delay and completion delivery"
        );
    }
    auto scheduler = std::make_shared<simulation_scheduler>();
    auto device = std::make_shared<recording_device>(memory("m0", scheduler));
    io::engine engine(io::backend::threads);
    auto& q = engine.queue_for(device);
    check(q.flush_domain() == device.get() && q.depth() == 1, "a thread queue drains its own device");
    std::vector<byte_buffer> buffers;
    buffers.reserve(64);
    std::vector<io::request> requests(64);
    tally t;
    for (std::size_t i = 0; i < requests.size(); ++i)
    {
        buffers.emplace_back(512, static_cast<std::uint8_t>(i));
        requests[i] = make(io::opcode::write, i * 512, buffers[i], t);
        q.submit(requests[i]);
    }
    drain(q, t, requests.size());
    check(t.thread == std::this_thread::get_id(), "completions run on the reaping thread");
    check(device->thread != std::this_thread::get_id(), "the worker executes the requests");
    check(device->offsets.size() == requests.size(), "every request executed once");
    for (std::size_t i = 0; i < requests.size(); ++i)
    {
        check(device->offsets[i] == i * 512 && requests[i].result.has_value(), "in submission order");
    }
    check(device->read(63ULL * 512, 512) == buffers[63], "the data reached the device");
    check(q.reap(true) == 0, "nothing in flight: reap does not wait");
    // A power cut in the worker abandons the queue's requests and is recorded in the engine; reap never
    // throws.
    scheduler->plan = fault_plan{scheduler->events + 1, fault_kind::crash_before, 0};
    const auto before = t.done;
    for (std::size_t i = 0; i < 3; ++i)
    {
        q.submit(requests[i]);
    }
    for (int i = 0; i < 10; ++i)
    {
        q.reap(true);
    }
    const bool cut = cut_rethrown(engine);
    check(cut && t.done <= before + 1, "the worker records the cut");
    scheduler->plan.reset();
    const auto after = t.done;
    q.submit(requests[0]);
    drain(q, t, after + 1);
    // stop() joins the worker and abandons the rest.
    q.stop();
    q.submit(requests[1]);
    check(q.reap(true) == 0 && t.done == after + 1, "a stopped queue completes nothing");
}
} // namespace tau::shora::test

namespace tau::shora::test
{
// Sector-aligned buffers and their pool (RFC 0023 7.3, S1-12a), outside any io_uring build.
void io_buffer_pool_tests()
{
    io::buffer b(5000);
    check(
        b.size() == 5000 && b.capacity() == 8192 && reinterpret_cast<std::uintptr_t>(b.span().data()) % 4096 == 0,
        "a buffer is 4 KiB aligned, its capacity a multiple of 4 KiB"
    );
    rejects([&] { b.resize(8193); });
    b.resize(8192);
    check(b.size() == 8192, "a buffer grows within its capacity");
    io::buffer_pool pool(12_KiB);
    auto first = pool.acquire(4096);
    auto second = pool.acquire(8192);
    const auto* small = first.span().data();
    const auto* large = second.span().data();
    pool.release(std::move(second));
    pool.release(std::move(first)); // 12 KiB kept
    auto fit = pool.acquire(100);
    check(fit.span().data() == small && fit.size() == 100, "the smallest kept buffer that fits is reused");
    auto big = pool.acquire(8000);
    check(big.span().data() == large && big.size() == 8000, "a larger kept buffer is reused");
    pool.release(std::move(fit));
    pool.release(std::move(big));
    pool.release(io::buffer(4096)); // beyond the limit: freed
    auto fresh = pool.acquire(8192);
    auto other = pool.acquire(4096);
    auto third = pool.acquire(4096);
    check(
        fresh.span().data() == large && other.span().data() == small && third.span().data() != small
            && third.span().data() != large,
        "the pool keeps at most its limit"
    );
    pool.release(io::buffer{}); // an empty buffer is ignored
}
} // namespace tau::shora::test
