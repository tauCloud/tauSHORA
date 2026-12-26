#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string_view>
#include <utility>

namespace tau::shora
{
// Physical attempts, after alignment and admission. A durable write uses
// the *_fua bucket for RWF_DSYNC. A synchronous EOPNOTSUPP fallback records
// that failed attempt and then a separate ordinary write and flush.
enum class member_io_op : std::uint8_t
{
    data_read,
    data_write,
    data_fua,
    metadata_read,
    metadata_write,
    metadata_fua,
    flush,
    zone_report,
    zone_open,
    zone_close,
    zone_finish,
    zone_reset,
    count
};

inline constexpr auto member_io_names = std::to_array<std::string_view>(
    {"data_read",
     "data_write",
     "data_fua",
     "metadata_read",
     "metadata_write",
     "metadata_fua",
     "flush",
     "zone_report",
     "zone_open",
     "zone_close",
     "zone_finish",
     "zone_reset"}
);
static_assert(member_io_names.size() == static_cast<std::size_t>(member_io_op::count));

struct member_io_stats
{
    // calls and times include failures. Partition requested transfer bytes
    // by outcome. A short transfer counts its entire request as failed.
    // Flushes and zone commands have no transfer bytes.
    std::uint64_t calls = 0, failures = 0, bytes = 0, failed_bytes = 0, total_ns = 0, max_ns = 0;
};

using member_io_snapshot = std::array<member_io_stats, member_io_names.size()>;

// One instance shared by both views of a physical member. Snapshot and
// updates hold only this private lock while copying/updating plain numbers.
// Enabling or disabling does not reset lifetime counters or peaks. A started
// measurement completes even if the switch changes in flight.
class member_io_timing
{
public:
    void enable(bool enabled = true) noexcept
    {
        enabled_.store(enabled, std::memory_order_relaxed);
    }

    bool enabled() const noexcept
    {
        return enabled_.load(std::memory_order_relaxed);
    }

    member_io_snapshot snapshot() const
    {
        const std::scoped_lock lock(mutex_);
        return counters_;
    }

private:
    friend class member_io_timer;

    void record(member_io_op op, std::uint64_t length, bool ok, std::uint64_t ns) noexcept
    {
        const std::scoped_lock lock(mutex_);
        auto& s = counters_[static_cast<std::size_t>(op)];
        ++s.calls;
        s.failures += !ok;
        (ok ? s.bytes : s.failed_bytes) += length;
        s.total_ns += ns;
        s.max_ns = std::max(s.max_ns, ns);
    }

    std::atomic<bool> enabled_{false};
    mutable std::mutex mutex_;
    member_io_snapshot counters_{};
};

// Optional capability of a descriptor adapter. Queues discover this once.
// The device owns the returned reference for the queue's whole lifetime.
class member_io_source
{
public:
    virtual member_io_timing& io_timing() const noexcept = 0;

protected:
    ~member_io_source() = default;
};

struct member_io_view
{
    member_io_timing* timing = nullptr;
    bool metadata = false;

    member_io_op read() const noexcept
    {
        return metadata ? member_io_op::metadata_read : member_io_op::data_read;
    }

    member_io_op write(bool fua) const noexcept
    {
        if (metadata)
        {
            return fua ? member_io_op::metadata_fua : member_io_op::metadata_write;
        }
        return fua ? member_io_op::data_fua : member_io_op::data_write;
    }
};

// Start immediately before a syscall (including any EINTR retries) or
// once a prepared SQE has a slot. Stop on return or on CQE consumption.
// Neither path measures queue/admission time or the caller's reap delay.
// A request rejected before reaching either path contributes no sample.
class member_io_timer
{
    using clock = std::chrono::steady_clock;
    member_io_timing* timing_ = nullptr;
    clock::time_point start_{};

public:
    member_io_timer() = default;

    explicit member_io_timer(member_io_timing* timing) noexcept
    {
        if (timing && timing->enabled())
        {
            timing_ = timing;
            start_ = clock::now();
        }
    }

    void finish(member_io_op op, std::uint64_t requested, std::int64_t result) noexcept
    {
        if (!timing_ || op >= member_io_op::count)
        {
            return;
        }
        const auto saved = errno;
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - start_).count();
        timing_->record(op, requested, std::cmp_equal(requested, result), ns);
        timing_ = nullptr;
        errno = saved;
    }
};
} // namespace tau::shora
