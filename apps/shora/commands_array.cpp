#include "commands.hpp"

namespace tau::shora::cli
{
// Native zoned arrays: creation, volumes, I/O, maintenance and member rebuild.
void add_array_commands(std::vector<command>& commands)
{
    commands.push_back({
        {"native-array-create", "native-array-create-rotating"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return (command == "native-array-create" || command == "native-array-create-rotating") && argc >= 6;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            unsigned unit = 0;
            int first_member = 5;
            if (std::string_view(argv[5]) == "--stripe-unit-kib")
            {
                require(argc >= 8, errc::invalid, "--stripe-unit-kib requires a size and members");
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
            require(
                !unit || static_cast<std::size_t>(unit) * config.data_members() <= 512_KiB,
                errc::bounds,
                "full stripe exceeds 512 KiB"
            );
            auto members = native_files(first_member, argc, argv, true);
            stripe_array array(
                checkpoint_store::create(members.metadata, config, argv[3]),
                members.data,
                small_number(argv[4]),
                unit,
                command == "native-array-create-rotating"
            );
            array.close();
        },
    });
    commands.push_back({
        {"native-inspect"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "native-inspect" && argc >= 3;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            auto members = native_files(2, argc, argv, false);
            auto store = checkpoint_store::assemble(members.metadata, false);
            auto pool = store.pool();
            auto sequence = store.sequence();
            auto epoch = store.membership_epoch();
            bool pending = store.maintenance().has_value();
            stripe_array array(std::move(store), members.data);
            std::cout << "{\"pool\":" << json_quote(pool) << ",\"sequence\":" << sequence
                      << ",\"membership_epoch\":" << epoch << ",\"metadata_pending\":" << (pending ? "true" : "false")
                      << ",\"block_size\":" << array.block_size();
            // The logical caps v8 enforces at admission (RFC 0023 3.3).
            const auto layout = array.journal_layout();
            const auto budget = array.checkpoint_budget();
            std::cout << ",\"logical_max_open\":" << layout.logical_max_open
                      << ",\"logical_max_active\":" << layout.logical_max_active
                      << ",\"reserved_spares\":" << layout.reserved_spares
                      << R"(,"checkpoint_budget":{"required_bytes":)" << budget.required_bytes
                      << ",\"limit_bytes\":" << stripe_checkpoint_budget::limit_bytes
                      << ",\"replacement_bytes\":" << budget.replacement_bytes
                      << ",\"fits\":" << (budget.fits() ? "true" : "false") << "},\"volumes\":[";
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
                std::cout << R"(,"paged_checksums":true,"checksum_cached_pages":)" << stats->cached_pages
                          << ",\"checksum_allocator_bytes\":" << stats->allocator_bytes
                          << ",\"checksum_entries\":" << stats->entries;
            }
            std::cout << "}\n";
        },
    });
    commands.push_back({
        {"native-job-start"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "native-job-start" && argc >= 4;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            std::string kind = argv[2];
            require(kind == "scrub" || kind == "rebalance", errc::invalid, "expected scrub or rebalance");
            auto members = native_files(3, argc, argv, true);
            stripe_array array(checkpoint_store::assemble(members.metadata), members.data);
            array.begin_maintenance(
                kind == "scrub" ? stripe_maintenance_kind::scrub : stripe_maintenance_kind::rebalance
            );
            array.close();
        },
    });
    commands.push_back({
        {"native-job-step", "native-job-resume", "native-job-pause", "native-job-cancel"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return (command == "native-job-step" || command == "native-job-resume" || command == "native-job-pause"
                    || command == "native-job-cancel")
                   && argc >= 3;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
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
            array.close();
        },
    });
    commands.push_back({
        {"native-replace"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "native-replace" && argc >= 5;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            auto members = native_files(4, argc, argv, true);
            stripe_array array(checkpoint_store::assemble(members.metadata), members.data);
            auto replacement = native_files(3, 4, argv, true);
            array.begin_replacement(
                {{small_number(argv[2]), {replacement.metadata.front(), replacement.data.front()}}}
            );
            array.close();
        },
    });
    commands.push_back({
        {"native-step", "native-resume", "native-pause"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return (command == "native-step" || command == "native-resume" || command == "native-pause") && argc >= 3;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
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
            array.close();
        },
    });
    commands.push_back({
        {"native-volume-create", "native-grow-volume", "native-reset"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return (command == "native-volume-create" || command == "native-grow-volume" || command == "native-reset")
                   && argc >= 5;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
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
            array.close();
        },
    });
    commands.push_back({
        {"native-grow-pool"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "native-grow-pool" && argc >= 4;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            auto members = native_files(3, argc, argv, true);
            stripe_array array(checkpoint_store::assemble(members.metadata), members.data);
            array.grow_pool(small_number(argv[2]));
            array.close();
        },
    });
    commands.push_back({
        {"native-write"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "native-write" && argc >= 6;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            auto payload = input_file(argv[4]);
            auto members = native_files(5, argc, argv, true);
            stripe_array array(checkpoint_store::assemble(members.metadata), members.data);
            array.write_volume(argv[2], number(argv[3]), payload);
            // A native write completes before it is durable; close() commits it (RFC 0023 7.4).
            array.close();
        },
    });
    commands.push_back({
        {"native-read"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "native-read" && argc >= 6;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            auto members = native_files(5, argc, argv, false);
            stripe_array array(checkpoint_store::assemble(members.metadata, false), members.data);
            auto payload = array.read_volume(argv[2], number(argv[3]), small_number(argv[4]));
            std::cout.write(
                reinterpret_cast<const char*>(payload.data()),
                static_cast<std::streamsize>(payload.size())
            );
            require(static_cast<bool>(std::cout), errc::io, "native output write failed");
        },
    });
    commands.push_back({
        {"native-scrub"},
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            return command == "native-scrub" && argc >= 3;
        },
        [](const invocation& in)
        {
            [[maybe_unused]] const auto& [command, argc, argv] = in;
            auto members = native_files(2, argc, argv, false);
            stripe_array array(checkpoint_store::assemble(members.metadata, false), members.data);
            array.scrub();
        },
    });
}
} // namespace tau::shora::cli
