// The inline and simulated backends, the engine and batches (RFC 0023 7.2, 7.4, S1-9).
#include "queues.hpp"

#include <algorithm>
#include <chrono>
#include <new>
#include <utility>

namespace tau::shora::io
{
namespace
{
zone_op zone_operation(opcode op)
{
    switch (op)
    {
        case opcode::zone_open:
            return zone_op::open;
        case opcode::zone_close:
            return zone_op::close;
        case opcode::zone_finish:
            return zone_op::finish;
        default:
            return zone_op::reset;
    }
}
} // namespace

status execute(storage_device& device, zoned_device* zoned, request& r)
{
    if (r.timing)
    {
        r.timing->started = request_timing::clock::now();
    }
    r.transferred = 0;
    if (r.data.size() > UINT32_MAX)
    {
        return fail(errc::bounds, "an I/O request transfers at most 4 GiB");
    }
    const auto bytes = static_cast<std::uint32_t>(r.data.size());
    try
    {
        switch (r.op)
        {
            case opcode::read:
            {
                const auto read = device.read(r.offset, bytes);
                if (read.size() != bytes)
                {
                    return fail(errc::io, "short member read");
                }
                std::ranges::copy(read, r.data.begin());
                r.transferred = bytes;
                break;
            }
            case opcode::write:
                if (r.fua)
                {
                    device.write_fua(r.offset, r.data);
                }
                else if (zoned && bytes > member_transfer && bytes <= zoned->queued_write_bytes())
                {
                    // Match the descriptor path on inline, thread and unaligned fallback writes.
                    zoned->write_run(r.offset, r.data, false);
                }
                else
                {
                    device.write(r.offset, r.data);
                }
                r.transferred = bytes;
                break;
            case opcode::flush:
                if (r.timing)
                {
                    device.measure_flush(r.timing->flush);
                }
                else
                {
                    device.flush();
                }
                break;
            default:
                if (zoned == nullptr)
                {
                    return fail(errc::unsupported, "zone operation on a conventional device");
                }
                if (r.offset > UINT32_MAX)
                {
                    return fail(errc::bounds, "zone index out of range");
                }
                if (r.op == opcode::zone_reset && !r.reset_bands.empty())
                {
                    zoned->reset_zones(r.reset_bands);
                    break;
                }
                zoned->manage_zone(static_cast<std::uint32_t>(r.offset), zone_operation(r.op));
                break;
        }
    }
    catch (const error& e)
    {
        return fail(e.code, failure_message(r));
    }
    if (r.timing)
    {
        r.timing->finished = request_timing::clock::now();
    }
    return {};
}

namespace
{
// The RFC's inline_queue and sim_queue. Inline executes on submit and completes on reap; simulated
// defers execution to a waiting reap of any queue of the engine, which executes and completes one
// pending request chosen by the seeded order. Both execute under the shared mutex.
class local_queue final : public hosted_queue
{
public:
    local_queue(engine::shared_state& state, std::shared_ptr<storage_device> device, bool simulated)
        : state_(state)
        , device_(std::move(device))
        , zoned_(dynamic_cast<zoned_device*>(device_.get()))
        , simulated_(simulated)
    {
    }

    local_queue(const local_queue&) = delete;
    local_queue& operator=(const local_queue&) = delete;
    local_queue(local_queue&&) = delete;
    local_queue& operator=(local_queue&&) = delete;

    ~local_queue() override
    {
        stop();
    }

    void submit(request& r) noexcept override
    {
        const std::scoped_lock lock(state_.mutex);
        if (stopped_ || state_.cut_pending())
        {
            return; // abandoned
        }
        if (!boxes_.submitted(r))
        {
            state_.record(std::make_exception_ptr(std::bad_alloc()));
            return;
        }
        if (simulated_)
        {
            try
            {
                state_.pending.push_back({this, &r, state_.submissions++});
                state_.trace.push_back(event(false, r));
            }
            catch (...)
            {
                state_.record(std::current_exception());
            }
            return;
        }
        if (run(r))
        {
            boxes_.completed(r);
        }
    }

    std::size_t reap(bool wait) noexcept override
    {
        const void* me = this_submitter();
        request_list done;
        {
            std::unique_lock lock(state_.mutex);
            if (state_.cut_pending())
            {
                return 0;
            }
            if (simulated_ && wait)
            {
                // The caller executes one of its own pending requests, of any queue of the engine, chosen
                // in the seeded order among those no earlier request of their band waits ahead of. When
                // another thread's request is ahead of all of them, it waits for that thread to execute
                // it: the oldest pending request is always its owner's to run, so someone progresses.
                std::size_t eligible = 0;
                while ((eligible = eligible_count(me)) == 0)
                {
                    if (state_.cut_pending()
                        || std::none_of(
                            state_.pending.begin(),
                            state_.pending.end(),
                            [&](const auto& p) { return p.r->submitter == me; }
                        ))
                    {
                        return 0;
                    }
                    state_.executed.wait(lock);
                }
                auto chosen = static_cast<std::size_t>(state_.next() % eligible);
                std::size_t pick = 0;
                for (; pick < state_.pending.size(); ++pick)
                {
                    if (is_eligible(pick, me) && chosen-- == 0)
                    {
                        break;
                    }
                }
                const auto entry = state_.pending[pick];
                state_.pending[pick] = state_.pending.back();
                state_.pending.pop_back();
                state_.executed.notify_all();
                auto& owner = *static_cast<local_queue*>(entry.owner);
                if (!owner.run(*entry.r))
                {
                    return 0;
                }
                try
                {
                    state_.trace.push_back(owner.event(true, *entry.r));
                }
                catch (...)
                {
                    state_.record(std::current_exception());
                    return 0;
                }
                // Delivered here even when it belongs to another queue: it is the caller's.
                owner.boxes_.completed(*entry.r);
                done = owner.boxes_.take(me);
                if (&owner != this)
                {
                    auto own = boxes_.take(me);
                    while (request* r = own.pop())
                    {
                        done.push(*r);
                    }
                }
            }
            else
            {
                done = boxes_.take(me);
            }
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
        const std::scoped_lock lock(state_.mutex);
        drop();
    }

    void stop() noexcept override
    {
        const std::scoped_lock lock(state_.mutex);
        stopped_ = true;
        drop();
    }

    std::uint32_t depth() const noexcept override
    {
        return simulated_ ? state_.depth : 1;
    }

    const void* flush_domain() const noexcept override
    {
        return device_flush_domain(*device_);
    }

private:
    // The shared mutex is held.
    void drop() noexcept
    {
        boxes_.clear();
        std::erase_if(state_.pending, [&](const auto& p) { return p.owner == this; });
        state_.executed.notify_all();
    }

    // The band whose writes and zone operations run in submission order (7.1): the zone of a zoned
    // device. Reads, flushes and conventional devices have none.
    std::uint64_t band(const request& r) const noexcept
    {
        if (zoned_ == nullptr || r.op == opcode::read || r.op == opcode::flush)
        {
            return UINT64_MAX;
        }
        if (r.op != opcode::write)
        {
            return r.offset;
        }
        const auto& g = zoned_->geometry();
        return r.offset / (g.zone_blocks * g.block_size);
    }

    // Pending request `i` is `submitter`'s, it is among the submitter's first depth() pending requests of
    // its queue (the seeded order reorders within that window), and no earlier pending request of its
    // queue shares its band. Only the zone order makes one thread wait for another's request, as on every
    // real backend; the window never does. The shared mutex is held.
    bool is_eligible(std::size_t i, const void* submitter) const noexcept
    {
        const auto& p = state_.pending[i];
        if (p.r->submitter != submitter)
        {
            return false;
        }
        const auto& owner = *static_cast<const local_queue*>(p.owner);
        const auto b = owner.band(*p.r);
        std::size_t earlier = 0;
        for (const auto& other : state_.pending)
        {
            if (other.owner != p.owner || other.sequence >= p.sequence)
            {
                continue;
            }
            if (b != UINT64_MAX && owner.band(*other.r) == b)
            {
                return false;
            }
            if (other.r->submitter == submitter && ++earlier >= state_.depth)
            {
                return false;
            }
        }
        return true;
    }

    std::size_t eligible_count(const void* submitter) const noexcept
    {
        std::size_t count = 0;
        for (std::size_t i = 0; i < state_.pending.size(); ++i)
        {
            count += is_eligible(i, submitter) ? 1 : 0;
        }
        return count;
    }

    // Executes `r`; false when it met a cut, which is recorded. The shared mutex is held.
    bool run(request& r) noexcept
    {
        try
        {
            r.result = execute(*device_, zoned_, r);
            return true;
        }
        catch (...)
        {
            state_.record(std::current_exception());
            return false;
        }
    }

    sim_event event(bool completion, const request& r) const
    {
        return {.completion = completion, .device = device_.get(), .op = r.op, .fua = r.fua, .offset = r.offset};
    }

    engine::shared_state& state_;
    std::shared_ptr<storage_device> device_;
    zoned_device* zoned_;
    bool simulated_;
    bool stopped_ = false;
    mailboxes boxes_; // executed, waiting for their submitter's reap
};
} // namespace

engine::engine(backend kind, std::uint64_t seed, std::uint32_t depth, std::shared_ptr<ring_observer> observer)
    : kind_(kind)
    , state_(std::make_unique<shared_state>())
{
    require(depth > 0 && depth <= 4096, errc::invalid, "a queue depth is between 1 and 4096");
    state_->observer = std::move(observer);
    state_->random = seed;
    state_->depth = depth;
}

engine::~engine()
{
    for (auto& e : entries_)
    {
        e.q->stop();
    }
    entries_.clear();
}

queue_counts engine::queues_created() const
{
    const std::scoped_lock lock(mutex_);
    return counts_;
}

queue& engine::queue_for(const std::shared_ptr<storage_device>& device)
{
    require(static_cast<bool>(device), errc::invalid, "an I/O queue needs a device");
    const std::scoped_lock lock(mutex_);
    for (const auto& e : entries_)
    {
        if (e.device == device)
        {
            return *e.q;
        }
    }
    auto* zoned = dynamic_cast<zoned_device*>(device.get());
    const bool independent = device->independent_member_io();
    const bool fallback = kind_ == backend::automatic || kind_ == backend::uring;
    std::unique_ptr<hosted_queue> q;
    auto* count = &counts_.uring;
    if (kind_ == backend::uring || (kind_ == backend::automatic && independent))
    {
        q = make_uring_queue(*state_, device, zoned, state_->depth);
    }
    if (!q && (kind_ == backend::threads || (fallback && independent)))
    {
        count = &counts_.threads;
        q = make_thread_queue(*state_, device, zoned);
    }
    if (!q)
    {
        count = kind_ == backend::simulated ? &counts_.simulated : &counts_.inline_queues;
        q = std::make_unique<local_queue>(*state_, device, kind_ == backend::simulated);
    }
    auto& added = entries_.emplace_back(entry{device, std::move(q)});
    ++*count;
    return *added.q;
}

void engine::release(const storage_device* device)
{
    const std::scoped_lock lock(mutex_);
    auto it = std::ranges::find_if(entries_, [&](const entry& e) { return e.device.get() == device; });
    if (it != entries_.end())
    {
        it->q->stop();
        entries_.erase(it);
    }
}

std::size_t engine::queues() const
{
    const std::scoped_lock lock(mutex_);
    return entries_.size();
}

bool engine::serves(const storage_device* device) const
{
    const std::scoped_lock lock(mutex_);
    return std::ranges::any_of(entries_, [&](const entry& e) { return e.device.get() == device; });
}

void engine::abandon_all() noexcept
{
    const std::scoped_lock lock(mutex_);
    for (auto& e : entries_)
    {
        e.q->abandon();
    }
}

bool engine::cut_pending() const
{
    return state_->cut_pending();
}

std::exception_ptr engine::take_cut()
{
    const std::scoped_lock lock(state_->cut_mutex);
    return std::exchange(state_->cut, nullptr);
}

std::vector<sim_event> engine::trace() const
{
    const std::scoped_lock lock(state_->mutex);
    return state_->trace;
}

uring_paths engine::paths() const
{
    return {
        .ring_writes = state_->ring_writes,
        .helper_writes = state_->helper_writes,
        .ring_fua = state_->ring_fua,
        .helper_fua = state_->helper_fua,
    };
}

buffer::buffer(std::size_t bytes)
    : data_(
          static_cast<std::uint8_t*>(
              ::operator new[]((bytes + alignment - 1) / alignment * alignment, std::align_val_t{alignment})
          )
      )
    , size_(bytes)
    , capacity_((bytes + alignment - 1) / alignment * alignment)
{
}

void buffer::release::operator()(std::uint8_t* bytes) const noexcept
{
    ::operator delete[](bytes, std::align_val_t{alignment});
}

void buffer::resize(std::size_t bytes)
{
    require(bytes <= capacity_, errc::bounds, "an I/O buffer grows only within its capacity");
    size_ = bytes;
}

buffer buffer_pool::acquire(std::size_t bytes)
{
    {
        const std::scoped_lock lock(mutex_);
        // The smallest kept buffer that is large enough.
        auto best = kept_.end();
        for (auto it = kept_.begin(); it != kept_.end(); ++it)
        {
            if (it->capacity() >= bytes && (best == kept_.end() || it->capacity() < best->capacity()))
            {
                best = it;
            }
        }
        if (best != kept_.end())
        {
            auto out = std::move(*best);
            *best = std::move(kept_.back());
            kept_.pop_back();
            held_ -= out.capacity();
            out.resize(bytes);
            return out;
        }
    }
    return buffer(bytes);
}

void buffer_pool::release(buffer b) noexcept
{
    const auto capacity = b.capacity();
    const std::scoped_lock lock(mutex_);
    if (capacity == 0 || held_ + capacity > limit_)
    {
        return; // freed
    }
    try
    {
        kept_.push_back(std::move(b));
        held_ += capacity;
    }
    catch (...)
    {
        return; // freed when the bookkeeping cannot grow
    }
}

void batch::add(queue& q, opcode op, std::uint64_t offset)
{
    require(!ran_, errc::invalid, "a batch runs once");
    auto& e = entries_.emplace_back();
    e.target = &q;
    e.r.op = op;
    e.r.offset = offset;
}

void batch::add_resets(queue& q, std::span<const std::uint32_t> bands)
{
    require(engine_.kind() == backend::threads && !bands.empty(), errc::invalid, "expected private reset queues");
    add(q, opcode::zone_reset, bands.front());
    entries_.back().r.reset_bands = bands;
}

void batch::add_write(queue& q, std::uint64_t offset, std::span<const std::uint8_t> bytes, bool fua)
{
    add(q, opcode::write, offset);
    auto& r = entries_.back().r;
    r.fua = fua;
    // request::data is mutable because reads fill it; a queue only reads a write's buffer.
    r.data = {const_cast<std::uint8_t*>(bytes.data()), bytes.size()};
}

void batch::add_read(queue& q, std::uint64_t offset, std::span<std::uint8_t> bytes)
{
    add(q, opcode::read, offset);
    entries_.back().r.data = bytes;
}

void batch::complete(request& r) noexcept
{
    auto& e = *static_cast<entry*>(r.context);
    e.completed = true;
    --e.owner->outstanding_;
    e.owner->failed_ = e.owner->failed_ || !r.result;
    if (e.owner->visit_)
    {
        try
        {
            (*e.owner->visit_)(static_cast<std::size_t>(&e - e.owner->entries_.data()));
        }
        catch (...)
        {
            e.owner->failure_ = std::current_exception();
            e.owner->visit_ = nullptr;
        }
    }
}

// A recorded cut ends the batch; run() quiesces the engine before the exception leaves it.
void batch::rethrow_cut()
{
    if (auto cut = engine_.cut_pending() ? engine_.take_cut() : nullptr)
    {
        std::rethrow_exception(cut);
    }
}

void batch::wait(timing* elapsed)
{
    using clock = std::chrono::steady_clock;
    const auto begin = elapsed ? clock::now() : clock::time_point{};
    // Once a completion reports a failure, the rest is not submitted: the batch fails anyway. Inline
    // queues complete on submit, so they stop at the first failure as the synchronous member phases did.
    bool failed = false;
    for (auto& e : entries_)
    {
        if (failed)
        {
            e.completed = true;
            --outstanding_;
            continue;
        }
        if (e.r.timing)
        {
            e.r.timing->submitted = clock::now();
        }
        e.target->submit(e.r);
        e.target->reap(false);
        rethrow_cut();
        // Only completed requests are read: a backend may still be writing the others' results.
        failed = failed_ && !each_;
    }
    const auto submitted = elapsed ? clock::now() : clock::time_point{};
    while (outstanding_ > 0)
    {
        std::size_t progress = 0;
        for (auto& e : entries_)
        {
            if (!e.completed)
            {
                progress += e.target->reap(true);
                rethrow_cut();
            }
        }
        require(progress > 0, errc::io, "an I/O queue stopped with requests in flight");
    }
    if (elapsed)
    {
        elapsed->submit_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(submitted - begin).count();
        elapsed->wait_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - submitted).count();
    }
}

void batch::run(timing* elapsed)
{
    require(!ran_, errc::invalid, "a batch runs once");
    ran_ = true;
    outstanding_ = entries_.size();
    for (auto& e : entries_)
    {
        e.owner = this;
        e.r.done = &complete;
        e.r.context = &e;
    }
    try
    {
        wait(elapsed);
    }
    catch (...)
    {
        // Whatever ends the batch early, no backend may touch its requests afterwards.
        engine_.abandon_all();
        throw;
    }
    for (const auto& e : entries_)
    {
        if (!e.r.result && !each_)
        {
            throw error(e.r.result.code(), e.r.result.message());
        }
    }
}

void batch::run_each(const std::function<void(std::size_t)>& visit)
{
    each_ = true;
    visit_ = visit ? &visit : nullptr;
    run();
    visit_ = nullptr;
    if (failure_)
    {
        std::rethrow_exception(failure_);
    }
}
} // namespace tau::shora::io
