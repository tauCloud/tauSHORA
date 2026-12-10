#include "commands.hpp"

namespace tau::shora::cli
{
// Multi-group pools: volumes, I/O, migration and automatic balance.
void add_pool_commands(std::vector<command>& commands)
{
    commands.push_back({
        {"pool-create"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "pool-create" && argc >= 4;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            auto groups = pool_arrays(3, argc, argv, true);
            require(groups.size() == 1, errc::invalid, "create a pool with one catalog anchor group");
            auto pool = storage_pool::create(groups[0], argv[2]);
            inspect_pool(*pool);
            pool->close();
        },
    });
    commands.push_back({
        {"pool-add-group"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "pool-add-group" && argc >= 5;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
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
            pool.close();
        },
    });
    commands.push_back({
        {"pool-inspect"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "pool-inspect" && argc >= 3;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            storage_pool pool(pool_arrays(2, argc, argv, false));
            inspect_pool(pool);
        },
    });
    commands.push_back({
        {"pool-balance-plan", "pool-balance-status"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return (command == "pool-balance-plan" || command == "pool-balance-status") && argc >= 3;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            storage_pool pool(pool_arrays(2, argc, argv, false));
            std::cout
                << (command == "pool-balance-plan" ? lab::balance_plan_json(pool) : lab::balance_status_json(pool))
                << '\n';
        },
    });
    commands.push_back({
        {"pool-balance-start"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "pool-balance-start" && argc >= 4;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            std::string mode = argv[2];
            require(mode == "paused" || mode == "running", errc::invalid, "balance start requires paused or running");
            storage_pool pool(pool_arrays(3, argc, argv, true));
            pool.begin_balance(pool.sequence(), {}, mode == "paused");
            pool.close();
            std::cout << lab::balance_status_json(pool) << '\n';
        },
    });
    commands.push_back({
        {"pool-balance-step", "pool-balance-resume", "pool-balance-pause", "pool-balance-cancel"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return (command == "pool-balance-step" || command == "pool-balance-resume"
                    || command == "pool-balance-pause" || command == "pool-balance-cancel")
                   && argc >= 3;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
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
            // Pool writes complete before they are durable (RFC 0023 2.2): close() commits them.
            pool.close();
            std::cout << lab::balance_status_json(pool) << '\n';
        },
    });
    commands.push_back({
        {"pool-volume-create", "pool-grow-volume", "pool-reset"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return (command == "pool-volume-create" || command == "pool-grow-volume" || command == "pool-reset")
                   && argc >= 5;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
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
            pool.close();
        },
    });
    commands.push_back({
        {"pool-volume-create-in"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "pool-volume-create-in" && argc >= 6;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            storage_pool pool(pool_arrays(5, argc, argv, true));
            pool.create_volume(argv[2], small_number(argv[3]), argv[4]);
            pool.close();
        },
    });
    commands.push_back({
        {"pool-read"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "pool-read" && argc >= 6;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            storage_pool pool(pool_arrays(5, argc, argv, false));
            auto bytes = pool.read(argv[2], number(argv[3]), small_number(argv[4]));
            std::cout.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            require(static_cast<bool>(std::cout), errc::io, "pool output write failed");
        },
    });
    commands.push_back({
        {"pool-write"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "pool-write" && argc >= 6;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            auto bytes = input_file(argv[4]);
            storage_pool pool(pool_arrays(5, argc, argv, true));
            pool.write(argv[2], number(argv[3]), bytes);
            pool.close();
        },
    });
    commands.push_back({
        {"pool-move-start"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "pool-move-start" && argc >= 6;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            storage_pool pool(pool_arrays(5, argc, argv, true));
            pool.begin_move(argv[2], small_number(argv[3]), argv[4]);
            pool.close();
        },
    });
    commands.push_back({
        {"pool-move-step", "pool-move-resume", "pool-move-pause", "pool-move-cancel", "pool-scrub"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return (command == "pool-move-step" || command == "pool-move-resume" || command == "pool-move-pause"
                    || command == "pool-move-cancel" || command == "pool-scrub")
                   && argc >= 3;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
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
            if (command != "pool-scrub")
            {
                pool.close();
            }
        },
    });
}
} // namespace tau::shora::cli
