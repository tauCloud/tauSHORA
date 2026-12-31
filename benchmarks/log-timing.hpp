#pragma once
#include <tau/shora/device/timed_device.hpp>

namespace tau::shora::test
{
// Use the same drive for reads, queued streaming and the mounted worker.
constexpr timing_parameters log_member(bool realtime)
{
    return {
        .transfer_bytes_per_second = 250_MiB,
        .seek_ns = 10'000'000,
        .rotation_ns = 8'333'333,
        .command_ns = 100'000,
        .zone_management_ns = 8'333'333,
        .queued_write_bytes = 16_MiB,
        .realtime = realtime,
        .flush_ns = 14'000'000
    };
}

constexpr timing_parameters log_leg{
    .transfer_bytes_per_second = 2_GiB,
    .seek_ns = 0,
    .rotation_ns = 50'000,
    .command_ns = 5'000,
    .realtime = true
};
} // namespace tau::shora::test
