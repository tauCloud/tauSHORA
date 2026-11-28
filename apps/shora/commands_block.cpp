#include "commands.hpp"

namespace tau::shora::cli
{
// Translated block volumes on arrays and pools.
void add_block_commands(std::vector<command>& commands)
{
    commands.push_back({
        {"pool-block-create", "pool-block-create-paged", "pool-block-create-checkpointed", "pool-block-create-packed"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return (command == "pool-block-create" || command == "pool-block-create-paged"
                    || command == "pool-block-create-checkpointed" || command == "pool-block-create-packed")
                   && argc >= 5;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            auto pool = std::make_shared<storage_pool>(pool_arrays(4, argc, argv, true));
            block_volume block(
                pool,
                argv[2],
                number(argv[3]),
                command != "pool-block-create",
                command == "pool-block-create-checkpointed" || command == "pool-block-create-packed",
                command == "pool-block-create-packed"
            );
        },
    });
    commands.push_back({
        {"pool-block-read", "pool-block-write", "pool-block-discard"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return (command == "pool-block-read" || command == "pool-block-write" || command == "pool-block-discard")
                   && argc >= 6;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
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
        },
    });
    commands.push_back({
        {"pool-block-inspect", "pool-block-gc", "pool-block-scrub"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return (command == "pool-block-inspect" || command == "pool-block-gc" || command == "pool-block-scrub")
                   && argc >= 4;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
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
        },
    });
    commands.push_back({
        {"block-create", "block-create-paged", "block-create-checkpointed", "block-create-packed"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return (command == "block-create" || command == "block-create-paged"
                    || command == "block-create-checkpointed" || command == "block-create-packed")
                   && argc >= 5;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            auto members = native_files(4, argc, argv, true);
            block_volume block(
                std::make_unique<stripe_array>(checkpoint_store::assemble(members.metadata), members.data),
                argv[2],
                number(argv[3]),
                command != "block-create",
                command == "block-create-checkpointed" || command == "block-create-packed",
                command == "block-create-packed"
            );
        },
    });
    commands.push_back({
        {"block-read", "block-write", "block-discard"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return (command == "block-read" || command == "block-write" || command == "block-discard") && argc >= 6;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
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
        },
    });
    commands.push_back({
        {"block-inspect", "block-gc", "block-scrub"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return (command == "block-inspect" || command == "block-gc" || command == "block-scrub") && argc >= 4;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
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
        },
    });
}
} // namespace tau::shora::cli
