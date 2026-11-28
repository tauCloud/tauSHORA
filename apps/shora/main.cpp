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
#include <iostream>

using namespace tau::shora;

namespace
{
std::uint64_t number(const std::string& text)
{
    std::uint64_t value = 0;
    auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    require(error == std::errc{} && end == text.data() + text.size(), errc::invalid, "invalid unsigned integer");
    return value;
}

std::uint32_t small_number(const std::string& text)
{
    auto value = number(text);
    require(value <= UINT32_MAX, errc::bounds, "integer exceeds 32-bit range");
    return static_cast<std::uint32_t>(value);
}

raid_config layout_config(const std::string& layout, std::uint32_t count = 0)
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

std::vector<std::shared_ptr<storage_device>> files(int begin, int argc, char** argv, bool writable)
{
    std::vector<std::shared_ptr<storage_device>> devices;
    for (int i = begin; i < argc; ++i)
    {
        devices.push_back(file_device::open(argv[i], writable));
    }
    return devices;
}

zoned_file_set native_files(int begin, int argc, char** argv, bool writable)
{
    std::vector<std::string> paths;
    for (int i = begin; i < argc; ++i)
    {
        paths.emplace_back(argv[i]);
    }
    return open_zoned_members(paths, writable);
}

std::vector<std::shared_ptr<stripe_array>> pool_arrays(int begin, int end, char** argv, bool writable)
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

void inspect_pool(const storage_pool& pool)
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

void inspect_block(const block_volume& block)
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

void inspect(const checkpoint_store& store)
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

byte_buffer input_file(const std::string& path)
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
} // namespace

int main(int argc, char** argv)
{
    try
    {
        std::string command = argc > 1 ? argv[1] : "help";
        if (command == "admin" && argc >= 4)
        {
            std::vector<std::string> arguments;
            for (int i = 3; i < argc; ++i)
            {
                arguments.emplace_back(argv[i]);
            }
            std::cout << control_request(argv[2], arguments) << '\n';
        }
        else if (command == "inventory" && argc == 2)
        {
            std::cout << inventory_json() << '\n';
        }
        else if (command == "report-device" && argc == 3)
        {
            std::cout << report_device_json(argv[2]) << '\n';
        }
        else if (command == "cache-file-create" && argc == 4)
        {
            auto slots = number(argv[3]);
            auto size = record_cache::media_size(slots);
            auto cache = record_cache::create_empty(file_device::create(argv[2], size), slots);
            std::cout << "{\"mode\":\"disposable-write-through\",\"slots\":" << cache->stats().slots << "}\n";
        }
        else if (command == "demo" && argc == 3)
        {
            std::string layout = argv[2];
            auto config = layout_config(layout);
            auto scheduler = std::make_shared<simulation_scheduler>();
            std::vector<std::shared_ptr<media_image>> media;
            std::vector<std::shared_ptr<storage_device>> devices;
            for (std::uint32_t i = 0; i < config.members; ++i)
            {
                media.push_back(
                    std::make_shared<media_image>("demo-member-" + std::to_string(i), checkpoint_store::media_size)
                );
                devices.push_back(std::make_shared<memory_device>(media.back(), scheduler));
            }
            {
                legacy_engine engine(checkpoint_store::create(devices, config, "demo-pool"), device_geometry{}, 8);
                engine.create_volume("native", volume_mode::zoned, 2);
                engine.create_volume("block", volume_mode::conventional, 2);
                engine.append("native", 0, byte_buffer(512, 0x5a));
                engine.write("block", 3, byte_buffer(512, 0xa5));
                engine.destage("block", 1);
                engine.flush();
            }
            devices.clear();
            for (std::uint32_t i = config.parity(); i < config.members; ++i)
            {
                devices.push_back(std::make_shared<memory_device>(media[i], std::make_shared<simulation_scheduler>()));
            }
            legacy_engine recovered(checkpoint_store::assemble(devices));
            require(
                recovered.read("native", 0, 1) == byte_buffer(512, 0x5a)
                    && recovered.read("block", 3, 1) == byte_buffer(512, 0xa5),
                errc::corrupt,
                "demo recovery failed"
            );
            std::cout << "{\"backend\":\"experimental-memory-CMR\",\"layout\":" << json_quote(layout)
                      << ",\"lost_members\":" << config.parity() << ",\"recovered\":true,\"writable\":false}\n";
        }
        else if (command == "inspect" && argc >= 3)
        {
            std::vector<std::shared_ptr<storage_device>> devices;
            for (int i = 2; i < argc; ++i)
            {
                devices.push_back(
                    std::make_shared<memory_device>(load_media(argv[i]), std::make_shared<simulation_scheduler>())
                );
            }
            auto store = checkpoint_store::assemble(devices, false);
            inspect(store);
        }
        else if (command == "file-create" && argc == 3)
        {
            auto device = file_device::create(argv[2], checkpoint_store::media_size);
            std::cout << "{\"member\":" << json_quote(device->identity()) << ",\"bytes\":" << device->size() << "}\n";
        }
        else if (command == "file-array-create" && argc >= 6)
        {
            auto config = layout_config(argv[2], static_cast<std::uint32_t>(argc - 4));
            auto devices = files(4, argc, argv, true);
            {
                legacy_engine engine(checkpoint_store::create(devices, config, argv[3]), device_geometry{}, 8);
            }
            inspect(checkpoint_store::assemble(devices, false));
        }
        else if (command == "file-inspect" && argc >= 3)
        {
            inspect(checkpoint_store::assemble(files(2, argc, argv, false), false));
        }
        else if (command == "file-replace" && argc >= 5)
        {
            auto store = checkpoint_store::assemble(files(4, argc, argv, true));
            store.begin_replacement({{small_number(argv[2]), file_device::open(argv[3], true)}});
            inspect(store);
        }
        else if (command == "file-repair" && argc >= 3)
        {
            auto store = checkpoint_store::assemble(files(2, argc, argv, true));
            store.begin_repair();
            inspect(store);
        }
        else if ((command == "file-step" || command == "file-resume") && argc >= 3)
        {
            auto store = checkpoint_store::assemble(files(2, argc, argv, true));
            require(store.maintenance().has_value(), errc::invalid, "no maintenance job to resume");
            if (command == "file-step")
            {
                store.step_maintenance();
            }
            else
            {
                while (!store.step_maintenance())
                {
                }
            }
            inspect(store);
        }
        else if (command == "file-volume-create" && argc >= 6)
        {
            std::string mode = argv[3];
            require(mode == "zoned" || mode == "conventional", errc::invalid, "invalid volume mode");
            legacy_engine engine(checkpoint_store::assemble(files(5, argc, argv, true)));
            engine.create_volume(
                argv[2],
                mode == "zoned" ? volume_mode::zoned : volume_mode::conventional,
                small_number(argv[4])
            );
        }
        else if (command == "file-write" && argc >= 6)
        {
            auto payload = input_file(argv[4]);
            legacy_engine engine(checkpoint_store::assemble(files(5, argc, argv, true)));
            engine.write(argv[2], number(argv[3]), payload);
        }
        else if (command == "file-read" && argc >= 6)
        {
            legacy_engine engine(checkpoint_store::assemble(files(5, argc, argv, false), false));
            auto payload = engine.read(argv[2], number(argv[3]), small_number(argv[4]));
            std::cout.write(
                reinterpret_cast<const char*>(payload.data()),
                static_cast<std::streamsize>(payload.size())
            );
            require(bool(std::cout), errc::io, "output write failed");
        }
        else if (
            (command == "pool-block-create" || command == "pool-block-create-paged"
             || command == "pool-block-create-checkpointed" || command == "pool-block-create-packed")
            && argc >= 5
        )
        {
            auto pool = std::make_shared<storage_pool>(pool_arrays(4, argc, argv, true));
            block_volume block(
                pool,
                argv[2],
                number(argv[3]),
                command != "pool-block-create",
                command == "pool-block-create-checkpointed" || command == "pool-block-create-packed",
                command == "pool-block-create-packed"
            );
        }
        else if (
            (command == "pool-block-read" || command == "pool-block-write" || command == "pool-block-discard")
            && argc >= 6
        )
        {
            auto pool = std::make_shared<storage_pool>(pool_arrays(5, argc, argv, command != "pool-block-read"));
            block_volume block(pool, argv[2]);
            if (command == "pool-block-write")
            {
                block.write(number(argv[3]), input_file(argv[4]));
            }
            else if (command == "pool-block-discard")
            {
                block.discard(number(argv[3]), small_number(argv[4]));
            }
            else
            {
                auto bytes = block.read(number(argv[3]), small_number(argv[4]));
                std::cout.write(
                    reinterpret_cast<const char*>(bytes.data()),
                    static_cast<std::streamsize>(bytes.size())
                );
                require(bool(std::cout), errc::io, "pool block output write failed");
            }
        }
        else if (
            (command == "pool-block-inspect" || command == "pool-block-gc" || command == "pool-block-scrub")
            && argc >= 4
        )
        {
            auto pool = std::make_shared<storage_pool>(pool_arrays(3, argc, argv, command == "pool-block-gc"));
            block_volume block(pool, argv[2]);
            if (command == "pool-block-gc")
            {
                std::cout << "{\"collected\":" << (block.gc() ? "true" : "false") << "}\n";
            }
            else if (command == "pool-block-scrub")
            {
                block.scrub();
            }
            else
            {
                inspect_block(block);
            }
        }
        else if (command == "pool-create" && argc >= 4)
        {
            auto groups = pool_arrays(3, argc, argv, true);
            require(groups.size() == 1, errc::invalid, "create a pool with one catalog anchor group");
            auto pool = storage_pool::create(groups[0], argv[2]);
            inspect_pool(*pool);
        }
        else if (command == "pool-add-group" && argc >= 5)
        {
            int split = 2;
            while (split < argc && std::string(argv[split]) != "--new")
            {
                ++split;
            }
            require(split < argc - 1, errc::invalid, "expected --new followed by new group members");
            storage_pool pool(pool_arrays(2, split, argv, true));
            auto candidate = pool_arrays(split + 1, argc, argv, true);
            require(candidate.size() == 1, errc::invalid, "add exactly one group at a time");
            pool.add_group(candidate[0]);
        }
        else if (command == "pool-inspect" && argc >= 3)
        {
            storage_pool pool(pool_arrays(2, argc, argv, false));
            inspect_pool(pool);
        }
        else if ((command == "pool-balance-plan" || command == "pool-balance-status") && argc >= 3)
        {
            storage_pool pool(pool_arrays(2, argc, argv, false));
            std::cout
                << (command == "pool-balance-plan" ? lab::balance_plan_json(pool) : lab::balance_status_json(pool))
                << '\n';
        }
        else if (command == "pool-balance-start" && argc >= 4)
        {
            std::string mode = argv[2];
            require(mode == "paused" || mode == "running", errc::invalid, "balance start requires paused or running");
            storage_pool pool(pool_arrays(3, argc, argv, true));
            pool.begin_balance(pool.sequence(), {}, mode == "paused");
            std::cout << lab::balance_status_json(pool) << '\n';
        }
        else if (
            (command == "pool-balance-step" || command == "pool-balance-resume" || command == "pool-balance-pause"
             || command == "pool-balance-cancel")
            && argc >= 3
        )
        {
            storage_pool pool(pool_arrays(2, argc, argv, true));
            auto job = pool.balance_status();
            require(job.has_value(), errc::invalid, "no pool balance campaign");
            if (command == "pool-balance-pause")
            {
                pool.pause_balance(job->epoch, true);
            }
            else if (command == "pool-balance-cancel")
            {
                pool.cancel_balance(job->epoch);
            }
            else if (command == "pool-balance-step")
            {
                pool.step_balance();
            }
            else
            {
                pool.pause_balance(job->epoch, false);
                while (pool.balance_status())
                {
                    pool.step_balance();
                }
            }
            std::cout << lab::balance_status_json(pool) << '\n';
        }
        else if (
            (command == "pool-volume-create" || command == "pool-grow-volume" || command == "pool-reset") && argc >= 5
        )
        {
            storage_pool pool(pool_arrays(4, argc, argv, true));
            if (command == "pool-volume-create")
            {
                pool.create_volume(argv[2], small_number(argv[3]));
            }
            else if (command == "pool-grow-volume")
            {
                pool.grow_volume(argv[2], small_number(argv[3]));
            }
            else
            {
                pool.manage(argv[2], small_number(argv[3]), zone_op::reset);
            }
        }
        else if (command == "pool-volume-create-in" && argc >= 6)
        {
            storage_pool pool(pool_arrays(5, argc, argv, true));
            pool.create_volume(argv[2], small_number(argv[3]), argv[4]);
        }
        else if (command == "pool-read" && argc >= 6)
        {
            storage_pool pool(pool_arrays(5, argc, argv, false));
            auto bytes = pool.read(argv[2], number(argv[3]), small_number(argv[4]));
            std::cout.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            require(bool(std::cout), errc::io, "pool output write failed");
        }
        else if (command == "pool-write" && argc >= 6)
        {
            auto bytes = input_file(argv[4]);
            storage_pool pool(pool_arrays(5, argc, argv, true));
            pool.write(argv[2], number(argv[3]), bytes);
        }
        else if (command == "pool-move-start" && argc >= 6)
        {
            storage_pool pool(pool_arrays(5, argc, argv, true));
            pool.begin_move(argv[2], small_number(argv[3]), argv[4]);
        }
        else if (
            (command == "pool-move-step" || command == "pool-move-resume" || command == "pool-move-pause"
             || command == "pool-move-cancel" || command == "pool-scrub")
            && argc >= 3
        )
        {
            storage_pool pool(pool_arrays(2, argc, argv, command != "pool-scrub"));
            if (command == "pool-scrub")
            {
                pool.scrub();
            }
            else if (command == "pool-move-pause")
            {
                pool.pause_move(true);
            }
            else if (command == "pool-move-cancel")
            {
                pool.cancel_move();
            }
            else
            {
                if (command == "pool-move-resume" && pool.move_status())
                {
                    pool.pause_move(false);
                }
                while (pool.move_status() && !pool.move_status()->paused && !pool.step_move())
                {
                }
            }
        }
        else if (command == "linux-member-create" && argc == 4 && std::string(argv[2]) == "--confirm-empty")
        {
            auto d = linux_zoned_device::create_empty(argv[3]);
            std::cout << "{\"member\":" << json_quote(d->identity())
                      << ",\"zone_bytes\":" << d->geometry().zone_blocks * d->geometry().block_size << "}\n";
        }
        else if (command == "native-member-create" && (argc == 5 || argc == 6))
        {
            auto mib = number(argv[3]);
            require(
                mib && mib <= 256 && (mib & (mib - 1)) == 0,
                errc::bounds,
                "zone MiB must be a power of two up to 256"
            );
            physical_geometry g{512, mib * 2048, mib * 2048, 0, 0};
            auto metadata_bytes = argc == 6 ? checked_mul(number(argv[5]), 1024 * 1024) : 64ULL * 1024 * 1024;
            auto d = file_zoned_device::create(argv[2], g, small_number(argv[4]), metadata_bytes);
            std::cout << "{\"member\":" << json_quote(d->identity()) << ",\"zone_bytes\":" << mib * 1024 * 1024
                      << "}\n";
        }
        else if (
            (command == "native-array-create" || command == "native-array-create-paged"
             || command == "native-array-create-rotating")
            && argc >= 6
        )
        {
            unsigned unit = 0;
            int first_member = 5;
            if (std::string_view(argv[5]) == "--stripe-unit-kib")
            {
                require(
                    argc >= 8 && command != "native-array-create",
                    errc::invalid,
                    "--stripe-unit-kib requires a paged array, size and members"
                );
                const auto kib = small_number(argv[6]);
                require(
                    kib >= 4 && kib <= 512 && std::has_single_bit(kib),
                    errc::bounds,
                    "stripe unit must be a power of two between 4 and 512 KiB"
                );
                unit = kib * 1024;
                first_member = 7;
            }
            auto config = layout_config(argv[2], static_cast<std::uint32_t>(argc - first_member));
            require(!unit || unit * config.data_members() <= 512 * 1024, errc::bounds, "full stripe exceeds 512 KiB");
            auto members = native_files(first_member, argc, argv, true);
            stripe_array array(
                checkpoint_store::create(members.metadata, config, argv[3]),
                members.data,
                small_number(argv[4]),
                unit,
                command != "native-array-create",
                command == "native-array-create-rotating"
            );
        }
        else if (command == "native-inspect" && argc >= 3)
        {
            auto members = native_files(2, argc, argv, false);
            auto store = checkpoint_store::assemble(members.metadata, false);
            auto pool = store.pool();
            auto sequence = store.sequence();
            auto epoch = store.membership_epoch();
            bool pending = store.maintenance().has_value();
            stripe_array array(std::move(store), members.data);
            std::cout << "{\"pool\":" << json_quote(pool) << ",\"sequence\":" << sequence
                      << ",\"membership_epoch\":" << epoch << ",\"metadata_pending\":" << (pending ? "true" : "false")
                      << ",\"block_size\":" << array.block_size() << ",\"volumes\":[";
            bool first = true;
            for (const auto& id : array.volume_ids())
            {
                if (!first)
                {
                    std::cout << ',';
                }
                first = false;
                auto zones = array.report_volume(id);
                std::cout << "{\"id\":" << json_quote(id) << ",\"zones\":" << zones.size()
                          << ",\"zone_blocks\":" << zones.front().length
                          << ",\"capacity_blocks\":" << zones.front().capacity << '}';
            }
            std::cout << "],\"redundancy_restored\":" << (array.redundancy_restored() ? "true" : "false")
                      << ",\"rebuild\":";
            if (auto job = array.rebuild_status())
            {
                std::cout << "{\"epoch\":" << job->epoch << ",\"zone\":" << job->zone << ",\"member\":" << job->member
                          << ",\"copied_bytes\":" << job->copied_bytes
                          << ",\"zones_done\":" << std::count(job->done.begin(), job->done.end(), 1)
                          << ",\"zones_total\":" << job->done.size()
                          << ",\"paused\":" << (job->paused ? "true" : "false") << '}';
            }
            else
            {
                std::cout << "null";
            }
            std::cout << ",\"maintenance\":";
            if (auto job = array.maintenance_status())
            {
                std::cout << "{\"kind\":"
                          << json_quote(job->kind == stripe_maintenance_kind::scrub ? "scrub" : "rebalance")
                          << ",\"zone\":" << job->zone << ",\"zones_total\":" << array.report_zones().size()
                          << ",\"paused\":" << (job->paused ? "true" : "false") << '}';
            }
            else
            {
                std::cout << "null";
            }
            if (auto stats = array.checksum_stats())
            {
                std::cout << ",\"paged_checksums\":true,\"checksum_cached_pages\":" << stats->cached_pages
                          << ",\"checksum_allocator_bytes\":" << stats->allocator_bytes
                          << ",\"checksum_entries\":" << stats->entries;
            }
            std::cout << "}\n";
        }
        else if (command == "native-job-start" && argc >= 4)
        {
            std::string kind = argv[2];
            require(kind == "scrub" || kind == "rebalance", errc::invalid, "expected scrub or rebalance");
            auto members = native_files(3, argc, argv, true);
            stripe_array array(checkpoint_store::assemble(members.metadata), members.data);
            array.begin_maintenance(
                kind == "scrub" ? stripe_maintenance_kind::scrub : stripe_maintenance_kind::rebalance
            );
        }
        else if (
            (command == "native-job-step" || command == "native-job-resume" || command == "native-job-pause"
             || command == "native-job-cancel")
            && argc >= 3
        )
        {
            auto members = native_files(2, argc, argv, true);
            auto store = checkpoint_store::assemble(members.metadata);
            if (!store.healthy() || store.maintenance())
            {
                if (!store.maintenance())
                {
                    store.begin_repair();
                }
                while (!store.step_maintenance())
                {
                }
            }
            stripe_array array(std::move(store), members.data);
            if (command == "native-job-pause")
            {
                array.pause_maintenance(true);
            }
            else if (command == "native-job-cancel")
            {
                array.cancel_maintenance();
            }
            else if (command == "native-job-resume")
            {
                if (auto job = array.maintenance_status(); job && job->paused)
                {
                    array.pause_maintenance(false);
                }
                while (array.maintenance_status() && !array.step_maintenance())
                {
                }
            }
            else
            {
                auto sequence = array.checkpoint_sequence();
                do
                {
                    if (array.step_maintenance())
                    {
                        break;
                    }
                    if (auto job = array.maintenance_status(); job && job->paused)
                    {
                        break;
                    }
                } while (array.checkpoint_sequence() == sequence);
            }
        }
        else if (command == "native-replace" && argc >= 5)
        {
            auto members = native_files(4, argc, argv, true);
            stripe_array array(checkpoint_store::assemble(members.metadata), members.data);
            auto replacement = native_files(3, 4, argv, true);
            array.begin_replacement(
                {{small_number(argv[2]), {replacement.metadata.front(), replacement.data.front()}}}
            );
        }
        else if ((command == "native-step" || command == "native-resume" || command == "native-pause") && argc >= 3)
        {
            auto members = native_files(2, argc, argv, true);
            auto store = checkpoint_store::assemble(members.metadata);
            if (!store.maintenance() && !store.healthy())
            {
                store.begin_repair();
                while (!store.step_maintenance())
                {
                }
            }
            if (command == "native-pause")
            {
                while (store.maintenance())
                {
                    store.step_maintenance();
                }
            }
            stripe_array array(std::move(store), members.data);
            if (command == "native-step")
            {
                // Verification cursors are intentionally not durable. Keep this
                // process alive until a checkpoint changes, so repeated CLI
                // invocations cannot get stuck rereading the same long prefix.
                auto sequence = array.checkpoint_sequence();
                do
                {
                    if (array.step_rebuild())
                    {
                        break;
                    }
                    if (auto job = array.rebuild_status(); job && job->paused)
                    {
                        break;
                    }
                } while (array.checkpoint_sequence() == sequence);
            }
            else if (command == "native-pause")
            {
                while (!array.prepare_index_step())
                {
                }
                array.pause_rebuild(true);
            }
            else
            {
                if (auto job = array.rebuild_status(); job && job->paused)
                {
                    array.pause_rebuild(false);
                }
                while (array.rebuild_status() && !array.step_rebuild())
                {
                }
            }
        }
        else if (
            (command == "native-volume-create" || command == "native-grow-volume" || command == "native-reset")
            && argc >= 5
        )
        {
            auto members = native_files(4, argc, argv, true);
            stripe_array array(checkpoint_store::assemble(members.metadata), members.data);
            if (command == "native-volume-create")
            {
                array.create_volume(argv[2], small_number(argv[3]));
            }
            else if (command == "native-grow-volume")
            {
                array.grow_volume(argv[2], small_number(argv[3]));
            }
            else
            {
                array.manage_volume(argv[2], small_number(argv[3]), zone_op::reset);
            }
        }
        else if (command == "native-grow-pool" && argc >= 4)
        {
            auto members = native_files(3, argc, argv, true);
            stripe_array array(checkpoint_store::assemble(members.metadata), members.data);
            array.grow_pool(small_number(argv[2]));
        }
        else if (command == "native-write" && argc >= 6)
        {
            auto payload = input_file(argv[4]);
            auto members = native_files(5, argc, argv, true);
            stripe_array array(checkpoint_store::assemble(members.metadata), members.data);
            array.write_volume(argv[2], number(argv[3]), payload);
        }
        else if (command == "native-read" && argc >= 6)
        {
            auto members = native_files(5, argc, argv, false);
            stripe_array array(checkpoint_store::assemble(members.metadata, false), members.data);
            auto payload = array.read_volume(argv[2], number(argv[3]), small_number(argv[4]));
            std::cout.write(
                reinterpret_cast<const char*>(payload.data()),
                static_cast<std::streamsize>(payload.size())
            );
            require(bool(std::cout), errc::io, "native output write failed");
        }
        else if (command == "native-scrub" && argc >= 3)
        {
            auto members = native_files(2, argc, argv, false);
            stripe_array array(checkpoint_store::assemble(members.metadata, false), members.data);
            array.scrub();
        }
        else if (
            (command == "block-create" || command == "block-create-paged" || command == "block-create-checkpointed"
             || command == "block-create-packed")
            && argc >= 5
        )
        {
            auto members = native_files(4, argc, argv, true);
            block_volume block(
                std::make_unique<stripe_array>(checkpoint_store::assemble(members.metadata), members.data),
                argv[2],
                number(argv[3]),
                command != "block-create",
                command == "block-create-checkpointed" || command == "block-create-packed",
                command == "block-create-packed"
            );
        }
        else if ((command == "block-read" || command == "block-write" || command == "block-discard") && argc >= 6)
        {
            bool writable = command != "block-read";
            auto members = native_files(5, argc, argv, writable);
            block_volume block(
                std::make_unique<stripe_array>(checkpoint_store::assemble(members.metadata, writable), members.data),
                argv[2]
            );
            if (command == "block-write")
            {
                block.write(number(argv[3]), input_file(argv[4]));
            }
            else if (command == "block-discard")
            {
                block.discard(number(argv[3]), small_number(argv[4]));
            }
            else
            {
                auto payload = block.read(number(argv[3]), small_number(argv[4]));
                std::cout.write(
                    reinterpret_cast<const char*>(payload.data()),
                    static_cast<std::streamsize>(payload.size())
                );
                require(bool(std::cout), errc::io, "block output write failed");
            }
        }
        else if ((command == "block-inspect" || command == "block-gc" || command == "block-scrub") && argc >= 4)
        {
            bool writable = command == "block-gc";
            auto members = native_files(3, argc, argv, writable);
            block_volume block(
                std::make_unique<stripe_array>(checkpoint_store::assemble(members.metadata, writable), members.data),
                argv[2]
            );
            if (command == "block-gc")
            {
                std::cout << "{\"collected\":" << (block.gc() ? "true" : "false") << "}\n";
            }
            else if (command == "block-scrub")
            {
                block.scrub();
            }
            else
            {
                inspect_block(block);
            }
        }
        else if (command == "help" || command == "--help")
        {
            std::cout
                << "tauSHORA experimental storage laboratory\n"
                   "  cache-file-create PATH SLOTS  Create a new disposable 4096-byte-record cache file\n"
                   "  pool-block-create-paged ID BLOCKS GROUPS  Format with protected HDD paged mapping\n"
                   "  pool-block-create-packed ID BLOCKS GROUPS  Format with packed 4 KiB payloads and checkpointed "
                   "record headers\n"
                   "  pool-block-create-checkpointed ID BLOCKS GROUPS  Format with bounded block-log recovery\n"
                   "  pool-block-create ID BLOCKS GROUPS  Format a pool volume for 4096-byte translation\n"
                   "  pool-block-read ID LBA BLOCKS GROUPS\n"
                   "  pool-block-write ID LBA INPUT GROUPS\n"
                   "  pool-block-discard ID LBA BLOCKS GROUPS\n"
                   "  pool-block-inspect|pool-block-gc|pool-block-scrub ID GROUPS\n"
                   "  inventory                 Read-only sysfs inventory (JSON)\n"
                   "  admin SOCKET COMMAND ...  Manage an active pool export\n"
                   "  pool-balance-plan|pool-balance-status GROUPS\n"
                   "  pool-balance-start running|paused GROUPS  Opt into directory v2 and persistent balance\n"
                   "  pool-balance-step|pool-balance-resume|pool-balance-pause|pool-balance-cancel GROUPS\n"
                   "  report-device PATH        Read-only Linux zone report (JSON)\n"
                   "  demo mirror|raid5|raid6    In-memory durable recovery demo\n"
                   "  inspect IMAGE...          Read-only simulator image inspection\n"
                   "  file-create PATH          Create a new persistent laboratory member file\n"
                   "  file-array-create LAYOUT POOL FILE...  Initialize empty member files\n"
                   "  file-inspect FILE...      Read-only persistent array inspection\n"
                   "  file-volume-create ID zoned|conventional ZONES FILE...\n"
                   "  file-write ID LBA INPUT FILE...  Durably write INPUT bytes\n"
                   "  file-read ID LBA BLOCKS FILE...  Read blocks to binary stdout\n"
                   "  file-replace SLOT NEWFILE FILE...  Persist a replacement intent\n"
                   "  file-repair FILE...       Persist a same-roster repair intent\n"
                   "  file-step FILE...         Execute one bounded maintenance step\n"
                   "  file-resume FILE...       Finish a persisted maintenance job\n"
                   "  native-member-create PATH ZONE_MIB ZONES [METADATA_MIB]  Create a persistent zoned emulator\n"
                   "  linux-member-create --confirm-empty PATH  Label an empty whole Linux host-managed disk\n"
                   "  native-array-create LAYOUT POOL ZONES FILE...  Initialize native placement\n"
                   "  native-array-create-rotating raid5 POOL ZONES [--stripe-unit-kib N] FILE...  Rotate RAID5 data "
                   "and parity in a new paged array\n"
                   "  native-array-create-paged LAYOUT POOL ZONES [--stripe-unit-kib N] FILE...  Use HDD paged "
                   "checksum tables\n"
                   "  native-volume-create ID ZONES FILE...\n"
                   "  native-inspect FILE...    Inspect native volumes (JSON)\n"
                   "  pool-create NAME FILE...  Create protected pool catalog in one native group\n"
                   "  pool-add-group GROUPS --new FILE...  Add a whole native group\n"
                   "  pool-inspect GROUPS       Inspect pool; separate group file lists with --group\n"
                   "  pool-volume-create NAME ZONES GROUPS  Allocate whole zones across groups\n"
                   "  pool-volume-create-in NAME ZONES GROUP_ID GROUPS  Select protection policy\n"
                   "  pool-grow-volume NAME ZONES GROUPS  Append stable logical extents\n"
                   "  pool-read NAME LBA BLOCKS GROUPS | pool-write NAME LBA INPUT GROUPS\n"
                   "  pool-reset NAME ZONE GROUPS | pool-scrub GROUPS\n"
                   "  pool-move-start NAME ZONE TARGET_GROUP GROUPS  Begin cross-group migration\n"
                   "  pool-move-step|pool-move-resume|pool-move-pause|pool-move-cancel GROUPS\n"
                   "  native-write ID LBA INPUT FILE...\n"
                   "  native-read ID LBA BLOCKS FILE...\n"
                   "  native-reset ID ZONE FILE...\n"
                   "  native-grow-pool ZONES FILE...\n"
                   "  native-grow-volume ID ZONES FILE...\n"
                   "  native-scrub FILE...      Verify metadata, log replicas and all data shards\n"
                   "  native-job-start KIND FILE...  Begin persistent scrub or rebalance\n"
                   "  native-job-step FILE...   Advance maintenance through one logical zone\n"
                   "  native-job-pause FILE...  Persist a maintenance pause\n"
                   "  native-job-resume FILE... Finish native scrub/rebalance\n"
                   "  native-job-cancel FILE... Cancel remaining maintenance work\n"
                   "  native-replace SLOT NEWFILE FILE...  Enroll a native replacement (rebuild remains pending)\n"
                   "  native-step FILE...       Advance native rebuild to the next checkpoint\n"
                   "  native-resume FILE...     Finish native data and tail rebuild\n"
                   "  native-pause FILE...      Persist rebuild pause after metadata enrollment\n"
                   "  block-create-paged ID BLOCKS FILE...  Format with protected HDD paged mapping\n"
                   "  block-create-packed ID BLOCKS FILE...  Format with packed 4 KiB payloads and checkpointed record "
                   "headers\n"
                   "  block-create-checkpointed ID BLOCKS FILE...  Format with bounded block-log recovery\n"
                   "  block-create ID BLOCKS FILE...  Format an empty native volume for 4096-byte random I/O\n"
                   "  block-inspect ID FILE...\n"
                   "  block-write ID LBA INPUT FILE...\n"
                   "  block-read ID LBA BLOCKS FILE...\n"
                   "  block-discard ID LBA BLOCKS FILE...\n"
                   "  block-gc ID FILE...       Copy live records and reset one obsolete segment\n"
                   "  block-scrub ID FILE...\n"
                   "Native export uses the VM-only shora_ublk_lab companion. No physical disk initialization is "
                   "available.\n";
        }
        else
        {
            throw error(errc::invalid, "unknown command or arguments; use --help");
        }
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << "shora: " << e.what() << '\n';
        return 1;
    }
}
