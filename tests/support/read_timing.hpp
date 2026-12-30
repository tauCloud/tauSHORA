#pragma once
#include <tau/shora/device/timed_device.hpp>

namespace tau::shora::test
{
constexpr std::uint64_t turn_ns = 60'000'000'000ULL / 7200;

// Assumptions for a 14 TB SMR member. Keep the fixed-seek model for
// backwards motion and switches between conventional and zoned regions.
constexpr timing_parameters scan_disk(
    std::uint64_t rate = 225_MiB,
    std::uint64_t short_seek_ns = 1'500'000,
    std::uint64_t settle_ns = 500'000
)
{
    return {.transfer_bytes_per_second = rate, .forward_read_ns = short_seek_ns + settle_ns + turn_ns / 2};
}
} // namespace tau::shora::test
