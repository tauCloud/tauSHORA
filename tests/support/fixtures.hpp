#pragma once
// Simulated arrays, pools and caches plus helpers shared by the test cases.
#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/block/block_volume.hpp>
#include <tau/shora/control/control.hpp>
#include <tau/shora/device/discovery.hpp>
#include <tau/shora/device/file_device.hpp>
#include <tau/shora/device/file_zoned.hpp>
#include <tau/shora/device/linux_zoned.hpp>
#include <tau/shora/device/zoned_device.hpp>
#include <tau/shora/frontend/dispatch.hpp>
#include <tau/shora/meta/paged_index.hpp>
#include <tau/shora/pool/pool.hpp>
#include "../../apps/lab/pool_zone_budget.hpp"
#include "../../apps/lab/ublk_pending.hpp"
#include "../../apps/lab/ublk_read_workers.hpp"
#include "harness.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <random>
#include <set>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

namespace tau::shora::test
{
// Seed of one simulated device within a rig fork; streams keep metadata and data apart.
inline std::uint64_t device_seed(std::uint64_t seed, std::uint64_t stream, std::uint64_t index)
{
    return seed * 0x10000 + stream * 0x1000 + index;
}

struct test_rig
{
    raid_config config;
    std::vector<std::shared_ptr<media_image>> media;
    std::shared_ptr<simulation_scheduler> scheduler = std::make_shared<simulation_scheduler>();
    std::vector<std::shared_ptr<storage_device>> devices;
    // The live simulated device of each member, null while the member is missing.
    std::vector<std::shared_ptr<memory_device>> simulated;

    explicit test_rig(raid_config c, std::size_t bytes = checkpoint_store::media_size)
        : config(c)
    {
        for (std::uint32_t i = 0; i < c.members; ++i)
        {
            media.push_back(std::make_shared<media_image>("disk-" + std::to_string(i), bytes));
        }
        restart();
    }

    // Copies only the durable images: a power cut with power_cut_policy::drop_all.
    test_rig(const test_rig& other)
        : config(other.config)
    {
        for (const auto& m : other.media)
        {
            media.push_back(std::make_shared<media_image>(*m));
        }
        restart();
    }

    test_rig(test_rig&&) = default;
    test_rig& operator=(const test_rig&) = default;
    test_rig& operator=(test_rig&&) = default;
    ~test_rig() = default;

    void restart(const std::set<std::uint32_t>& missing = {})
    {
        devices.clear();
        simulated.assign(media.size(), nullptr);
        scheduler = std::make_shared<simulation_scheduler>();
        for (std::uint32_t i = 0; i < config.members; ++i)
        {
            if (!missing.contains(i))
            {
                simulated[i] = std::make_shared<memory_device>(media[i], scheduler);
                devices.push_back(simulated[i]);
            }
        }
    }

    // Replaces each member's image with what a power cut of `source`'s live device
    // leaves on disk, then restarts.
    void apply_cut(const test_rig& source, power_cut_policy policy, std::uint64_t seed, std::uint64_t stream = 0)
    {
        for (std::size_t i = 0; i < media.size(); ++i)
        {
            if (source.simulated.at(i))
            {
                media[i] = source.simulated[i]->crash_image(policy, device_seed(seed, stream, i));
            }
        }
        restart();
    }

    // A copy of this rig as a power cut with `policy` would leave it. The rig is unchanged.
    test_rig fork(power_cut_policy policy, std::uint64_t seed = 0) const
    {
        test_rig out(*this);
        out.apply_cut(*this, policy, seed);
        return out;
    }

    checkpoint_store create()
    {
        return checkpoint_store::create(devices, config, "test-pool");
    }
};

inline constexpr std::array<raid_config, 3> layouts{
    {{raid_layout::mirror, 2}, {raid_layout::raid5, 3}, {raid_layout::raid6, 4}}
};

struct temp_directory
{
    std::filesystem::path path;

    temp_directory()
    {
        std::string pattern = (std::filesystem::temp_directory_path() / "taushora-XXXXXX").string();
        auto* result = ::mkdtemp(pattern.data());
        if (!result)
        {
            throw std::runtime_error("mkdtemp failed");
        }
        path = result;
    }

    temp_directory(const temp_directory&) = delete;
    temp_directory& operator=(const temp_directory&) = delete;
    temp_directory(temp_directory&&) = delete;
    temp_directory& operator=(temp_directory&&) = delete;

    ~temp_directory()
    {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

inline std::vector<std::shared_ptr<media_image>> copy_images(const std::vector<std::shared_ptr<media_image>>& source)
{
    std::vector<std::shared_ptr<media_image>> out;
    out.reserve(source.size());
    for (const auto& image : source)
    {
        out.push_back(std::make_shared<media_image>(*image));
    }
    return out;
}

inline std::vector<std::shared_ptr<storage_device>> connect_images(
    const std::vector<std::shared_ptr<media_image>>& images,
    const std::shared_ptr<simulation_scheduler>& scheduler,
    const std::set<std::string>& missing = {}
)
{
    std::vector<std::shared_ptr<storage_device>> devices;
    for (const auto& image : images)
    {
        if (!missing.contains(image->identity))
        {
            devices.push_back(std::make_shared<memory_device>(image, scheduler));
        }
    }
    return devices;
}

inline void complete_maintenance(checkpoint_store& store, std::size_t chunk = 512)
{
    for (std::size_t steps = 0; store.maintenance(); ++steps)
    {
        check(steps < 1000, "rebuild must make bounded progress");
        store.step_maintenance(chunk);
    }
}

struct native_rig
{
    using pointer_model = memory_zoned_device::pointer_model;
    test_rig metadata;
    std::vector<std::shared_ptr<zoned_media_image>> media;
    std::vector<std::shared_ptr<zoned_device>> devices;
    pointer_model pointers = pointer_model::durable_at_submit;
    // The live simulated data device of each member, null while the member is missing.
    std::vector<std::shared_ptr<memory_zoned_device>> simulated;

    explicit native_rig(
        raid_config config,
        std::uint32_t sector = 512,
        std::uint32_t zones = 4,
        pointer_model model = pointer_model::durable_at_submit
    )
        : metadata(config, checkpoint_store::media_size + 12_MiB)
        , pointers(model)
    {
        for (std::uint32_t i = 0; i < config.members; ++i)
        {
            media.push_back(
                std::make_shared<zoned_media_image>(
                    "disk-" + std::to_string(i),
                    physical_geometry{sector, 32, 28, 2, 4},
                    zones
                )
            );
        }
        restart();
    }

    // Copies only the durable images: a power cut with power_cut_policy::drop_all.
    native_rig(const native_rig& other)
        : metadata(other.metadata)
        , pointers(other.pointers)
    {
        for (const auto& m : other.media)
        {
            media.push_back(std::make_shared<zoned_media_image>(*m));
        }
        restart();
    }

    native_rig(native_rig&&) = default;
    native_rig& operator=(const native_rig&) = default;
    native_rig& operator=(native_rig&&) = default;
    ~native_rig() = default;

    void restart(const std::set<std::uint32_t>& missing = {})
    {
        metadata.restart(missing);
        devices.clear();
        simulated.assign(media.size(), nullptr);
        for (std::uint32_t i = 0; i < media.size(); ++i)
        {
            if (!missing.contains(i))
            {
                simulated[i] = std::make_shared<memory_zoned_device>(media[i], metadata.scheduler, pointers);
                devices.push_back(simulated[i]);
            }
        }
    }

    // A copy of this rig as a power cut with `policy` would leave it, applied to every
    // live metadata and data device with its own seed. The rig is unchanged.
    native_rig fork(power_cut_policy policy, std::uint64_t seed = 0) const
    {
        native_rig out(*this);
        for (std::size_t i = 0; i < media.size(); ++i)
        {
            if (simulated[i])
            {
                out.media[i] = simulated[i]->crash_image(policy, device_seed(seed, 1, i));
            }
        }
        out.metadata.apply_cut(metadata, policy, seed);
        out.restart();
        return out;
    }
};

// The band of every zone in the state recovery would assemble from what the members hold durably:
// the durable checkpoint with every durable journal transaction replayed (RFC 0023 4.4, S1-8a1). A
// read-only assembly replays into RAM and writes nothing (J8); it reads the durable images through
// devices of its own, under the rig's simulator lock, so live devices on other threads wait meanwhile.
inline std::vector<std::uint32_t> durable_bands(const native_rig& rig)
{
    // The B1 audit calls this inside a device call of the audited array, which may hold that array's
    // locks; the array assembled here shares none of them. The one sanctioned suspension (R5).
    const lock_rank_suspension audit;
    const std::scoped_lock frozen(rig.metadata.scheduler->mutex);
    auto scheduler = std::make_shared<simulation_scheduler>();
    std::vector<std::shared_ptr<zoned_device>> data;
    data.reserve(rig.media.size());
    for (const auto& m : rig.media)
    {
        data.push_back(std::make_shared<memory_zoned_device>(m, scheduler));
    }
    const stripe_array replayed(checkpoint_store::assemble(connect_images(rig.metadata.media, scheduler), false), data);
    return replayed.zone_bands();
}

struct native_replacement_rig
{
    native_rig base;
    std::map<std::uint32_t, std::shared_ptr<media_image>> replacement_metadata;
    std::map<std::uint32_t, std::shared_ptr<zoned_media_image>> replacement_data;
    std::map<std::uint32_t, stripe_replacement> replacements;
    std::vector<std::shared_ptr<storage_device>> metadata;
    std::vector<std::shared_ptr<zoned_device>> data;

    explicit native_replacement_rig(native_rig source)
        : base(std::move(source))
    {
        for (std::uint32_t slot = 0; slot < base.metadata.config.parity(); ++slot)
        {
            auto id = "replacement-" + std::to_string(slot);
            replacement_metadata.emplace(
                slot,
                std::make_shared<media_image>(id, checkpoint_store::media_size + 12_MiB)
            );
            replacement_data.emplace(
                slot,
                std::make_shared<zoned_media_image>(
                    id,
                    base.media[slot]->geometry,
                    static_cast<std::uint32_t>(base.media[slot]->zones.size())
                )
            );
        }
        restart();
    }

    native_replacement_rig(const native_replacement_rig& source)
        : base(source.base)
    {
        for (const auto& [slot, media] : source.replacement_metadata)
        {
            replacement_metadata.emplace(slot, std::make_shared<media_image>(*media));
        }
        for (const auto& [slot, media] : source.replacement_data)
        {
            replacement_data.emplace(slot, std::make_shared<zoned_media_image>(*media));
        }
        restart();
    }

    native_replacement_rig(native_replacement_rig&&) = default;
    native_replacement_rig& operator=(const native_replacement_rig&) = default;
    native_replacement_rig& operator=(native_replacement_rig&&) = default;
    ~native_replacement_rig() = default;

    void restart(const std::set<std::string>& missing = {})
    {
        base.restart();
        metadata.clear();
        data.clear();
        replacements.clear();
        for (const auto& d : base.metadata.devices)
        {
            if (!missing.contains(d->identity()))
            {
                metadata.push_back(d);
            }
        }
        for (const auto& d : base.devices)
        {
            if (!missing.contains(d->identity()))
            {
                data.push_back(d);
            }
        }
        for (const auto& [slot, media] : replacement_metadata)
        {
            auto m = std::make_shared<memory_device>(media, base.metadata.scheduler);
            auto d = std::make_shared<memory_zoned_device>(replacement_data.at(slot), base.metadata.scheduler);
            replacements.emplace(slot, stripe_replacement{m, d});
            if (!missing.contains(media->identity))
            {
                metadata.push_back(m);
                data.push_back(d);
            }
        }
    }

    std::unique_ptr<stripe_array> open(bool repair_metadata = false)
    {
        auto store = checkpoint_store::assemble(metadata);
        if (repair_metadata && !store.maintenance() && !store.healthy())
        {
            store.begin_repair();
            complete_maintenance(store);
        }
        return std::make_unique<stripe_array>(std::move(store), data);
    }
};

inline void finish_native_rebuild(stripe_array& array)
{
    for (unsigned step = 0; step < 1000; ++step)
    {
        if (array.step_rebuild(1024))
        {
            return;
        }
    }
    throw std::runtime_error("native rebuild failed to terminate");
}

inline bool advance_native_rebuild(stripe_array& array)
{
    auto sequence = array.checkpoint_sequence();
    auto enrolled = array.writable();
    for (unsigned step = 0; step < 1000; ++step)
    {
        if (array.step_rebuild(1024))
        {
            return true;
        }
        if (!enrolled || array.checkpoint_sequence() != sequence)
        {
            return false;
        }
    }
    throw std::runtime_error("native rebuild failed to reach a checkpoint");
}

struct native_io_counts
{
    std::size_t queued_write_bytes = 2_MiB;
    std::size_t large_runs = 0;
    std::function<void()> before_write;
    std::function<void()> before_read;
    std::function<void(std::uint64_t, std::size_t)> trace_read;
    std::function<void(std::uint32_t, zone_op)> before_manage;
    bool subrange_reads = false, shared_flush = false, bad_shard = false;
    // Reads at or past a zone's write pointer return zeros, as a drive may after a reset, instead of
    // the simulator's stale bytes.
    bool zero_past_wp = false;
    // When set, every counted device reports this flush domain, as views of one drive would.
    const void* domain = nullptr;
    std::size_t corrupt_subrange_bytes = 0;
    std::size_t data_flushes = 0, reads = 0;
    std::size_t read = 0, written = 0, largest = 0, commands = 0, full_reports = 0;
};

class counted_zoned_device final : public zoned_device
{
    std::shared_ptr<zoned_device> device_;
    std::shared_ptr<native_io_counts> counts_;
    mutable std::mutex counters_;

public:
    counted_zoned_device(std::shared_ptr<zoned_device> device, std::shared_ptr<native_io_counts> counts)
        : device_(std::move(device))
        , counts_(std::move(counts))
    {
    }

    std::size_t queued_write_bytes() const noexcept override
    {
        return counts_->queued_write_bytes;
    }

    void write_run(std::uint64_t offset, std::span<const std::uint8_t> bytes, bool durable) override
    {
        if (bytes.size() > 2_MiB)
        {
            ++counts_->large_runs;
        }
        zoned_device::write_run(offset, bytes, durable);
    }

    const std::string& identity() const override
    {
        return device_->identity();
    }

    std::uint64_t size() const override
    {
        return device_->size();
    }

    const physical_geometry& geometry() const override
    {
        return device_->geometry();
    }

    std::vector<physical_zone> report_zones() const override
    {
        ++counts_->full_reports;
        return device_->report_zones();
    }

    physical_zone report_zone(std::uint32_t index) const override
    {
        return device_->report_zone(index);
    }

    std::map<std::uint32_t, physical_zone> nonempty_zones() const override
    {
        return device_->nonempty_zones();
    }

    void merge_inventory(std::span<reclaim_observation> bands, std::uint16_t bit) const override
    {
        device_->merge_inventory(bands, bit);
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const override
    {
        if (counts_->before_read)
        {
            counts_->before_read();
        }
        if (counts_->trace_read)
        {
            counts_->trace_read(offset, length);
        }
        {
            const std::scoped_lock lock(counters_);
            ++counts_->reads;
            counts_->read += length;
            counts_->largest = std::max(counts_->largest, length);
        }
        auto data = device_->read(offset, length);
        if (counts_->zero_past_wp)
        {
            const auto zone_bytes = geometry().zone_blocks * geometry().block_size;
            for (auto at = offset; at < offset + length;)
            {
                const auto zone = at / zone_bytes;
                const auto end = std::min<std::uint64_t>(offset + length, (zone + 1) * zone_bytes);
                const auto wp = zone * zone_bytes + device_->report_zone(static_cast<std::uint32_t>(zone)).wp;
                for (auto byte = std::max(at, wp); byte < end; ++byte)
                {
                    data[byte - offset] = 0;
                }
                at = end;
            }
        }
        if ((counts_->corrupt_subrange_bytes && length == counts_->corrupt_subrange_bytes) || counts_->bad_shard)
        {
            data.back() ^= 1;
        }
        return data;
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        if (counts_->before_write)
        {
            counts_->before_write();
        }
        counts_->written += bytes.size();
        counts_->largest = std::max(counts_->largest, bytes.size());
        device_->write(offset, bytes);
    }

    bool concurrent_reads() const override
    {
        return counts_->subrange_reads;
    }

    const void* flush_domain() const override
    {
        if (counts_->domain)
        {
            return counts_->domain;
        }
        return counts_->shared_flush ? device_.get() : nullptr;
    }

    void flush() override
    {
        ++counts_->data_flushes;
        device_->flush();
    }

    void manage_zone(std::uint32_t zone, zone_op operation) override
    {
        if (counts_->before_manage)
        {
            counts_->before_manage(zone, operation);
        }
        ++counts_->commands;
        device_->manage_zone(zone, operation);
    }
};

struct metadata_counts
{
    std::size_t writes = 0, flushes = 0, fua = 0;
};

// Counts the member commands a native array issues to its metadata devices.
class counted_metadata final : public storage_device
{
    std::shared_ptr<storage_device> device_;
    std::shared_ptr<metadata_counts> counts_;

public:
    counted_metadata(std::shared_ptr<storage_device> device, std::shared_ptr<metadata_counts> counts)
        : device_(std::move(device))
        , counts_(std::move(counts))
    {
    }

    const std::string& identity() const override
    {
        return device_->identity();
    }

    std::uint64_t size() const override
    {
        return device_->size();
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const override
    {
        return device_->read(offset, length);
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        ++counts_->writes;
        device_->write(offset, bytes);
    }

    void flush() override
    {
        ++counts_->flushes;
        device_->flush();
    }

    void write_durable(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        ++counts_->writes;
        ++counts_->flushes;
        device_->write_durable(offset, bytes);
    }

    void write_fua(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        ++counts_->fua;
        device_->write_fua(offset, bytes);
    }
};

inline std::unique_ptr<stripe_array> counted_rebuild(
    native_replacement_rig& rig,
    const std::shared_ptr<native_io_counts>& counts
)
{
    rig.restart();
    for (auto& device : rig.data)
    {
        device = std::make_shared<counted_zoned_device>(device, counts);
    }
    return rig.open();
}

inline std::unique_ptr<stripe_array> block_array(native_rig& rig, bool create = false)
{
    if (!create)
    {
        return std::make_unique<stripe_array>(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
    }
    auto array =
        std::make_unique<stripe_array>(rig.metadata.create(), rig.devices, 5, 2 * rig.media[0]->geometry.block_size);
    array->create_volume("block", 5);
    return array;
}

inline void finish_native_maintenance(stripe_array& array, std::size_t quantum = 1024)
{
    std::size_t steps = 0;
    while (array.maintenance_status())
    {
        array.step_maintenance(quantum);
        check(++steps < 1000, "native scrub/rebalance makes bounded-step progress");
    }
}

inline std::unique_ptr<stripe_array> reopen_maintenance(native_rig& rig)
{
    rig.restart();
    auto store = checkpoint_store::assemble(rig.metadata.devices);
    if (!store.healthy())
    {
        store.begin_repair();
        complete_maintenance(store);
    }
    return std::make_unique<stripe_array>(std::move(store), rig.devices);
}

struct pool_rig
{
    struct test_group
    {
        raid_config config;
        std::vector<std::shared_ptr<media_image>> metadata;
        std::vector<std::shared_ptr<zoned_media_image>> data;
        std::vector<std::shared_ptr<storage_device>> md;
        std::vector<std::shared_ptr<zoned_device>> zd;
    };

    std::vector<test_group> groups;
    std::shared_ptr<simulation_scheduler> scheduler;

    explicit pool_rig(const std::vector<raid_config>& configs, std::uint64_t capacity = 240, std::uint32_t sector = 512)
    {
        for (std::size_t g = 0; g < configs.size(); ++g)
        {
            test_group group;
            group.config = configs[g];
            for (std::uint32_t i = 0; i < configs[g].members; ++i)
            {
                auto id = "group-" + std::to_string(g) + "-member-" + std::to_string(i);
                group.metadata.push_back(std::make_shared<media_image>(id, checkpoint_store::media_size + 12_MiB));
                group.data.push_back(
                    std::make_shared<zoned_media_image>(id, physical_geometry{sector, 256, capacity, 0, 0}, 12)
                );
            }
            groups.push_back(std::move(group));
        }
        restart();
    }

    pool_rig(const pool_rig& source)
    {
        for (const auto& g : source.groups)
        {
            test_group copy;
            copy.config = g.config;
            for (const auto& m : g.metadata)
            {
                copy.metadata.push_back(std::make_shared<media_image>(*m));
            }
            for (const auto& m : g.data)
            {
                copy.data.push_back(std::make_shared<zoned_media_image>(*m));
            }
            groups.push_back(std::move(copy));
        }
        restart();
    }

    pool_rig(pool_rig&&) = default;
    pool_rig& operator=(const pool_rig&) = default;
    pool_rig& operator=(pool_rig&&) = default;
    ~pool_rig() = default;

    void restart(const std::set<std::string>& missing = {})
    {
        scheduler = std::make_shared<simulation_scheduler>();
        for (auto& g : groups)
        {
            g.md.clear();
            g.zd.clear();
            for (std::size_t i = 0; i < g.metadata.size(); ++i)
            {
                if (!missing.contains(g.metadata[i]->identity))
                {
                    g.md.push_back(std::make_shared<memory_device>(g.metadata[i], scheduler));
                    g.zd.push_back(std::make_shared<memory_zoned_device>(g.data[i], scheduler));
                }
            }
        }
    }

    std::shared_ptr<stripe_array> create(std::size_t g)
    {
        auto& a = groups.at(g);
        return std::make_shared<stripe_array>(
            checkpoint_store::create(a.md, a.config, "pool-group-" + std::to_string(g)),
            a.zd,
            10,
            4096
        );
    }

    std::shared_ptr<stripe_array> open(std::size_t g, bool repair = false, bool allow_writes = true)
    {
        auto& a = groups.at(g);
        auto store = checkpoint_store::assemble(a.md, allow_writes);
        if (repair && !store.healthy())
        {
            store.begin_repair();
            complete_maintenance(store);
        }
        return std::make_shared<stripe_array>(std::move(store), a.zd);
    }

    std::unique_ptr<storage_pool> pool(std::size_t count = 2, bool repair = false, bool allow_writes = true)
    {
        std::vector<std::shared_ptr<stripe_array>> arrays;
        arrays.reserve(count);
        for (std::size_t i = 0; i < count; ++i)
        {
            arrays.push_back(open(i, repair, allow_writes));
        }
        return std::make_unique<storage_pool>(std::move(arrays));
    }
};

inline void finish_pool_move(storage_pool& pool)
{
    for (unsigned i = 0; i < 1000; ++i)
    {
        if (!pool.move_status() || pool.step_move(4096))
        {
            return;
        }
    }
    throw std::runtime_error("pool move did not terminate");
}

struct cache_rig
{
    std::shared_ptr<media_image> media;
    std::shared_ptr<simulation_scheduler> scheduler = std::make_shared<simulation_scheduler>();
    std::shared_ptr<memory_device> device;
    std::shared_ptr<record_cache> cache;

    explicit cache_rig(std::uint64_t slots = 1)
    {
        media = std::make_shared<media_image>("cache", record_cache::media_size(slots));
        device = std::make_shared<memory_device>(media, scheduler);
        cache = record_cache::create_empty(device, slots);
    }
};

// Included inside the main harness namespace to reuse durable media/oracle helpers.
inline paged_index::index_payload index_value(std::uint64_t n)
{
    paged_index::index_payload value{};
    for (unsigned i = 0; i < 8; ++i)
    {
        value[i] = static_cast<std::uint8_t>(n >> (8 * i));
    }
    return value;
}

inline void index_apply(paged_index& index, std::initializer_list<paged_index::index_change> changes)
{
    index.apply(std::span(changes.begin(), changes.size()));
}

// Each device has an independent fault scheduler, as real adapters have independent I/O.
class parallel_metadata_device final : public storage_device
{
public:
    std::shared_ptr<simulation_scheduler> scheduler = std::make_shared<simulation_scheduler>();
    memory_device dev;
    bool sector_aligned = true;
    bool drop_auxiliary_writes = false;
    std::function<void()> on_first_write;

    explicit parallel_metadata_device(std::shared_ptr<media_image> media)
        : dev(std::move(media), scheduler)
    {
    }

    const std::string& identity() const override
    {
        return dev.identity();
    }

    std::uint64_t size() const override
    {
        return dev.size();
    }

    // A fault probe may shorten the requested range to simulate a short read.
    std::function<void(std::uint64_t, std::size_t&)> on_auxiliary_read;
    mutable std::atomic<unsigned> auxiliary_reads{0};

    byte_buffer read(std::uint64_t pos, std::size_t len) const override
    {
        if (pos >= checkpoint_store::media_size)
        {
            ++auxiliary_reads;
            if (on_auxiliary_read)
            {
                on_auxiliary_read(pos, len);
            }
        }
        return dev.read(pos, len);
    }

    void write(std::uint64_t pos, std::span<const std::uint8_t> data) override
    {
        if (on_first_write)
        {
            auto first = std::move(on_first_write);
            first();
        }
        sector_aligned &= pos % 4096 == 0 && data.size() % 4096 == 0;
        if (!drop_auxiliary_writes || pos < checkpoint_store::media_size)
        {
            dev.write(pos, data);
        }
    }

    void flush() override
    {
        dev.flush();
    }

    bool independent_member_io() const override
    {
        return true;
    }
};

// Construct a durable native suffix without publishing the block map. This is
// the boundary exposed by a process death between data and map transactions.
inline byte_buffer checkpointed_record(std::uint64_t sequence, std::uint64_t lba, std::uint8_t value)
{
    byte_buffer data(4096, value);
    encoder e;
    e.string("tauSHORA-block-record");
    e.u32(1);
    e.u64(sequence);
    e.u64(lba);
    e.u8(0);
    e.u32(crc32c(data));
    auto bytes = frame(e.bytes);
    bytes.resize(512);
    bytes.insert(bytes.end(), data.begin(), data.end());
    return bytes;
}

// Models two address ranges of the same drive. A barrier on the CMR view
// drains all earlier writes to both ranges, just as fsync on the shared fd does.
class shared_flush_metadata final : public storage_device
{
    std::shared_ptr<storage_device> meta_, data_;

public:
    unsigned barriers = 0, durable_writes = 0;

    shared_flush_metadata(std::shared_ptr<storage_device> meta, std::shared_ptr<storage_device> data)
        : meta_(std::move(meta))
        , data_(std::move(data))
    {
    }

    const std::string& identity() const override
    {
        return meta_->identity();
    }

    std::uint64_t size() const override
    {
        return meta_->size();
    }

    const void* flush_domain() const override
    {
        return data_.get();
    }

    byte_buffer read(std::uint64_t offset, std::size_t count) const override
    {
        return meta_->read(offset, count);
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        meta_->write(offset, bytes);
    }

    void flush() override
    {
        ++barriers;
        data_->flush();
        meta_->flush();
    }

    void write_durable(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        ++durable_writes;
        meta_->write(offset, bytes);
        data_->flush();
        meta_->flush();
    }
};

inline std::shared_ptr<storage_pool> balance_pool_open(pool_rig& rig, bool repair = false, bool writable = true)
{
    std::vector<std::shared_ptr<stripe_array>> arrays;
    for (std::size_t g = 0; g < rig.groups.size(); ++g)
    {
        auto array = rig.open(g, repair, writable);
        if (repair)
        {
            while (!array->prepare_index_step())
            {
            }
        }
        arrays.push_back(std::move(array));
    }
    return std::make_shared<storage_pool>(std::move(arrays));
}

inline long double pool_balance_potential(const storage_pool& pool)
{
    auto groups = pool.groups();
    std::vector<unsigned> counts(groups.size());
    for (const auto& [name, v] : pool.volumes())
    {
        (void)name;
        for (const auto& x : v.extents)
        {
            ++counts[x.group];
        }
    }
    long double total = 0;
    for (std::size_t i = 0; i < groups.size(); ++i)
    {
        total += static_cast<long double>(counts[i]) * counts[i] / groups[i].zones;
    }
    return total;
}

inline std::vector<std::set<std::uint32_t>> checksum_losses(raid_config config)
{
    std::vector<std::set<std::uint32_t>> losses{{}};
    for (std::uint32_t a = 0; a < config.members; ++a)
    {
        losses.push_back({a});
        if (config.parity() == 2)
        {
            for (std::uint32_t b = a + 1; b < config.members; ++b)
            {
                losses.push_back({a, b});
            }
        }
    }
    return losses;
}
} // namespace tau::shora::test
