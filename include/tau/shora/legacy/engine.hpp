#pragma once
#include <tau/shora/meta/checkpoint_store.hpp>

#include <mutex>

namespace tau::shora
{
enum class volume_mode : std::uint8_t
{
    zoned,
    conventional
};

struct block_record
{
    std::uint64_t lba = 0;
    byte_buffer data;
};

struct legacy_volume
{
    std::string id;
    volume_mode mode = volume_mode::zoned;
    std::vector<std::uint32_t> extents;
    std::vector<block_record> log;
    std::map<std::uint64_t, byte_buffer> base;
};
enum class legacy_job_kind : std::uint8_t
{
    scrub,
    rebalance
};

struct legacy_job
{
    legacy_job_kind kind = legacy_job_kind::scrub;
    std::string volume;
    std::uint32_t progress = 0;
    bool paused = false;
    bool complete = false;
};

struct legacy_pool_state
{
    device_geometry geometry;
    std::vector<zone_descriptor> zones;
    std::map<std::string, legacy_volume> volumes;
    std::optional<legacy_job> job;
};

// Synchronous single-writer prototype. Every public mutation is serialized and
// durably published before return. No physical-device frontend is attached.
class legacy_engine
{
public:
    legacy_engine(checkpoint_store store, device_geometry geometry, std::uint32_t zones);
    explicit legacy_engine(checkpoint_store recovered);
    void create_volume(const std::string& id, volume_mode mode, std::uint32_t zones);
    void grow_pool(std::uint32_t zones);
    void grow_volume(const std::string& id, std::uint32_t zones);
    std::uint64_t append(const std::string& id, std::uint32_t zone, std::span<const std::uint8_t> data);
    void write(const std::string& id, std::uint64_t lba, std::span<const std::uint8_t> data);
    byte_buffer read(const std::string& id, std::uint64_t lba, std::uint32_t blocks) const;
    void manage(const std::string& id, std::uint32_t zone, zone_op op);
    void discard(const std::string& id, std::uint64_t lba, std::uint32_t blocks);
    void write_zeroes(const std::string& id, std::uint64_t lba, std::uint32_t blocks);
    void destage(const std::string& id, std::uint32_t records);
    void gc(const std::string& id);
    void flush() const;
    void start_job(legacy_job_kind kind, const std::string& volume);
    void pause_job(bool paused);
    void cancel_job();
    bool step_job();
    legacy_pool_state state() const;
    bool writable() const;
    void set_cache_capacity(std::size_t blocks);
    void drop_cache();
    static constexpr std::size_t log_limit = 32;

private:
    checkpoint_store store_;
    legacy_pool_state state_;
    mutable std::mutex mutex_;
    mutable std::map<std::pair<std::string, std::uint64_t>, byte_buffer> cache_;
    std::size_t cache_capacity_ = 0;
    void publish(legacy_pool_state state);
    static byte_buffer encode(const legacy_pool_state& state);
    static legacy_pool_state decode(const byte_buffer& bytes);
    static void validate(const legacy_pool_state& state);
    static std::vector<std::uint32_t> allocate(const legacy_pool_state& state, std::uint32_t count);
    static legacy_volume& volume(legacy_pool_state& state, const std::string& id);
    static const legacy_volume& volume(const legacy_pool_state& state, const std::string& id);
    static std::uint64_t capacity(const legacy_pool_state& state, const legacy_volume& volume);
    static void compact(legacy_volume& volume);
};
} // namespace tau::shora
