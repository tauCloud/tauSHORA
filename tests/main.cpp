#include "support/cases.hpp"
#include "support/harness.hpp"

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

int main(int argc, char** argv)
{
    using namespace tau::shora;
    using namespace tau::shora::test;
    try
    {
        const std::vector<std::pair<const char*, std::function<void()>>> cases{
            {"pool balance faults mirror complete", [] { pool_balance_faults(0, false); }},
            {"pool balance faults mirror cancel", [] { pool_balance_faults(0, true); }},
            {"pool balance faults raid5 complete", [] { pool_balance_faults(1, false); }},
            {"pool balance faults raid5 cancel", [] { pool_balance_faults(1, true); }},
            {"pool balance faults raid6 complete", [] { pool_balance_faults(2, false); }},
            {"pool balance faults raid6 cancel", [] { pool_balance_faults(2, true); }},
            {"pool balance format", pool_balance_format_tests},
            {"pool balance", pool_balance_tests},
            {"live pool replacement enrollment faults", live_pool_replacement_enrollment_faults},
            {"live pool replacement restarts", live_pool_replacement_restarts},
            {"live pool replacement concurrency", live_pool_replacement_concurrency},
            {"live pool replacement", live_pool_replacement_tests},
            {"checkpointed large summary", checkpointed_large_summary},
            {"checkpointed format", checkpointed_format_faults},
            {"fragment reads and writeback", fragment_and_writeback_tests},
            {"joined block checkpoints", joined_block_checkpoints},
            {"packed array faults", [] { paged_block_faults(true, true, true); }},
            {"packed pool faults", [] { pool_block_faults(true, true, true, true); }},
            {"checkpointed boundaries", checkpointed_recovery_boundaries},
            {"checkpointed array faults", [] { paged_block_faults(true, true); }},
            {"checkpointed pool faults", [] { pool_block_faults(true, true, true); }},
            {"checkpointed scaling", [] { paged_block_scaling(true); }},
            {"checkpointed rebuild", [] { paged_block_rebuild(true); }},
            {"checkpointed concurrency", [] { paged_block_concurrency(true, true); }},
            {"checkpointed block", [] { paged_block_tests(true); }},
            {"control socket", control_socket_tests},
            {"control concurrency", control_concurrency_tests},
            {"live pool leases", live_pool_lease_tests},
            {"live pool faults", [] { native_pool_faults(true); }},
            {"double paged array faults", [] { paged_block_faults(true); }},
            {"double paged pool faults", [] { pool_block_faults(true, true); }},
            {"native checksums concurrency", [] { paged_block_concurrency(true); }},
            {"native checksums rebuild faults", native_checksum_rebuild_faults},
            {"native checksums geometry", native_checksum_geometry},
            {"RAID6 geometry history", raid6_geometry_history},
            {"native checksums faults", native_checksum_faults},
            {"native checksums batches", native_checksum_batches},
            {"native checksums scaling", native_checksum_scaling},
            {"native checksums rebuild", native_checksum_rebuild},
            {"native checksums pool", native_checksum_pool},
            {"paged pool block faults", [] { pool_block_faults(true); }},
            {"paged block concurrency", [] { paged_block_concurrency(); }},
            {"paged block rebuild", [] { paged_block_rebuild(); }},
            {"paged block rebuild faults", paged_block_rebuild_faults},
            {"paged block scaling", [] { paged_block_scaling(); }},
            {"paged block", [] { paged_block_tests(); }},
            {"paged block faults", [] { paged_block_faults(); }},
            {"batched metadata IO",
             []
             {
                 batched_metadata_io();
                 cold_metadata_replica_distribution();
             }},
            {"parallel checkpoint fault", parallel_checkpoint_fault},
            {"paged index", paged_index_tests},
            {"paged index faults", paged_index_faults},
            {"base", base_tests},
            {"device", device_tests},
            {"file device", file_device_tests},
            {"physical zones", physical_zone_tests},
            {"pool block open budget", pool_block_open_budget},
            {"physical report hot paths", physical_report_hot_paths},
            {"raid", raid_tests},
            {"store faults", store_faults},
            {"file zoned", file_zoned_tests},
            {"Linux guards", linux_guard_tests},
            {"store corruption", corrupt_store_tests},
            {"engine", engine_tests},
            {"block pressure", block_pressure},
            {"member maintenance", maintenance_tests},
            {"maintenance step restarts", maintenance_step_restarts},
            {"maintenance faults", maintenance_faults},
            {"corrupt rebuild progress", corrupt_rebuild_progress},
            {"native stripe streaming",
             []
             {
                 native_stripe_stream_tests();
                 native_stripe_large_run();
                 native_stripe_verify_on_read();
                 native_stripe_pipeline();
             }},
            {"native placement", native_tests},
            {"native faults", native_faults},
            {"native volumes", native_volume_tests},
            {"native replicated tails", native_tail_tests},
            {"native replacement", native_replacement_tests},
            {"native replacement faults", native_replacement_faults},
            {"native replacement interference", native_replacement_interference},
            {"native replacement foreground", native_replacement_foreground_faults},
            {"native replacement resources", native_replacement_resources},
            {"native replacement scan budget", native_replacement_scan_budget},
            {"native replacement scan mutations", native_replacement_scan_mutations},
            {"record cache", record_cache_tests},
            {"block cache", block_cache_tests},
            {"deferred IO", deferred_io_tests},
            {"incremental GC", incremental_gc_tests},
            {"physical block", physical_block_tests},
            {"physical block faults", [] { physical_block_faults(false); }},
            {"cache HDD faults", [] { physical_block_faults(true); }},
            {"shared native volumes", shared_native_volume_tests},
            {"native multi-group pool", native_pool_tests},
            {"full-zone append bounds", full_zone_append_bounds},
            {"pool frontend", pool_frontend_tests},
            {"pool block translation", pool_block_tests},
            {"pool block faults", [] { pool_block_faults(); }},
            {"native multi-group faults", [] { native_pool_faults(); }},
            {"native multi-group format", native_pool_format_faults},
            {"native maintenance", native_maintenance_tests},
            {"native maintenance faults", native_maintenance_faults},
            {"native maintenance preemption", native_maintenance_preemption},
            {"engine crashes", engine_crashes},
            {"oracle histories", oracle_histories},
            {"frontend", frontend_tests},
            {"paged checksum width", paged_checksum_width},
            {"maintenance index replicas", maintenance_index_replicas},
            {"maintenance index foreground write", maintenance_index_foreground_write},
            {"offline translated growth", offline_translated_growth}
        };
        unsigned shard = 0, shards = 1;
        bool list = argc == 2 && std::string_view(argv[1]) == "--list";
        bool partitioned = argc >= 2 && std::string_view(argv[1]) == "--shard";
        if (partitioned)
        {
            require(
                argc == 4 || (argc == 5 && std::string_view(argv[4]) == "--list"),
                errc::invalid,
                "usage: --shard INDEX COUNT [--list]"
            );
            auto number = [](const char* text)
            {
                unsigned result = 0;
                std::string_view value(text);
                auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
                require(
                    error == std::errc{} && end == value.data() + value.size(),
                    errc::invalid,
                    "invalid shard number"
                );
                return result;
            };
            shard = number(argv[2]);
            shards = number(argv[3]);
            list = argc == 5;
            require(shards && shards <= cases.size() && shard < shards, errc::bounds, "invalid test shard");
        }
        else
        {
            require(argc <= 2, errc::invalid, "usage: [FILTER | --list | --shard INDEX COUNT [--list]]");
        }
        bool selected = false;
        for (std::size_t i = 0; i < cases.size(); ++i)
        {
            const auto& [name, run] = cases[i];
            if (partitioned ? i % shards != shard
                            : (!list && argc == 2 && std::string(name).find(argv[1]) == std::string::npos))
            {
                continue;
            }
            selected = true;
            if (list)
            {
                std::cout << name << '\n';
                continue;
            }
            std::cout << "RUN " << name << std::endl;
            run();
        }
        if (list)
        {
            return 0;
        }
        check(selected, "test filter must select at least one test");
        std::cout << "PASS " << checks << " assertions\n";
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << "FAIL after " << checks << " assertions: " << e.what() << '\n';
        return 1;
    }
}
