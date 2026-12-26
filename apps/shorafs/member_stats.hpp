#pragma once

#include <tau/shora/device/linux_zoned.hpp>
#include "request_stats.hpp"

#include <memory>
#include <sstream>
#include <vector>

namespace tau::shora::cli
{
// Physical input order remains stable across the mount. Never follow
// array roster changes or collect paths, labels or identifiers.
class member_stats
{
    std::vector<member_io_timing*> devices_;

public:
    // The mount's original device set outlives the admin and serve loop.
    void start(const std::vector<std::shared_ptr<zoned_device>>& devices)
    {
        devices_.reserve(devices.size());
        for (const auto& device : devices)
        {
            const auto* member = dynamic_cast<const linux_zoned_device*>(device.get());
            require(member != nullptr, errc::invalid, "member stats require Linux zoned devices");
            devices_.push_back(&member->io_timing());
        }
        for (auto* timing : devices_)
        {
            timing->enable();
        }
    }

    std::string json() const
    {
        std::ostringstream out;
        out << R"({"begin_ns":)" << monotonic_ns() << R"(,"inputs":[)";
        bool comma = false;
        for (const auto* device : devices_)
        {
            if (comma)
            {
                out << ',';
            }
            comma = true;
            out << '{';
            const auto ops = device->snapshot();
            for (std::size_t i = 0; i < ops.size(); ++i)
            {
                const auto& row = ops[i];
                if (i)
                {
                    out << ',';
                }
                out << '"' << member_io_names[i] << R"(":{"calls":)" << row.calls << R"(,"failures":)" << row.failures
                    << R"(,"bytes":)" << row.bytes << R"(,"failed_bytes":)" << row.failed_bytes << R"(,"total_ns":)"
                    << row.total_ns << R"(,"max_ns":)" << row.max_ns << '}';
            }
            out << '}';
        }
        out << R"(],"end_ns":)" << monotonic_ns() << '}';
        return out.str();
    }
};
} // namespace tau::shora::cli
