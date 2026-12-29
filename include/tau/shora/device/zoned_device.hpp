#pragma once
#include <tau/shora/device/device.hpp>

#include <map>

namespace tau::shora
{
// Physical offsets and write pointers use bytes. A physical reset does not
// promise zero-filled media, and a reported pointer does not prove data durability.
struct physical_zone
{
    std::uint64_t wp = 0; // Relative to this zone's start.
    zone_state state = zone_state::empty;
};

// Transient, per-band reduction of the physical inventory. Each member
// contributes its presence and, if open, its own bit for CLOSE.
struct reclaim_observation
{
    bool present = false;
    std::uint16_t open = 0;

    void merge(physical_zone zone, std::uint16_t bit)
    {
        present |= zone.wp || zone.state != zone_state::empty;
        if (zone.state == zone_state::implicit_open || zone.state == zone_state::explicit_open)
        {
            open |= bit;
        }
    }
};

struct physical_geometry
{
    std::uint32_t block_size = 512;
    std::uint64_t zone_blocks = 128;
    std::uint64_t capacity_blocks = 120;
    std::uint32_t max_open = 4;
    std::uint32_t max_active = 8;
    void validate() const;
};

class zoned_device : public storage_device
{
public:
    // Can a dedicated reset queue operate on a quarantined zone while the
    // primary queue performs I/O (including flush) on other zones?
    virtual bool concurrent_reset() const noexcept
    {
        return false;
    }

    // Largest contiguous write to queue within a single zone. A larger value opts
    // both write_run() and descriptor writes into runs beyond the normal 2 MiB.
    // A power of two, at least 2 MiB. Ordinary write() keeps its original limit.
    virtual std::size_t queued_write_bytes() const noexcept
    {
        return member_transfer;
    }

    // Contiguous member data for one zone. Verification precedes publication
    // of the new array root, including when a barrier is shared with metadata.
    virtual void write_run(std::uint64_t offset, std::span<const std::uint8_t> bytes, bool durable);
    virtual void verify_run(std::uint64_t offset, std::span<const std::uint8_t> expected) const;
    virtual const physical_geometry& geometry() const = 0;
    virtual std::vector<physical_zone> report_zones() const = 0;
    virtual physical_zone report_zone(std::uint32_t index) const;
    // Physical zones requiring ownership/resource reconciliation, indexed by band.
    virtual std::map<std::uint32_t, physical_zone> nonempty_zones() const;
    // Merge this member's current inventory into the requested physical
    // prefix. Backends with a trusted inventory must use the same snapshot
    // source as nonempty_zones(), including submitted writes.
    virtual void merge_inventory(std::span<reclaim_observation> bands, std::uint16_t bit) const;
    virtual void manage_zone(std::uint32_t zone, zone_op operation) = 0;

    // The caller owns every band exclusively through completion.
    virtual void reset_zones(std::span<const std::uint32_t> zones)
    {
        for (auto zone : zones)
        {
            manage_zone(zone, zone_op::reset);
        }
    }
};

struct zoned_media_image
{
    std::shared_ptr<media_image> data;
    physical_geometry geometry;
    std::vector<physical_zone> zones;
    zoned_media_image(std::string identity, physical_geometry geometry, std::uint32_t count);
    // Copies the durable image deeply; simulator tests fork media this way.
    zoned_media_image(const zoned_media_image& other);
    zoned_media_image(zoned_media_image&&) = default;
    zoned_media_image& operator=(const zoned_media_image&) = delete;
    zoned_media_image& operator=(zoned_media_image&&) = default;
    ~zoned_media_image() = default;
};

// Separate durable device write pointers from cached data writes. Pointer
// persistence is an independently faultable event before each data command.
class memory_zoned_device final : public zoned_device
{
public:
    // When a zone's write pointer becomes durable relative to its cached data.
    enum class pointer_model : std::uint8_t
    {
        // The pointer persists when a write is submitted and may lead the durable data.
        durable_at_submit,
        // The durable pointer ends at the longest prefix of the zone's writes whose data
        // is fully durable. Zone commands themselves persist at submit.
        follows_data
    };

    memory_zoned_device(
        std::shared_ptr<zoned_media_image> media,
        std::shared_ptr<simulation_scheduler> scheduler,
        pointer_model pointers = pointer_model::durable_at_submit
    );
    const std::string& identity() const override;
    std::uint64_t size() const override;
    byte_buffer read(std::uint64_t offset, std::size_t length) const override;
    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    void write_fua(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    void flush() override;
    const physical_geometry& geometry() const override;
    std::vector<physical_zone> report_zones() const override;
    void manage_zone(std::uint32_t index, zone_op operation) override;
    void persist_pending(std::size_t index, std::size_t prefix = SIZE_MAX);
    // The durable image a power cut with this policy and seed leaves; the device is unchanged.
    std::shared_ptr<zoned_media_image> crash_image(power_cut_policy policy, std::uint64_t seed) const;
    // Loses the cache on this device's own media and restarts from what survived.
    void power_cut(power_cut_policy policy = power_cut_policy::drop_all, std::uint64_t seed = 0);

    pointer_model pointers() const
    {
        return pointers_;
    }

private:
    std::shared_ptr<zoned_media_image> media_;
    std::shared_ptr<simulation_scheduler> scheduler_;
    memory_device data_;
    pointer_model pointers_;
    // follows_data: the pointers the device reports, ahead of media_->zones, and the
    // offsets of writes that never fully reached the cache after their pointer moved.
    // Writes and open/close update media_->zones in O(1); flushes, retiring commands
    // and faults recompute it from the cache (settle).
    std::vector<physical_zone> live_;
    std::vector<std::uint64_t> failed_;
    std::vector<physical_zone>& zones();
    const std::vector<physical_zone>& zones() const;
    std::vector<physical_zone> durable_zones(std::vector<std::uint64_t> unpersisted) const;
    void settle();
    void submit(std::uint64_t offset, std::span<const std::uint8_t> bytes, bool fua);
    void check_online() const;
    void publish_pointer(std::uint32_t zone, physical_zone next, const char* operation);
    void check_limits(std::uint32_t zone, physical_zone next) const;
};
} // namespace tau::shora
