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
inline constexpr std::size_t checkpoint_reservation_bytes = 2 * 256 * 1024 + 2 * 16 * 1024;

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
        std::lock_guard lock(writer_mutex_);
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
    void check(std::uint64_t offset, std::size_t length) const;

public:
    memory_device(std::shared_ptr<media_image> media, std::shared_ptr<simulation_scheduler> scheduler);
    const std::string& identity() const override;
    std::uint64_t size() const override;
    byte_buffer read(std::uint64_t offset, std::size_t length) const override;
    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    void flush() override;
    // Persistence before a barrier can occur in any order; barriers drain all.
    void persist_pending(std::size_t index, std::size_t prefix = SIZE_MAX);
    void power_cut();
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
