// The inline and simulated backends, the engine and batches (RFC 0023 7.2, 7.4, S1-9).
#include "queues.hpp"

#include <algorithm>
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

const char* failure_message(const request& r)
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
} // namespace

status execute(storage_device& device, zoned_device* zoned, request& r)
{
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
                else
                {
                    device.write(r.offset, r.data);
                }
                r.transferred = bytes;
                break;
            case opcode::flush:
                device.flush();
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
                zoned->manage_zone(static_cast<std::uint32_t>(r.offset), zone_operation(r.op));
                break;
        }
    }
    catch (const error& e)
    {
        return fail(e.code, failure_message(r));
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
        if (simulated_)
        {
            try
            {
                state_.pending.emplace_back(this, &r);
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
            done_.push(r);
        }
    }

    std::size_t reap(bool wait) noexcept override
    {
        request_list done;
        {
            const std::scoped_lock lock(state_.mutex);
            if (state_.cut_pending())
            {
                return 0;
            }
            if (simulated_ && wait && !state_.pending.empty())
            {
                const auto pick = static_cast<std::size_t>(state_.next() % state_.pending.size());
                const auto [owner, r] = state_.pending[pick];
                state_.pending[pick] = state_.pending.back();
                state_.pending.pop_back();
                if (!static_cast<local_queue*>(owner)->run(*r))
                {
                    return 0;
                }
                try
                {
                    state_.trace.push_back(static_cast<local_queue*>(owner)->event(true, *r));
                }
                catch (...)
                {
                    state_.record(std::current_exception());
                    return 0;
                }
                done.push(*r);
            }
            else
            {
                done = std::exchange(done_, {});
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
        done_ = {};
        std::erase_if(state_.pending, [&](const auto& p) { return p.first == this; });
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
    request_list done_; // inline: executed, waiting for reap
};
} // namespace

engine::engine(backend kind, std::uint64_t seed, std::uint32_t depth)
    : kind_(kind)
    , state_(std::make_unique<shared_state>())
{
    require(depth > 0, errc::invalid, "a simulated queue depth is at least 1");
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
    std::unique_ptr<hosted_queue> q;
    if (kind_ == backend::threads || (kind_ == backend::automatic && device->independent_member_io()))
    {
        q = make_thread_queue(*state_, device, zoned);
    }
    else
    {
        q = std::make_unique<local_queue>(*state_, device, kind_ == backend::simulated);
    }
    return *entries_.emplace_back(entry{device, std::move(q)}).q;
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

void batch::add(queue& q, opcode op, std::uint64_t offset)
{
    require(!ran_, errc::invalid, "a batch runs once");
    auto& e = entries_.emplace_back();
    e.target = &q;
    e.r.op = op;
    e.r.offset = offset;
}

void batch::add_write(queue& q, std::uint64_t offset, std::span<const std::uint8_t> bytes, bool fua)
{
    add(q, opcode::write, offset);
    auto& r = entries_.back().r;
    r.fua = fua;
    // request::data is mutable because reads fill it; a queue only reads a write's buffer.
    r.data = {const_cast<std::uint8_t*>(bytes.data()), bytes.size()};
}

void batch::complete(request& r) noexcept
{
    auto& e = *static_cast<entry*>(r.context);
    e.completed = true;
    --e.owner->outstanding_;
}

// A recorded cut ends the batch; run() quiesces the engine before the exception leaves it.
void batch::rethrow_cut()
{
    if (auto cut = engine_.cut_pending() ? engine_.take_cut() : nullptr)
    {
        std::rethrow_exception(cut);
    }
}

void batch::wait()
{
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
        e.target->submit(e.r);
        e.target->reap(false);
        rethrow_cut();
        failed = std::ranges::any_of(entries_, [](const entry& x) { return x.completed && !x.r.result; });
    }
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
}

void batch::run()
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
        wait();
    }
    catch (...)
    {
        // Whatever ends the batch early, no backend may touch its requests afterwards.
        engine_.abandon_all();
        throw;
    }
    for (const auto& e : entries_)
    {
        if (!e.r.result)
        {
            throw error(e.r.result.code(), e.r.result.message());
        }
    }
}
} // namespace tau::shora::io
