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
#ifdef __GLIBC__
#include <malloc.h>
#endif

int main(int argc, char** argv)
{
    using namespace tau::shora;
    using namespace tau::shora::test;
#ifdef __GLIBC__
    // Fault loops copy 12 MiB metadata rigs at every cut point. Above the mmap threshold glibc maps
    // each copy fresh and unmaps it on free, so the suite spent most of its time in kernel page
    // faults. Keep such blocks on the heap and stop trimming it back after every free.
    mallopt(M_MMAP_THRESHOLD, 32 << 20);
    mallopt(M_TRIM_THRESHOLD, 1 << 30);
#endif
    try
    {
        if (argc > 1 && std::string_view(argv[1]) == "--whole")
        {
            shorafs_whole_run(argc, argv);
            return 0;
        }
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
            {"packed array faults", [] { paged_block_faults(true); }},
            {"packed pool faults", [] { pool_block_faults(true); }},
            {"checkpointed boundaries", checkpointed_recovery_boundaries},
            {"checkpointed array faults", [] { paged_block_faults(); }},
            {"checkpointed pool faults", [] { pool_block_faults(); }},
            {"checkpointed scaling", paged_block_scaling},
            {"checkpointed rebuild", paged_block_rebuild},
            {"checkpointed concurrency", paged_block_concurrency},
            {"checkpointed block", paged_block_tests},
            {"control socket", control_socket_tests},
            {"control concurrency", control_concurrency_tests},
            {"live pool leases", live_pool_lease_tests},
            {"live pool faults", [] { native_pool_faults(true); }},
            {"native checksums rebuild faults", native_checksum_rebuild_faults},
            {"native checksums geometry", native_checksum_geometry},
            {"RAID6 geometry history", raid6_geometry_history},
            {"native checksums faults", native_checksum_faults},
            {"native checksums batches", native_checksum_batches},
            {"native checksums scaling", native_checksum_scaling},
            {"native checksums rebuild", native_checksum_rebuild},
            {"native checksums pool", native_checksum_pool},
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
            {"write log media", write_log_media_tests},
            {"write log corruption", write_log_corruption_tests},
            {"write log cuts", write_log_cut_tests},
            {"write log fence", write_log_fence_tests},
            {"write log fence cuts", write_log_fence_cuts},
            {"write log replay", logged_session_tests},
            {"write log reads", logged_read_tests},
            {"write log mixed", logged_mixed_tests},
            {"write log single mixed cuts", [] { logged_mixed_cuts(false); }},
            {"write log mirror mixed cuts", [] { logged_mixed_cuts(true); }},
            {"write log direct", logged_direct_tests},
            {"write log reference cuts RAID10", [] { logged_direct_cuts(0); }},
            {"write log reference cuts RAID5", [] { logged_direct_cuts(1); }},
            {"write log reference cuts RAID6", [] { logged_direct_cuts(2); }},
            {"write log drain", logged_drain_tests},
            {"write log steps", logged_step_tests},
            {"write log large turns", logged_install_tests},
            {"write log slot deltas", logged_delta_tests},
            {"write log fold cuts", logged_fold_cuts},
            {"write log large cuts RAID10 deltas", [] { logged_delta_cuts(0); }},
            {"write log large cuts RAID5 deltas", [] { logged_delta_cuts(1); }},
            {"write log large cuts RAID6 deltas", [] { logged_delta_cuts(2); }},
            {"write log shared turns", logged_turn_tests},
            {"write log large cuts RAID10", [] { logged_install_cuts(0); }},
            {"write log large cuts RAID5", [] { logged_install_cuts(1); }},
            {"write log large cuts RAID6", [] { logged_install_cuts(2); }},
            {"write log read repair", logged_repair_tests},
            {"write log repair cuts RAID10", [] { logged_repair_cuts(0); }},
            {"write log repair cuts RAID5", [] { logged_repair_cuts(1); }},
            {"write log repair cuts RAID6", [] { logged_repair_cuts(2); }},
            {"write log scrub preflight", logged_scrub_tests},
            {"write log scrub cuts RAID10", [] { logged_scrub_cuts(0); }},
            {"write log scrub cuts RAID5", [] { logged_scrub_cuts(1); }},
            {"write log scrub cuts RAID6", [] { logged_scrub_cuts(2); }},
            {"write log scrub remap cuts RAID10", [] { logged_scrub_cuts(0, true); }},
            {"write log scrub remap cuts RAID5", [] { logged_scrub_cuts(1, true); }},
            {"write log scrub remap cuts RAID6", [] { logged_scrub_cuts(2, true); }},
            {"write log arena limits", logged_arena_tests},
            {"write log single step cuts", [] { logged_step_cuts(false); }},
            {"write log mirror step cuts", [] { logged_step_cuts(true); }},
            {"write log single drain cuts", [] { logged_drain_cuts(false, false); }},
            {"write log mirror drain cuts", [] { logged_drain_cuts(true, false); }},
            {"write log single detach cuts", [] { logged_drain_cuts(false, true); }},
            {"write log mirror detach cuts", [] { logged_drain_cuts(true, true); }},
            {"write log single replay cuts", [] { logged_session_cuts(false); }},
            {"write log mirror replay cuts", [] { logged_session_cuts(true); }},
            {"store faults", store_faults},
            {"file zoned", file_zoned_tests},
            {"Linux guards", linux_guard_tests},
            {"store corruption", corrupt_store_tests},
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
             }},
            {"native placement", native_tests},
            {"native faults", native_faults},
            {"native volumes", native_volume_tests},
            {"native replicated tails", native_tail_tests},
            {"native v9 capacity", native_v9_capacity_tests},
            {"native v9 overlays", native_v9_overlay_tests},
            {"native v9 migration", test_v9_migration},
            {"native v9 map", native_v9_map_tests},
            {"native v9 recovery", native_v9_recovery_tests},
            {"native offline media audit", native_audit_tests},
            {"native scrub report", native_scrub_tests},
            {"metadata repair", metadata_repair_tests},
            {"metadata cuts RAID10", [] { metadata_repair_cuts(0); }},
            {"metadata cuts RAID5", [] { metadata_repair_cuts(1); }},
            {"metadata cuts RAID6", [] { metadata_repair_cuts(2); }},
            {"scrub repair bands", scrub_repair_tests},
            {"scrub repair cuts RAID10", [] { scrub_repair_cuts(0); }},
            {"scrub repair cuts RAID5", [] { scrub_repair_cuts(1); }},
            {"scrub repair cuts RAID6", [] { scrub_repair_cuts(2); }},
            {"scrub repair files", [] { scrub_repair_files(false); }},
            {"read repair files", [] { scrub_repair_files(true); }},
            {"read repair bands", read_repair_tests},
            {"read repair workers", read_repair_workers},
            {"read repair cuts RAID10", [] { scrub_repair_cuts(0, true); }},
            {"read repair cuts RAID5", [] { scrub_repair_cuts(1, true); }},
            {"read repair cuts RAID6", [] { scrub_repair_cuts(2, true); }},
            {"native v9 rebuild", native_v9_rebuild_tests},
            {"native v9 tails", v9_tail_tests},
            {"shoraFS open batches", shorafs_open_tests},
            {"shoraFS v9", shorafs_v9_tests},
            {"shoraFS jobs", shorafs_job_tests},
            {"shoraFS read hints", shorafs_read_hint_tests},
            {"shoraFS request stats", shorafs_request_stats_tests},
            {"native replacement", native_replacement_tests},
            {"native replacement faults", native_replacement_faults},
            {"native replacement interference", native_replacement_interference},
            {"native replacement foreground", native_replacement_foreground_faults},
            {"native replacement resources", native_replacement_resources},
            {"native replacement checkpoint budget", native_replacement_checkpoint_budget},
            {"native replacement index budget", native_replacement_index_budget},
            {"native replacement index concurrency", native_replacement_index_concurrency},
            {"native replacement scan budget", native_replacement_scan_budget},
            {"native replacement scan mutations", native_replacement_scan_mutations},
            {"record cache", record_cache_tests},
            {"file cache hot reads", file_cache_hot_reads},
            {"file cache manual selections", file_cache_manual},
            {"file cache concurrent invalidation", file_cache_invalidation},
            {"file cache pressure", file_cache_pressure},
            {"file cache native snapshots", file_cache_native},
            {"block cache", block_cache_tests},
            {"RAID10 random cache", random_cache_raid10},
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
            {"native multi-group faults", [] { native_pool_faults(); }},
            {"native multi-group format", native_pool_format_faults},
            {"native maintenance", native_maintenance_tests},
            {"native maintenance faults", native_maintenance_faults},
            {"native maintenance preemption", native_maintenance_preemption},
            {"paged checksum width", paged_checksum_width},
            {"maintenance index replicas", maintenance_index_replicas},
            {"maintenance index foreground write", maintenance_index_foreground_write},
            {"offline translated growth", offline_translated_growth},
            {"core results", result_tests},
            {"core byte IO", byte_io_tests},
            {"volatile write cache", volatile_cache_tests},
            {"pointer models", pointer_model_tests},
            {"file zoned flushes", file_zoned_flush_tests},
            {"native power-cut policies", native_power_cut_policies},
            {"four-member software cuts", four_member_power_cuts},
            {"shoraFS transactions", shorafs_tests},
            {"shoraFS whole model", shorafs_whole_tests},
            {"shoraFS POSIX", shorafs_posix_tests},
            {"shoraFS cuts", shorafs_cut_tests},
            {"shoraFS sync commands", shorafs_sync_tests},
            {"shoraFS sync cuts", shorafs_sync_cuts},
            {"shoraFS sync barriers RAID10", [] { shorafs_barrier_tests(0); }},
            {"shoraFS sync barriers RAID5", [] { shorafs_barrier_tests(1); }},
            {"shoraFS sync barriers RAID6", [] { shorafs_barrier_tests(2); }},
            {"shoraFS stage sync", shorafs_stage_sync},
            {"shoraFS stage reads", shorafs_stage_reads},
            {"shoraFS GC and cache", shorafs_gc_tests},
            {"shoraFS staging", shorafs_staging_tests},
            {"shoraFS dirty set", shorafs_dirty_set_tests},
            {"shoraFS recent writes", shorafs_recent_write_tests},
            {"shoraFS read ahead", fs_read_ahead_tests},
            {"shoraFS attributes", filesystem_attributes},
            {"shoraFS Format 3", shorafs_format3_tests},
            {"shoraFS snapshot model", shorafs_snapshot_model_tests},
            {"shoraFS version history model", shorafs_history_model_tests},
            {"shoraFS history records", shorafs_history_tests},
            {"shoraFS history traces", shorafs_history_traces},
            {"shoraFS history splits", shorafs_history_splits},
            {"shoraFS history cuts", shorafs_history_cuts},
            {"shoraFS growth", shorafs_growth_tests},
            {"shoraFS extent tree", shorafs_tree_tests},
            {"shoraFS directory cursors", shorafs_directory_tests},
            {"shoraFS split cache", shorafs_split_cache_tests},
            {"shoraFS fsck", shorafs_fsck_tests},
            {"shoraFS offline verification", shorafs_verify_tests},
            {"shoraFS tiers at 95 percent", shorafs_tier_tests},
            {"native-raid-staging", native_raid_staging_tests},
            {"file zoned retire", file_zoned_retire_tests},
            {"timed device model", timed_device_tests},
            {"native timing-model smoke", native_model_smoke},
            {"journal codec", journal_format_tests},
            {"journal scan faults", journal_scan_faults},
            {"journal merge", journal_merge_tests},
            {"journal runtime", journal_runtime_tests},
            {"journal faults RAID0x3", [] { journal_runtime_faults(0); }},
            {"journal faults mirror", [] { journal_runtime_faults(1); }},
            {"journal faults RAID5x3", [] { journal_runtime_faults(2); }},
            {"journal faults RAID5x4", [] { journal_runtime_faults(3); }},
            {"journal faults RAID6x4", [] { journal_runtime_faults(4); }},
            {"journal faults RAID6x5", [] { journal_runtime_faults(5); }},
            {"journal faults RAID10x4", [] { journal_runtime_faults(6); }},
            {"paged index deferred", paged_index_deferred_tests},
            {"paged index deferred oracle", paged_index_deferred_oracle},
            {"paged index immediate golden", paged_index_immediate_golden},
            {"native format v8", native_format_tests},
            {"band allocator", band_allocator_tests},
            {"native zone limits", native_zone_limits},
            {"native zone runtime", native_zone_runtime},
            {"native band B1 faults mirror", [] { native_band_b1_faults(0); }},
            {"native band B1 faults RAID5x3", [] { native_band_b1_faults(1); }},
            {"native band B1 faults RAID6x4", [] { native_band_b1_faults(2); }},
            {"native journal replay", native_journal_tests},
            {"native journal checkpoint faults", native_journal_checkpoint_faults},
            {"native journal membership faults", native_journal_membership_faults},
            {"native journal tail faults", native_journal_tail_faults},
            {"native journal dirty tails", native_journal_dirty_tails},
            {"native tail checkpoint faults", native_tail_checkpoint_faults},
            {"native index journal", native_index_journal_tests},
            {"native index journal faults", native_index_journal_faults},
            {"native index journal full arena", native_index_journal_full_arena},
            {"native band release journal", native_band_release_journal},
            {"journal replay contract", journal_replay_contract_tests},
            {"native writeback contract", native_writeback_contract},
            {"native volatile cache faults mirror", [] { native_volatile_cache_faults(0); }},
            {"native volatile cache faults RAID5x3", [] { native_volatile_cache_faults(1); }},
            {"native volatile cache faults RAID6x4", [] { native_volatile_cache_faults(2); }},
            {"native volatile cache faults RAID0x3", [] { native_volatile_cache_faults(3); }},
            {"pool cross-group commit", pool_cross_group_commit},
            {"pool block write counts", pool_block_write_counts},
            {"pool block contract faults mirror", [] { pool_block_contract_faults(0); }},
            {"pool block contract faults RAID5x3", [] { pool_block_contract_faults(1); }},
            {"pool block contract faults RAID6x4", [] { pool_block_contract_faults(2); }},
            {"pool block dead space move", pool_block_dead_space_move},
            {"pool flush failure poisons", pool_flush_failure_poisons},
            {"io queues", io_queue_tests},
            {"io thread queue", io_thread_queue_tests},
            {"journal reorder faults RAID0x3", [] { journal_runtime_faults(0, true); }},
            {"journal reorder faults mirror", [] { journal_runtime_faults(1, true); }},
            {"journal reorder faults RAID5x3", [] { journal_runtime_faults(2, true); }},
            {"journal reorder faults RAID5x4", [] { journal_runtime_faults(3, true); }},
            {"journal reorder faults RAID6x4", [] { journal_runtime_faults(4, true); }},
            {"journal reorder faults RAID6x5", [] { journal_runtime_faults(5, true); }},
            {"journal reorder faults RAID10x4", [] { journal_runtime_faults(6, true); }},
            {"native band reorder RAID5x3", [] { native_band_reorder(0); }},
            {"native band reorder RAID6x4", [] { native_band_reorder(1); }},
            {"io uring queue", io_uring_tests},
            {"lock ranks", lock_rank_tests},
            {"io submitter delivery", io_submitter_delivery},
            {"native concurrency RAID5x4", [] { native_concurrency(0); }},
            {"native concurrency RAID0x4", [] { native_concurrency(1); }},
            {"native concurrency RAID6x5", [] { native_concurrency(2); }},
            {"native concurrency interleavings", native_concurrency_interleavings},
            {"native pipeline interleavings", native_pipeline_interleavings},
            {"native volatile cache pipeline RAID0x2", native_volatile_cache_pipeline},
            {"native pipeline regression cold install", [] { native_pipeline_regression(0); }},
            {"native pipeline regression reentrant done", [] { native_pipeline_regression(1); }},
            {"native pipeline regression jobs lock", [] { native_pipeline_regression(2); }},
            {"native pipeline regression sim window", [] { native_pipeline_regression(3); }},
            {"native pipeline regression abandoned write", [] { native_pipeline_regression(4); }},
            {"native pipeline regression band check after a job", [] { native_pipeline_regression(5); }},
            {"native pipeline regression first band cut", [] { native_pipeline_regression(6); }},
            {"native pipeline regression job from a completion", [] { native_pipeline_regression(7); }},
            {"io buffer pool", io_buffer_pool_tests},
            {"native volatile cache staging mirror", [] { native_volatile_cache_staging(0); }},
            {"native volatile cache staging RAID5x3", [] { native_volatile_cache_staging(1); }},
            {"native volatile cache staging RAID6x4", [] { native_volatile_cache_staging(2); }},
            {"native volatile cache staging RAID0x3", [] { native_volatile_cache_staging(3); }},
            {"native concurrency replacement", native_concurrency_replacement},
            {"native concurrency replacement drain", native_replacement_drain},
            {"native staging timer", native_staging_timer},
            {"native queued runs", native_queued_runs},
            {"native pipeline regression staging timer behind a ticket", [] { native_pipeline_regression(8); }},
            {"native pipeline poison idle owner", [] { native_pipeline_regression(9); }},
            {"native pipeline poison forced batches", [] { native_pipeline_regression(10); }},
            {"native pipeline poison reset drain", [] { native_pipeline_regression(11); }},
            {"file zoned concurrency", file_zoned_concurrency_tests},
            {"native recovery remap mirror", [] { native_recovery_remap(0); }},
            {"native recovery remap RAID5x3", [] { native_recovery_remap(1); }},
            {"native recovery remap RAID6x4", [] { native_recovery_remap(2); }},
            {"native recovery remap threaded", native_recovery_remap_threaded},
            {"native recovery remap RAID10x4", [] { native_recovery_remap(3); }},
            {"native recovery remap RAID0x2", [] { native_recovery_remap(4); }},
            {"native recovery remap faults", native_recovery_remap_faults},
            {"raid parity kernels", raid_parity_kernels},
            {"raid parity properties", raid_parity_properties},
            {"native parity verification RAID5x4", [] { native_parity_verification(0); }},
            {"native parity verification RAID6x4", [] { native_parity_verification(1); }},
            {"native read oracles RAID5x4", [] { native_read_oracles(0); }},
            {"native read oracles RAID6x5", [] { native_read_oracles(1); }},
            {"native read oracles RAID10x4", [] { native_read_oracles(2); }},
            {"native read oracles mirror", [] { native_read_oracles(3); }},
            {"native read oracles RAID0x4", [] { native_read_oracles(4); }},
            {"native read cache", native_read_cache},
            {"native read RAID10 choice", native_raid10_choice},
            {"native read RAID10 stream", native_raid10_stream},
            {"native read races", native_read_races},
            {"native read remap race", native_remap_read_race},
            {"native concurrency reads", native_concurrency_reads},
            {"native ublk zone limits", native_ublk_zone_limits},
            {"native ublk tags", native_ublk_tags}
        };
        unsigned shard = 0;
        unsigned shards = 1;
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
            std::cout << "RUN " << name << '\n';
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
