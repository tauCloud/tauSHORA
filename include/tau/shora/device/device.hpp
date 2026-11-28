#pragma once
#include <tau/shora/base/base.hpp>
#include <functional>
#include <memory>
#include <optional>
#include <mutex>

namespace tau::shora {
// All offsets here are bytes. Linux sector conversion belongs in the frontend.
class Device {
    std::mutex writer_mutex_;
    std::weak_ptr<void> writer_;
public:
    virtual ~Device() = default;
    virtual const std::string& identity() const = 0;
    virtual std::uint64_t size() const = 0;
    virtual Bytes read(std::uint64_t offset, std::size_t length) const = 0;
    virtual void write(std::uint64_t offset, std::span<const std::uint8_t> data) = 0;
    virtual void flush() = 0;
    virtual void write_durable(std::uint64_t offset, std::span<const std::uint8_t> bytes) { write(offset, bytes); flush(); }
    // True when I/O to distinct members may run concurrently.
    virtual bool independent_member_io() const { return false; }
    // Equal nonnull tokens identify views whose flush drains all preceding writes on both.
    virtual const void* flush_domain() const { return nullptr; }
    virtual bool concurrent_reads() const { return false; }
    virtual bool write_enabled() const { return true; }
    // One Store may own this opened device instance. OS-level fencing belongs
    // in real adapters; the lease prevents accidental same-process writers.
    std::shared_ptr<void> try_acquire_writer() {
        std::lock_guard lock(writer_mutex_);
        if (!write_enabled() || !writer_.expired()) return {};
        auto token = std::make_shared<int>(0); writer_ = token; return token;
    }
};
struct Media {
    std::string identity;
    Bytes bytes;
    bool online = true;
    Media(std::string id, std::size_t size) : identity(std::move(id)), bytes(size) {}
};
struct PowerCut : std::runtime_error { PowerCut() : std::runtime_error("injected power cut") {} };
enum class Fault { crash_before, crash_after, torn, dropped, io_error };
struct FaultPlan {
    std::size_t event = 0;
    Fault fault = Fault::crash_before;
    std::size_t tear_bytes = 7;
};
// A shared scheduler gives all members one deterministic event order.
struct Scheduler {
    std::size_t events = 0;
    std::optional<FaultPlan> plan;
    std::vector<std::string> trace;
    std::optional<FaultPlan> next(const std::string& operation);
};
class MemoryDevice final : public Device {
    struct Pending { std::uint64_t offset; Bytes bytes; };
    std::shared_ptr<Media> media_;
    std::shared_ptr<Scheduler> scheduler_;
    std::vector<Pending> pending_;
    void check(std::uint64_t offset, std::size_t length) const;
public:
    MemoryDevice(std::shared_ptr<Media> media, std::shared_ptr<Scheduler> scheduler);
    const std::string& identity() const override;
    std::uint64_t size() const override;
    Bytes read(std::uint64_t offset, std::size_t length) const override;
    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    void flush() override;
    // Persistence before a barrier can occur in any order; barriers drain all.
    void persist_pending(std::size_t index, std::size_t prefix = SIZE_MAX);
    void power_cut();
};
void save_media(const Media& media, const std::string& path);
std::shared_ptr<Media> load_media(const std::string& path);

enum class ZoneState : std::uint8_t { empty, implicit_open, explicit_open, closed, full };
enum class ZoneOp { open, close, finish, reset };
struct Geometry {
    std::uint32_t block_size = 512;
    std::uint64_t zone_blocks = 32;
    std::uint64_t capacity_blocks = 28;
    std::uint32_t max_open = 4;
    std::uint32_t max_active = 8;
    void validate() const;
};
struct Zone {
    std::uint64_t generation = 0;
    std::uint64_t wp = 0;
    ZoneState state = ZoneState::empty;
    Bytes data;
};
void zone_write(Zone& zone, const Geometry& g, std::uint64_t block, std::span<const std::uint8_t> data);
void zone_manage(Zone& zone, const Geometry& g, ZoneOp op);
void check_zone_limits(std::span<const Zone> zones, const Geometry& g);
}
