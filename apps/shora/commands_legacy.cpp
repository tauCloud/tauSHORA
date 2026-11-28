#include "commands.hpp"

namespace tau::shora::cli
{
// Commands for the legacy logical engine; removed with the legacy formats.
void add_legacy_commands(std::vector<command>& commands)
{
    commands.push_back({
        {"inspect"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "inspect" && argc >= 3;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            std::vector<std::shared_ptr<storage_device>> devices;
            for (int i = 2; i < argc; ++i)
            {
                devices.push_back(
                    std::make_shared<memory_device>(load_media(argv[i]), std::make_shared<simulation_scheduler>())
                );
            }
            auto store = checkpoint_store::assemble(devices, false);
            inspect(store);
        },
    });
    commands.push_back({
        {"file-create"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "file-create" && argc == 3;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            auto device = file_device::create(argv[2], checkpoint_store::media_size);
            std::cout << "{\"member\":" << json_quote(device->identity()) << ",\"bytes\":" << device->size() << "}\n";
        },
    });
    commands.push_back({
        {"file-array-create"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "file-array-create" && argc >= 6;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            auto config = layout_config(argv[2], static_cast<std::uint32_t>(argc - 4));
            auto devices = files(4, argc, argv, true);
            {
                legacy_engine engine(checkpoint_store::create(devices, config, argv[3]), device_geometry{}, 8);
            }
            inspect(checkpoint_store::assemble(devices, false));
        },
    });
    commands.push_back({
        {"file-inspect"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "file-inspect" && argc >= 3;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            inspect(checkpoint_store::assemble(files(2, argc, argv, false), false));
        },
    });
    commands.push_back({
        {"file-replace"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "file-replace" && argc >= 5;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            auto store = checkpoint_store::assemble(files(4, argc, argv, true));
            store.begin_replacement({{small_number(argv[2]), file_device::open(argv[3], true)}});
            inspect(store);
        },
    });
    commands.push_back({
        {"file-repair"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "file-repair" && argc >= 3;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            auto store = checkpoint_store::assemble(files(2, argc, argv, true));
            store.begin_repair();
            inspect(store);
        },
    });
    commands.push_back({
        {"file-step", "file-resume"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return (command == "file-step" || command == "file-resume") && argc >= 3;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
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
        },
    });
    commands.push_back({
        {"file-volume-create"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "file-volume-create" && argc >= 6;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            std::string mode = argv[3];
            require(mode == "zoned" || mode == "conventional", errc::invalid, "invalid volume mode");
            legacy_engine engine(checkpoint_store::assemble(files(5, argc, argv, true)));
            engine.create_volume(
                argv[2],
                mode == "zoned" ? volume_mode::zoned : volume_mode::conventional,
                small_number(argv[4])
            );
        },
    });
    commands.push_back({
        {"file-write"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "file-write" && argc >= 6;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            auto payload = input_file(argv[4]);
            legacy_engine engine(checkpoint_store::assemble(files(5, argc, argv, true)));
            engine.write(argv[2], number(argv[3]), payload);
        },
    });
    commands.push_back({
        {"file-read"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "file-read" && argc >= 6;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            legacy_engine engine(checkpoint_store::assemble(files(5, argc, argv, false), false));
            auto payload = engine.read(argv[2], number(argv[3]), small_number(argv[4]));
            std::cout.write(
                reinterpret_cast<const char*>(payload.data()),
                static_cast<std::streamsize>(payload.size())
            );
            require(bool(std::cout), errc::io, "output write failed");
        },
    });
}
} // namespace tau::shora::cli
