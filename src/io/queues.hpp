#pragma once
// Backends private to the io module (RFC 0023 7.2); engine creates them.
#include <tau/shora/io/engine.hpp>

namespace tau::shora::io
{
// The token flush_domain() reports for `device`: its own when it has one, else the device itself.
inline const void* device_flush_domain(const storage_device& device)
{
    const void* domain = device.flush_domain();
    return domain != nullptr ? domain : &device;
}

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

    // Guards everything below; inline and simulated queues execute under it.
    std::mutex mutex;
    std::uint64_t random = 0;
    std::uint32_t depth = 0;
    std::vector<std::pair<hosted_queue*, request*>> pending; // simulated, submitted and not executed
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
} // namespace tau::shora::io
