#pragma once
#include <tau/shora/device/device.hpp>

#include <algorithm>
#include <future>

namespace tau::shora
{
// A returned phase has joined every device, including when a worker throws.
template <class D, class F>
void member_phase(const std::vector<std::shared_ptr<D>>& devices, F operation)
{
    const bool parallel =
        std::all_of(devices.begin(), devices.end(), [](const auto& dev) { return dev->independent_member_io(); });
    if (!parallel || devices.size() < 2)
    {
        for (std::size_t i = 0; i < devices.size(); ++i)
        {
            operation(*devices[i], i);
        }
        return;
    }
    std::vector<std::future<void>> workers;
    workers.reserve(devices.size() - 1);
    for (std::size_t i = 1; i < devices.size(); ++i)
    {
        workers.push_back(std::async(std::launch::async, [&, i] { operation(*devices[i], i); }));
    }
    operation(*devices.front(), 0);
    for (auto& worker : workers)
    {
        worker.get();
    }
}
} // namespace tau::shora
