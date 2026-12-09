#pragma once
#include <tau/shora/base/base.hpp>

#include <functional>
#include <memory>
#include <mutex>
#include <optional>

namespace tau::shora
{
// Bytes the checkpoint store occupies at the start of every protected metadata
// device. Device adapters reject metadata reservations smaller than this.
inline constexpr std::size_t checkpoint_reservation_bytes = 2 * 256_KiB + 2 * 16_KiB;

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
    virtual void write(std::uint64_t offset, std::span<const std::uint8_t> data) = 0;
    virtual void flush() = 0;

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

// A shared scheduler gives all members one deterministic event order.
struct simulation_scheduler
{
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
    std::vector<pending_write> pending_;
    // Offsets of writes that left the cache only partially since the last completed
    // flush or power cut.
    std::vector<std::uint64_t> torn_;
    bool last_completed_ = false;
    void check(std::uint64_t offset, std::size_t length) const;
    void discard_cached(std::uint64_t offset, std::size_t length);

public:
    memory_device(std::shared_ptr<media_image> media, std::shared_ptr<simulation_scheduler> scheduler);
    const std::string& identity() const override;
    std::uint64_t size() const override;
    byte_buffer read(std::uint64_t offset, std::size_t length) const override;
    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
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
