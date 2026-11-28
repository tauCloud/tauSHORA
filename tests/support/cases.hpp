#pragma once
// Every test case function; tests/main.cpp lists them in run order.
#include <cstddef>

namespace tau::shora::test
{
void base_tests();
void device_tests();
void physical_zone_tests();
void linux_guard_tests();
void file_device_tests();
void file_zoned_tests();
void raid_tests();
void store_faults();
void corrupt_store_tests();
void maintenance_tests();
void maintenance_step_restarts();
void maintenance_faults();
void corrupt_rebuild_progress();
void native_replacement_tests();
void native_replacement_faults();
void native_replacement_interference();
void native_replacement_foreground_faults();
void native_replacement_resources();
void native_stripe_stream_tests();
void native_replacement_scan_budget();
void native_replacement_scan_mutations();
void native_maintenance_tests();
void native_maintenance_preemption();
void native_maintenance_faults();
void pool_block_open_budget();
void physical_report_hot_paths();
void native_pool_tests();
void pool_block_tests();
void pool_block_faults(
    bool paged = false,
    bool paged_checksums = false,
    bool checkpointed = false,
    bool packed = false
);
void pool_frontend_tests();
void full_zone_append_bounds();
void native_pool_faults(bool live = false);
void native_pool_format_faults();
void shared_native_volume_tests();
void record_cache_tests();
void block_cache_tests();
void deferred_io_tests();
void incremental_gc_tests();
void physical_block_tests();
void physical_block_faults(bool with_cache);
void native_tests();
void native_faults();
void native_volume_tests();
void native_tail_tests();
void engine_tests();
void block_pressure();
void engine_crashes();
void oracle_histories();
void frontend_tests();
void batched_metadata_io();
void cold_metadata_replica_distribution();
void parallel_checkpoint_fault();
void paged_index_tests();
void paged_index_faults();
void offline_translated_growth();
void paged_block_tests(bool checkpointed = false);
void paged_block_faults(bool paged_checksums = false, bool checkpointed = false, bool packed = false);
void paged_block_scaling(bool checkpointed = false);
void paged_block_rebuild(bool checkpointed = false);
void paged_block_rebuild_faults();
void paged_block_concurrency(bool paged_checksums = false, bool checkpointed = false);
void native_stripe_verify_on_read();
void fragment_and_writeback_tests();
void native_stripe_pipeline();
void native_stripe_large_run();
void joined_block_checkpoints();
void checkpointed_recovery_boundaries();
void checkpointed_format_faults();
void checkpointed_large_summary();
void live_pool_replacement_tests();
void live_pool_replacement_concurrency();
void live_pool_replacement_restarts();
void live_pool_replacement_enrollment_faults();
void pool_balance_tests();
void pool_balance_faults(unsigned layout, bool cancel);
void pool_balance_format_tests();
void paged_checksum_width();
void maintenance_index_replicas();
void maintenance_index_foreground_write();
void native_checksum_geometry();
void native_checksum_faults();
void native_checksum_batches();
void native_checksum_scaling();
void native_checksum_rebuild();
void native_checksum_pool();
void native_checksum_rebuild_faults();
void raid6_geometry_history();
void control_socket_tests();
void live_pool_lease_tests();
void control_concurrency_tests();
} // namespace tau::shora::test
