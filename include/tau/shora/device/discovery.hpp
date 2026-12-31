#pragma once
#include <cstdint>
#include <string>

namespace tau::shora
{
// All discovery is read-only. An empty device path uses sysfs only.
std::uint32_t backing_block_size(
    std::uint32_t device_major,
    std::uint32_t device_minor,
    const std::string& sysfs = "/sys/dev/block"
);
std::string inventory_json(const std::string& sysfs = "/sys/class/block");
std::string report_device_json(const std::string& path);
} // namespace tau::shora
