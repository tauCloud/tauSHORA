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
        {"cache-file-create"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "cache-file-create" && argc == 4;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            auto slots = number(argv[3]);
            auto size = record_cache::media_size(slots);
            auto cache = record_cache::create_empty(file_device::create(argv[2], size), slots);
            std::cout << "{\"mode\":\"disposable-write-through\",\"slots\":" << cache->stats().slots << "}\n";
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
            return command == "native-member-create" && (argc == 5 || argc == 6);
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
            physical_geometry g{512, mib * 2048, mib * 2048, 0, 0};
            auto metadata_bytes = argc == 6 ? checked_mul(number(argv[5]), 1024 * 1024) : 64ULL * 1024 * 1024;
            auto d = file_zoned_device::create(argv[2], g, small_number(argv[4]), metadata_bytes);
            std::cout << "{\"member\":" << json_quote(d->identity()) << ",\"zone_bytes\":" << mib * 1024 * 1024
                      << "}\n";
        },
    });
}
} // namespace tau::shora::cli
