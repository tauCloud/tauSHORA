#pragma once
#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/block/block_volume.hpp>
#include <tau/shora/control/control.hpp>
#include <tau/shora/device/discovery.hpp>
#include <tau/shora/device/file_device.hpp>
#include <tau/shora/device/file_zoned.hpp>
#include <tau/shora/device/linux_zoned.hpp>
#include <tau/shora/legacy/engine.hpp>
#include <tau/shora/pool/pool.hpp>
#include "../common/pool_balance_json.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <fstream>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

namespace tau::shora::cli
{
// One parsed command line. argv[1] is the command name.
struct invocation
{
    std::string command;
    int argc = 0;
    char** argv = nullptr;
};

// A command accepts an invocation when its name and argument count match. The first
// accepting command in registration order runs.
struct command
{
    std::vector<std::string> names;
    std::function<bool(const invocation&)> accepts;
    std::function<void(const invocation&)> run;
};

void add_device_commands(std::vector<command>& commands);
void add_legacy_commands(std::vector<command>& commands);
void add_array_commands(std::vector<command>& commands);
void add_pool_commands(std::vector<command>& commands);
void add_block_commands(std::vector<command>& commands);

// Shared argument parsing and inspection helpers.
inline std::uint64_t number(const std::string& text)
{
    std::uint64_t value = 0;
    auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    require(error == std::errc{} && end == text.data() + text.size(), errc::invalid, "invalid unsigned integer");
    return value;
}

inline std::uint32_t small_number(const std::string& text)
{
    auto value = number(text);
    require(value <= UINT32_MAX, errc::bounds, "integer exceeds 32-bit range");
    return static_cast<std::uint32_t>(value);
}

inline raid_config layout_config(const std::string& layout, std::uint32_t count = 0)
{
    raid_config config;
    if (layout == "single")
    {
        require(count <= 1, errc::invalid, "single needs one member");
        config = {raid_layout::stripe, 1};
    }
    else if (layout == "raid0")
    {
        require(count != 1, errc::invalid, "RAID0 needs multiple members");
        config = {raid_layout::stripe, count ? count : 4};
    }
    else if (layout == "raid10")
    {
        config = {raid_layout::raid10, count ? count : 4};
    }
    else if (layout == "mirror")
    {
        config = {raid_layout::mirror, count ? count : 2};
    }
    else if (layout == "raid5")
    {
        config = {raid_layout::raid5, count ? count : 3};
    }
    else if (layout == "raid6")
    {
        config = {raid_layout::raid6, count ? count : 4};
    }
    else
    {
        throw error(errc::invalid, "unknown RAID layout");
    }
    config.validate();
    return config;
}

inline std::vector<std::shared_ptr<storage_device>> files(int begin, int argc, char** argv, bool writable)
{
    std::vector<std::shared_ptr<storage_device>> devices;
    for (int i = begin; i < argc; ++i)
    {
        devices.push_back(file_device::open(argv[i], writable));
    }
    return devices;
}

inline zoned_file_set native_files(int begin, int argc, char** argv, bool writable)
{
    std::vector<std::string> paths;
    for (int i = begin; i < argc; ++i)
    {
        paths.emplace_back(argv[i]);
    }
    return open_zoned_members(paths, writable);
}

inline std::vector<std::shared_ptr<stripe_array>> pool_arrays(int begin, int end, char** argv, bool writable)
{
    std::vector<std::shared_ptr<stripe_array>> result;
    for (int i = begin; i < end;)
    {
        int next = i;
        while (next < end && std::string(argv[next]) != "--group")
        {
            ++next;
        }
        require(next > i, errc::invalid, "empty pool group path list");
        auto members = native_files(i, next, argv, writable);
        auto store = checkpoint_store::assemble(members.metadata, writable);
        bool all = std::all_of(
            store.members().begin(),
            store.members().end(),
            [&](const auto& id)
            {
                return std::any_of(
                    members.metadata.begin(),
                    members.metadata.end(),
                    [&](const auto& d) { return d->identity() == id; }
                );
            }
        );
        if (writable && all && !store.healthy() && !store.maintenance())
        {
            store.begin_repair();
            while (!store.step_maintenance())
            {
            }
        }
        result.push_back(std::make_shared<stripe_array>(std::move(store), members.data));
        i = next + 1;
        require(next == end || i < end, errc::invalid, "empty final pool group");
    }
    require(!result.empty(), errc::invalid, "pool requires member files");
    return result;
}

inline void inspect_pool(const storage_pool& pool)
{
    std::cout << "{\"id\":" << json_quote(pool.id()) << ",\"name\":" << json_quote(pool.name())
              << ",\"sequence\":" << pool.sequence() << ",\"groups\":[";
    auto groups = pool.groups();
    bool first = true;
    for (std::uint32_t i = 0; i < groups.size(); ++i)
    {
        const auto& g = groups[i];
        if (!first)
        {
            std::cout << ',';
        }
        first = false;
        std::cout << "{\"id\":" << json_quote(g.id) << ",\"layout\":" << json_quote(g.config.name())
                  << ",\"members\":" << g.config.members << ",\"block_size\":" << g.block_size
                  << ",\"zones\":" << g.zones << ",\"zone_blocks\":" << g.zone_blocks
                  << ",\"capacity_blocks\":" << g.capacity_blocks
                  << ",\"available\":" << (pool.group_available(i) ? "true" : "false")
                  << ",\"writable\":" << (pool.group_writable(i) ? "true" : "false") << '}';
    }
    std::cout << "],\"volumes\":[";
    first = true;
    for (const auto& [name, v] : pool.volumes())
    {
        if (!first)
        {
            std::cout << ',';
        }
        first = false;
        std::cout << "{\"name\":" << json_quote(name) << ",\"uuid\":" << json_quote(v.uuid) << ",\"extents\":[";
        bool first_extent = true;
        for (const auto& x : v.extents)
        {
            if (!first_extent)
            {
                std::cout << ',';
            }
            first_extent = false;
            std::cout << "{\"group\":" << x.group << ",\"zone\":" << x.zone << '}';
        }
        std::cout << "]}";
    }
    std::cout << "],\"move\":";
    if (auto m = pool.move_status())
    {
        std::cout << "{\"volume\":" << json_quote(m->volume) << ",\"zone\":" << m->zone
                  << ",\"target_group\":" << m->destination.group << ",\"paused\":" << (m->paused ? "true" : "false")
                  << '}';
    }
    else
    {
        std::cout << "null";
    }
    std::cout << ",\"directory_version\":" << pool.directory_version()
              << ",\"balance\":" << lab::balance_job_json(pool.balance_status()) << "}\n";
}

inline void inspect_block(const block_volume& block)
{
    std::cout << "{\"block_size\":" << block_volume::block_size << ",\"blocks\":" << block.blocks();
    auto recovery = block.recovery_stats();
    std::cout << ",\"checkpointed_recovery\":" << (recovery.checkpointed ? "true" : "false")
              << ",\"recovery_records_read\":" << recovery.records_read;
    if (auto stats = block.map_stats())
    {
        std::cout << ",\"paged_mapping\":true,\"mapping_cached_pages\":" << stats->cached_pages
                  << ",\"mapping_used_pages\":" << stats->used_pages
                  << ",\"mapping_allocator_bytes\":" << stats->allocator_bytes;
    }
    std::cout << "}\n";
}

inline void inspect(const checkpoint_store& store)
{
    std::cout << "{\"pool\":" << json_quote(store.pool()) << ",\"sequence\":" << store.sequence()
              << ",\"membership_epoch\":" << store.membership_epoch()
              << ",\"healthy\":" << (store.healthy() ? "true" : "false")
              << ",\"writable\":" << (store.writable() ? "true" : "false")
              << ",\"payload_bytes\":" << store.payload().size() << ",\"members\":[";
    bool first = true;
    for (const auto& id : store.members())
    {
        if (!first)
        {
            std::cout << ',';
        }
        first = false;
        std::cout << json_quote(id);
    }
    std::cout << "],\"maintenance\":";
    if (store.maintenance())
    {
        const auto& job = *store.maintenance();
        const char* phase = job.phase == checkpoint_store::maintenance_state::phase_kind::invalidate ? "invalidate"
                            : job.phase == checkpoint_store::maintenance_state::phase_kind::copy     ? "copy"
                                                                                                     : "publish";
        std::cout << "{\"phase\":" << json_quote(phase) << ",\"member\":" << job.member << ",\"offset\":" << job.offset
                  << ",\"version\":" << job.version << '}';
    }
    else
    {
        std::cout << "null";
    }
    std::cout << "}\n";
}

inline byte_buffer input_file(const std::string& path)
{
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    require(bool(input), errc::io, "cannot open input payload");
    auto size = input.tellg();
    require(
        size > 0 && size <= static_cast<std::streamoff>(checkpoint_store::max_payload),
        errc::bounds,
        "invalid payload length"
    );
    input.seekg(0);
    byte_buffer payload(static_cast<std::size_t>(size));
    input.read(reinterpret_cast<char*>(payload.data()), size);
    require(bool(input), errc::io, "short input payload");
    return payload;
}
} // namespace tau::shora::cli
