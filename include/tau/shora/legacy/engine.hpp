#pragma once
#include <tau/shora/meta/checkpoint_store.hpp>
#include <mutex>

namespace tau::shora {
enum class VolumeMode : std::uint8_t { zoned, conventional };
struct BlockRecord { std::uint64_t lba = 0; Bytes data; };
struct Volume {
    std::string id;
    VolumeMode mode = VolumeMode::zoned;
    std::vector<std::uint32_t> extents;
    std::vector<BlockRecord> log;
    std::map<std::uint64_t, Bytes> base;
};
enum class JobKind : std::uint8_t { scrub, rebalance };
struct Job {
    JobKind kind = JobKind::scrub;
    std::string volume;
    std::uint32_t progress = 0;
    bool paused = false;
    bool complete = false;
};
struct PoolState {
    Geometry geometry;
    std::vector<Zone> zones;
    std::map<std::string, Volume> volumes;
    std::optional<Job> job;
};
// Synchronous single-writer prototype. Every public mutation is serialized and
// durably published before return. No physical-device frontend is attached.
class Engine {
public:
    Engine(Store store, Geometry geometry, std::uint32_t zones);
    explicit Engine(Store recovered);
    void create_volume(const std::string& id, VolumeMode mode, std::uint32_t zones);
    void grow_pool(std::uint32_t zones);
    void grow_volume(const std::string& id, std::uint32_t zones);
    std::uint64_t append(const std::string& id, std::uint32_t zone, std::span<const std::uint8_t> data);
    void write(const std::string& id, std::uint64_t lba, std::span<const std::uint8_t> data);
    Bytes read(const std::string& id, std::uint64_t lba, std::uint32_t blocks) const;
    void manage(const std::string& id, std::uint32_t zone, ZoneOp op);
    void discard(const std::string& id, std::uint64_t lba, std::uint32_t blocks);
    void write_zeroes(const std::string& id, std::uint64_t lba, std::uint32_t blocks);
    void destage(const std::string& id, std::uint32_t records);
    void gc(const std::string& id);
    void flush() const;
    void start_job(JobKind kind, const std::string& volume);
    void pause_job(bool paused);
    void cancel_job();
    bool step_job();
    PoolState state() const;
    bool writable() const;
    void set_cache_capacity(std::size_t blocks);
    void drop_cache();
    static constexpr std::size_t log_limit = 32;
private:
    Store store_;
    PoolState state_;
    mutable std::mutex mutex_;
    mutable std::map<std::pair<std::string, std::uint64_t>, Bytes> cache_;
    std::size_t cache_capacity_ = 0;
    void publish(PoolState state);
    static Bytes encode(const PoolState& state);
    static PoolState decode(const Bytes& bytes);
    static void validate(const PoolState& state);
    static std::vector<std::uint32_t> allocate(const PoolState& state, std::uint32_t count);
    static Volume& volume(PoolState& state, const std::string& id);
    static const Volume& volume(const PoolState& state, const std::string& id);
    static std::uint64_t capacity(const PoolState& state, const Volume& volume);
    static void compact(Volume& volume);
};
}
