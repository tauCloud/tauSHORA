// Single-threaded admission probe. Keep the allocation hooks in their
// own executable so they cannot affect the throughput comparison.
#include "fair_requests.hpp"

#include <cstdlib>
#include <iostream>
#include <new>

namespace
{
thread_local std::size_t allocations, requested;
} // namespace

void* operator new(std::size_t bytes)
{
    if (void* p = std::malloc(bytes ? bytes : 1))
    {
        ++allocations;
        requested += bytes;
        return p;
    }
    throw std::bad_alloc();
}

void operator delete(void* p) noexcept
{
    std::free(p);
}

void operator delete(void* p, std::size_t) noexcept
{
    std::free(p);
}

int main()
{
    using tau::shora::cli::fair_requests;

    struct owner
    {
        std::mutex guard;

        std::unique_lock<std::mutex> acquire()
        {
            return std::unique_lock(guard);
        }
    } fs;

    constexpr auto count = 1'000'000;
    auto running = [] { return false; };
    std::cout << "grace_ms,requests,allocations,requested_bytes\n";
    for (auto grace : {std::chrono::milliseconds{}, fair_requests::poll})
    {
        fair_requests gate(grace);
        gate.acquire(fs, running).unlock();
        allocations = requested = 0;
        for (int i = 0; i < count; ++i)
        {
            auto guard = gate.acquire(fs, running);
            if (!guard.owns_lock())
            {
                return 1;
            }
        }
        const auto calls = allocations;
        const auto bytes = requested;
        if (gate.pending() || gate.passes() || gate.peak() != 1)
        {
            return 1;
        }
        std::cout << grace.count() << ',' << count << ',' << calls << ',' << bytes << '\n';
    }
}
