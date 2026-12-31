#pragma once
#include <tau/shora/base/base.hpp>

#include <functional>
#include <memory>
#include <mutex>
#include <optional>

namespace tau::shora
{
// Ordinary reads, writes and FUA use the smaller limit on both views.
// Only contiguous zoned runs and their verification can use the larger one.
inline constexpr std::size_t member_transfer = 2_MiB;
inline constexpr std::size_t max_member_run = 64_MiB;

// Bytes the checkpoint store occupies at the start of every protected metadata
// device. Device adapters reject metadata reservations smaller than this.
inline constexpr std::size_t checkpoint_reservation_bytes = 2 * 256_KiB + 2 * 16_KiB;

// Non-overlapping intervals inside one measured regular-file data flush.
// An ordinary fsync can include writeback. Only an explicit diagnostic
// probe requests separate kernel page submission and waits.
struct flush_sample
{
    std::uint64_t lock_ns = 0, worker_ns = 0, prior_ns = 0, submit_ns = 0, wait_ns = 0, fsync_ns = 0;
    bool merged = false;
};

// All offsets here are bytes. Linux sector conversion belongs in the frontend.
class storage_device
{
    std::mutex writer_mutex_;
    std::weak_ptr<void> writer_;

public:
    virtual ~storage_device() = default;
    virtual const std::string& identity() const = 0;
    virtual std::uint64_t size() const = 0;
    virtual byte_buffer read(std::uint64_t offset, std::size_t length) const = 0;

    // Physical unit that a write may rewrite, even for a smaller transfer.
    // Unknown storage must not opt into sub-page log frames.
    virtual std::uint32_t physical_block_size() const
    {
        return 4096;
    }

    // Exact zero check, including unflushed bytes. Sparse adapters may skip
    // proven holes. The fallback validates all bytes in bounded transfers.
    virtual bool is_zero(std::uint64_t offset, std::uint64_t length) const;
    virtual void write(std::uint64_t offset, std::span<const std::uint8_t> data) = 0;
    virtual void flush() = 0;

    // Arbitrary ranges in bounded ordinary transfers. The caller owns the
    // publication barrier for writes.
    byte_buffer read_range(std::uint64_t offset, std::size_t length) const;
    void write_range(std::uint64_t offset, std::span<const std::uint8_t> bytes);

    virtual void measure_flush(flush_sample& /*sample*/)
    {
        flush();
    }

    virtual void write_durable(std::uint64_t offset, std::span<const std::uint8_t> bytes)
    {
        write(offset, bytes);
        flush();
    }

    // Forced unit access: completes only once this write is durable. Earlier cached
    // writes may or may not become durable with it; the default drains them all.
    virtual void write_fua(std::uint64_t offset, std::span<const std::uint8_t> bytes)
    {
        write_durable(offset, bytes);
    }

    // True when I/O to distinct members may run concurrently.
    virtual bool independent_member_io() const
    {
        return false;
    }

    // Equal nonnull tokens identify views whose flush drains all preceding writes on both.
    virtual const void* flush_domain() const
    {
        return nullptr;
    }

    virtual bool concurrent_reads() const
    {
        return false;
    }

    virtual bool write_enabled() const
    {
        return true;
    }

    // One checkpoint_store may own this opened device instance. OS-level fencing belongs
    // in real adapters; the lease prevents accidental same-process writers.
    std::shared_ptr<void> try_acquire_writer()
    {
        std::scoped_lock lock(writer_mutex_);
        if (!write_enabled() || !writer_.expired())
        {
            return {};
        }
        auto token = std::make_shared<int>(0);
        writer_ = token;
        return token;
    }
};

// Descriptor-level access for an asynchronous backend (io_uring, RFC 0023 7.2). Adapters with a file
// descriptor implement it beside storage_device. The backend checks each request with begin_*, which
// throws error when the device refuses it (nothing is submitted then) and otherwise returns the file
// offset to submit at; it reports the outcome with end_*. A request whose buffer, offset or length is
// not aligned to alignment() takes the synchronous storage_device path instead.
class direct_access
{
public:
    static constexpr std::uint32_t no_band = UINT32_MAX;

    direct_access() = default;
    direct_access(const direct_access&) = delete;
    direct_access& operator=(const direct_access&) = delete;
    direct_access(direct_access&&) = delete;
    direct_access& operator=(direct_access&&) = delete;

    virtual int descriptor() const = 0;
    virtual std::uint32_t alignment() const = 0;

    // The band whose writes must reach the device in submission order, or no_band. On a zoned device
    // the band is the zone index, which zone operations share.
    virtual std::uint32_t write_band(std::uint64_t offset) const = 0;

    virtual std::uint64_t begin_read(std::uint64_t offset, std::size_t length) const = 0;
    // For a sequential zone, checks the write against the band's submitted write pointer and advances it.
    virtual std::uint64_t begin_write(std::uint64_t offset, std::size_t length) = 0;
    // A failed or short write invalidates what the device trusted about the band.
    virtual void end_write(std::uint64_t offset, bool ok) noexcept = 0;
    // Returns a token for end_flush.
    virtual std::uint64_t begin_flush() = 0;
    virtual void end_flush(std::uint64_t token, bool ok) noexcept = 0;

protected:
    ~direct_access() = default;
};

struct media_image
{
    std::string identity;
    byte_buffer bytes;
    bool online = true;

    media_image(std::string id, std::size_t size)
        : identity(std::move(id))
        , bytes(size)
    {
    }
};

struct power_cut_event : std::runtime_error
{
    power_cut_event()
        : std::runtime_error("injected power cut")
    {
    }
};
enum class fault_kind
{
    crash_before,
    crash_after,
    torn,
    dropped,
    io_error
};

// What a simulated power cut keeps from a device's volatile write cache. Cached
// writes are considered in submission order, so a later write wins an overlap.
enum class power_cut_policy : std::uint8_t
{
    drop_all,     // nothing cached survives (the default)
    persist_all,  // every cached write survives
    prefix,       // a seeded prefix survives; the next write may be torn at a 512-byte boundary
    random_subset // each cached write survives or vanishes independently (seeded)
};

struct fault_plan
{
    std::size_t event = 0;
    fault_kind fault = fault_kind::crash_before;
    std::size_t tear_bytes = 7;
};

// A shared scheduler gives all members one deterministic event order. Its mutex serializes every
// operation of the simulated devices that share it, so the array's threads may call them concurrently
// (S1-11); a test holds it to take a consistent image of all of them at once.
struct simulation_scheduler
{
    std::recursive_mutex mutex;
    std::size_t events = 0;
    std::optional<fault_plan> plan;
    std::vector<std::string> trace;
    std::optional<fault_plan> next(const std::string& operation);
};

class memory_device final : public storage_device
{
    struct pending_write
    {
        std::uint64_t offset;
        byte_buffer bytes;
    };

    std::shared_ptr<media_image> media_;
    std::shared_ptr<simulation_scheduler> scheduler_;
    std::uint32_t physical_block_size_;
    std::vector<pending_write> pending_;
    // Offsets of writes that left the cache only partially since the last completed
    // flush or power cut.
    std::vector<std::uint64_t> torn_;
    bool last_completed_ = false;
    void check(std::uint64_t offset, std::size_t length) const;
    void discard_cached(std::uint64_t offset, std::size_t length);

public:
    memory_device(
        std::shared_ptr<media_image> media,
        std::shared_ptr<simulation_scheduler> scheduler,
        std::uint32_t physical_block_size = 512
    );
    const std::string& identity() const override;
    std::uint64_t size() const override;
    byte_buffer read(std::uint64_t offset, std::size_t length) const override;
    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;

    std::uint32_t physical_block_size() const override
    {
        return physical_block_size_;
    }

    // Persists only this write. Older cached bytes in its range are superseded.
    void write_fua(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    void flush() override;
    // Persistence before a barrier can occur in any order; barriers drain all.
    void persist_pending(std::size_t index, std::size_t prefix = SIZE_MAX);

    // True when the latest write or write_fua reached the cache (or, for FUA, the
    // media) in full, even if a power-cut fault was raised after it.
    bool last_write_completed() const
    {
        return last_completed_;
    }

    // Offsets of cached writes and of writes torn since the last completed flush.
    std::vector<std::uint64_t> unpersisted() const;
    // Applies to `target`, a copy of this device's media, what a power cut with this
    // policy and seed keeps, without changing the device. Returns unpersisted() minus
    // the writes the cut persisted completely.
    std::vector<std::uint64_t> cut_into(media_image& target, power_cut_policy policy, std::uint64_t seed) const;
    std::shared_ptr<media_image> crash_image(power_cut_policy policy, std::uint64_t seed) const;
    // Loses the cache as cut_into describes, on this device's own media.
    std::vector<std::uint64_t> power_cut(power_cut_policy policy = power_cut_policy::drop_all, std::uint64_t seed = 0);
};

void save_media(const media_image& media, const std::string& path);
std::shared_ptr<media_image> load_media(const std::string& path);

enum class zone_state : std::uint8_t
{
    empty,
    implicit_open,
    explicit_open,
    closed,
    full
};
enum class zone_op
{
    open,
    close,
    finish,
    reset
};

struct device_geometry
{
    std::uint32_t block_size = 512;
    std::uint64_t zone_blocks = 32;
    std::uint64_t capacity_blocks = 28;
    std::uint32_t max_open = 4;
    std::uint32_t max_active = 8;
    void validate() const;
};

struct zone_descriptor
{
    std::uint64_t generation = 0;
    std::uint64_t wp = 0;
    zone_state state = zone_state::empty;
    byte_buffer data;
};

void zone_write(
    zone_descriptor& zone,
    const device_geometry& g,
    std::uint64_t block,
    std::span<const std::uint8_t> data
);
void zone_manage(zone_descriptor& zone, const device_geometry& g, zone_op op);
void check_zone_limits(std::span<const zone_descriptor> zones, const device_geometry& g);
} // namespace tau::shora
