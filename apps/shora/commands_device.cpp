#include "commands.hpp"

namespace tau::shora::cli
{
// Device discovery, member creation, cache files and the control socket client.
void add_device_commands(std::vector<command>& commands)
{
    commands.push_back({
        {"admin"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "admin" && argc >= 4;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            std::vector<std::string> arguments;
            for (int i = 3; i < argc; ++i)
            {
                arguments.emplace_back(argv[i]);
            }
            std::cout << control_request(argv[2], arguments) << '\n';
        },
    });
    commands.push_back({
        {"inventory"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "inventory" && argc == 2;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            std::cout << inventory_json() << '\n';
        },
    });
    commands.push_back({
        {"report-device"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "report-device" && argc == 3;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            std::cout << report_device_json(argv[2]) << '\n';
        },
    });
    commands.push_back({
        {"cache-file-create", "cache-file-plan"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return (command == "cache-file-create" && argc == 4) || (command == "cache-file-plan" && argc == 3);
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            const auto slots = number(argv[argc - 1]);
            const auto size = record_cache::media_size(slots);
            if (command == "cache-file-create")
            {
                record_cache::create_empty(file_device::create(argv[2], size), slots);
            }
            std::cout << R"({"mode":"disposable-write-through","slots":)" << slots << R"(,"payload_bytes":)"
                      << slots * record_cache::page_size << R"(,"media_bytes":)" << size << R"(,"file_bytes":)"
                      << size + file_device::data_offset << "}\n";
        },
    });
    commands.push_back({
        {"demo"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "demo" && argc == 3;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            // Write a zoned and a translated volume on an in-memory native array, drop as
            // many members as the layout tolerates, then reassemble from the rest.
            std::string layout = argv[2];
            auto config = layout_config(layout);
            constexpr std::uint32_t sector = 4096;
            constexpr std::uint32_t zones = 8;
            auto scheduler = std::make_shared<simulation_scheduler>();
            std::vector<std::shared_ptr<media_image>> metadata;
            std::vector<std::shared_ptr<zoned_media_image>> data;
            for (std::uint32_t i = 0; i < config.members; ++i)
            {
                metadata.push_back(
                    std::make_shared<media_image>(
                        "demo-disk-" + std::to_string(i),
                        checkpoint_store::media_size + 12_MiB
                    )
                );
                data.push_back(
                    std::make_shared<zoned_media_image>(
                        "demo-disk-" + std::to_string(i),
                        physical_geometry{sector, 32, 28, 2, 4},
                        zones
                    )
                );
            }
            auto connect = [&](std::uint32_t first, std::shared_ptr<simulation_scheduler> clock)
            {
                std::vector<std::shared_ptr<storage_device>> meta;
                std::vector<std::shared_ptr<zoned_device>> disks;
                for (std::uint32_t i = first; i < config.members; ++i)
                {
                    meta.push_back(std::make_shared<memory_device>(metadata[i], clock));
                    disks.push_back(std::make_shared<memory_zoned_device>(data[i], clock));
                }
                return std::pair{meta, disks};
            };
            const byte_buffer zoned_payload(sector, 0x5a);
            const byte_buffer block_payload(4096, 0xa5);
            {
                auto [meta, disks] = connect(0, scheduler);
                auto array = std::make_shared<stripe_array>(
                    checkpoint_store::create(meta, config, "demo-pool"),
                    disks,
                    zones - 1,
                    2 * sector
                );
                array->create_volume("native", 2);
                array->create_volume("block", 4);
                array->append_volume("native", 0, zoned_payload);
                block_volume block(array, "block", 8);
                block.write(3, block_payload);
                block.flush();
            }
            auto [meta, disks] = connect(config.parity(), std::make_shared<simulation_scheduler>());
            auto recovered = std::make_shared<stripe_array>(checkpoint_store::assemble(meta), disks);
            block_volume block(recovered, "block");
            require(
                recovered->read_volume("native", 0, 1) == zoned_payload && block.read(3, 1) == block_payload,
                errc::corrupt,
                "demo recovery failed"
            );
            std::cout << R"({"backend":"experimental-memory-native","layout":)" << json_quote(layout)
                      << ",\"lost_members\":" << config.parity() << R"(,"recovered":true,"writable":)"
                      << (recovered->writable() ? "true" : "false") << "}\n";
        },
    });
    commands.push_back({
        {"linux-member-create"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "linux-member-create" && argc == 4 && std::string(argv[2]) == "--confirm-empty";
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            auto d = linux_zoned_device::create_empty(argv[3]);
            std::cout << "{\"member\":" << json_quote(d->identity())
                      << ",\"zone_bytes\":" << d->geometry().zone_blocks * d->geometry().block_size << "}\n";
        },
    });
    commands.push_back({
        {"native-member-create"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "native-member-create" && (argc == 5 || argc == 6 || argc == 7);
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            auto mib = number(argv[3]);
            require(
                mib && mib <= 256 && (mib & (mib - 1)) == 0,
                errc::bounds,
                "zone MiB must be a power of two up to 256"
            );
            const auto sector = argc == 7 ? small_number(argv[6]) : 512U;
            require(sector == 512 || sector == 4096, errc::bounds, "sector size must be 512 or 4096 bytes");
            const auto blocks = mib * 1_MiB / sector;
            physical_geometry g{sector, blocks, blocks, 0, 0};
            auto metadata_bytes = argc >= 6 ? checked_mul(number(argv[5]), 1_MiB) : 64_MiB;
            auto d = file_zoned_device::create(argv[2], g, small_number(argv[4]), metadata_bytes);
            std::cout << "{\"member\":" << json_quote(d->identity()) << ",\"zone_bytes\":" << mib * 1024_KiB << "}\n";
        },
    });
}
} // namespace tau::shora::cli
