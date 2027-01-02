#pragma once
#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/cache/file_cache.hpp>
#include <tau/shora/fs/split_cache.hpp>
#include <tau/shora/meta/write_log.hpp>

#include <array>
#include <condition_variable>
#include <functional>
#include <map>
#include <set>
#include <string_view>

namespace tau::shora
{
namespace detail
{
class extent_ownership;
} // namespace detail

// RFC 0026. The owner serializes requests and keeps the array alive.
class shora_fs
{
public:
    class bounded_reader;
    enum class mode
    {
        format,
        mount,
        check,
        // Format 3 only. Full check, then on-demand lookups. Use directory
        // handles (descending inode order) instead of materializing list().
        bounded_check,
        // Mounts check the same metadata as a writable open. Formats 3
        // and 4 verify file data on demand. Bounded access is Format 3 only.
        read_only,
        bounded_read_only
    };

    // Format 3 stores numeric IDs, permission bits and signed Unix nanoseconds.
    struct attributes
    {
        std::uint32_t uid = 0, gid = 0, mode = 0600;
        std::int64_t atime_ns = 0, mtime_ns = 0, ctime_ns = 0;

        bool operator==(const attributes&) const = default;
    };

    struct attribute_change
    {
        std::optional<std::uint32_t> uid, gid, mode;
        std::optional<std::int64_t> atime_ns, mtime_ns;
        std::optional<std::uint64_t> size{};
    };

    struct file
    {
        std::uint64_t ino = 0, size = 0;
        std::string name;
        std::uint64_t parent = 1;
        bool directory = false;
        std::uint64_t allocated = 0;
        attributes attrs{0, 0, directory ? 0700U : 0600U};
    };

    static constexpr std::uint64_t root = 1;
    static constexpr unsigned max_name = UINT8_MAX;
    // Parent of files without a name. Never a valid inode number.
    static constexpr std::uint64_t unlinked = 0;

    // Format 4 on native v9. Zero slots selects a quarter of the arena.
    struct history_options
    {
        std::uint32_t slots = 0;
        std::uint64_t period_ns = 3'600'000'000'000;
    };

    struct history_point
    {
        std::uint64_t id;
        std::int64_t time_ns;
        bool operator==(const history_point&) const = default;
    };

    struct history_gap
    {
        std::uint64_t first, end;
        enum class cause
        {
            reset,
            unreadable,
            checksum
        } reason;
        bool operator==(const history_gap&) const = default;
    };

    // Trusted administrator interface. The owner holds the same guard as
    // for writes through each call. IDs are local to this volume. Views
    // borrow the filesystem, recheck eviction and never update atime.
    class history_view
    {
        friend class shora_fs;
        const shora_fs& fs_;
        std::uint64_t id_;
        bool kept_;
        history_view(const shora_fs& fs, std::uint64_t id, bool kept = false);
        std::vector<history_gap> scan(
            std::uint64_t ino,
            std::uint64_t offset,
            std::size_t length,
            byte_buffer* output
        ) const;

    public:
        std::vector<file> list(std::uint64_t parent = root) const;
        std::optional<file> lookup(std::string_view absolute_path) const;
        std::optional<file> stat(std::uint64_t ino) const;
        std::vector<history_gap> missing(std::uint64_t ino) const;
        byte_buffer read(std::uint64_t ino, std::uint64_t offset, std::size_t length) const;
    };

    history_options history_policy() const;
    std::vector<history_point> list_points() const;
    history_view open_point(std::uint64_t id) const;
    history_point sample(std::int64_t now_ns);
    // An owner can also supply elapsed time since mount or the last
    // successful sample, whichever was later, on a suspend-aware clock.
    std::optional<history_point> sample_if_due(std::int64_t now_ns, std::uint64_t elapsed_ns = 0);

    struct history_keep
    {
        std::uint64_t id, point, ino;
        std::int64_t time_ns;
        bool directory;
        bool operator==(const history_keep&) const = default;
    };

    struct keep_failure
    {
        std::uint64_t ino;
        std::string path;
        std::vector<history_gap> gaps;
        bool operator==(const keep_failure&) const = default;
    };

    struct keep_result
    {
        std::optional<history_keep> kept;
        std::vector<keep_failure> missing;
    };

    // A zero point cuts the named head. Root (whole volume) is excluded.
    keep_result keep(std::uint64_t point, std::uint64_t ino);
    std::vector<history_keep> list_keeps() const;
    std::string keep_path(std::uint64_t id) const;
    history_view open_keep(std::uint64_t id) const;
    void release(std::uint64_t id);

    shora_fs(
        stripe_array& array,
        std::string volume,
        mode access,
        std::uint32_t metadata_pages = 0,
        std::uint32_t format_version = 2,
        std::optional<history_options> history = {}
    );
    ~shora_fs();

    struct scrub_files
    {
        struct range
        {
            std::size_t finding;
            std::uint64_t ino, first, end;
            std::string path;
        };

        std::vector<range> ranges;
        std::uint64_t total = 0;
        bool complete = true;
    };

    scrub_files affected_files(const scrub_report& report) const;
    static scrub_files affected_files(
        stripe_array& array,
        const std::string& volume,
        const scrub_report& report,
        bool bounded = false
    );
    shora_fs(shora_fs&&) = delete;
    shora_fs& operator=(shora_fs&&) = delete;
    shora_fs(const shora_fs&) = delete;
    shora_fs& operator=(const shora_fs&) = delete;

    std::size_t entry_count() const
    {
        return bounded_ ? bounded_->count : nodes_.size();
    }

    // Also check before serving a frontend cache hit without calling read().
    void require_live() const;

    bool writable() const
    {
        return writable_;
    }

    std::uint32_t format_version() const
    {
        return version_;
    }

    // Offline, exclusive-volume audit. A repair repeats the full plan under
    // the same lease, publishes only uniquely derived fields and rechecks.
    struct fsck_report
    {
        bool complete = false;
        std::uint32_t format_version = 0;
        std::uint64_t transaction = 0, inodes = 0, extents = 0, data_bytes = 0;
        std::uint64_t live_slots = 0, free_slots = 0, planned = 0, repaired = 0;
        std::uint64_t history_slots = 0, points = 0, images = 0, undos = 0;
        std::uint64_t stale_records = 0, unreadable_records = 0, keeps = 0, kept_history = 0;
        std::vector<std::string> findings;

        bool clean() const
        {
            return complete && planned == repaired;
        }
    };

    static fsck_report fsck(stripe_array& array, const std::string& volume, bool repair = false);

    // Cold, read-only Format 3 verification. All live extents on the
    // volume are checked. The observer receives only the selected file,
    // in physical order. Discard all output unless this call succeeds.
    struct verification
    {
        std::uint64_t transaction = 0, extents = 0, segments = 0, windows = 0;
        std::uint64_t plan_bytes = 0, live_bytes = 0, read_bytes = 0;
        std::uint64_t logical_jumps = 0, ordered_jumps = 0;
    };

    struct verification_sink
    {
        std::function<void(const file&)> begin;
        std::function<void(std::uint64_t, std::span<const std::uint8_t>)> accept;
    };

    static verification verify_file(
        stripe_array& array,
        const std::string& volume,
        const std::string& path,
        const verification_sink& sink,
        std::size_t max_plan_bytes = 384_MiB
    );

    // Zero preserves the current value. As for all operations, the caller
    // holds the maintenance guard for the full duration of a mounted call.
    using growth_plan = stripe_volume_growth;
    growth_plan plan_growth(std::uint32_t volume_zones, std::uint32_t metadata_pages) const;
    growth_plan grow(std::uint32_t volume_zones, std::uint32_t metadata_pages);
    void grow_metadata(std::uint32_t pages);
    void upgrade_format(std::uint32_t uid = 0, std::uint32_t gid = 0);

    std::optional<file> stat(std::uint64_t ino) const;
    // Publication can still change block counts and content timestamps.
    bool pending_data(std::uint64_t ino) const;
    std::size_t extent_count(std::uint64_t ino) const;

    // Format 3 only. Zero (default) disables volatile 4 KiB split proofs.
    void configure_split_cache(std::size_t bytes);

    struct tree_statistics
    {
        std::uint64_t nodes_read = 0, proofs_read = 0, payload_read = 0;
        std::uint64_t slot_hits = 0, slot_loads = 0;
        std::uint64_t edit_hits = 0, unchanged_nodes = 0;
        std::uint32_t max_height = 0;
        std::size_t overlap_bitmap_bytes = 0;
        std::uint64_t split_cache_hits = 0, split_cache_misses = 0, split_cache_rejects = 0, split_cache_bytes = 0;
        std::uint64_t edit_misses = 0;
    };

    tree_statistics tree_stats() const
    {
        return tree_stats_;
    }

    std::vector<file> list(std::uint64_t parent = root) const;
    bool directory_empty(std::uint64_t ino) const;

    // Serialized by the owner like list(). The handle identifies one
    // open view. Offset zero includes "." and "..". Advance by the
    // number actually consumed, even when the page only partly fits.
    struct directory_entry
    {
        std::uint64_t ino = 0;
        bool directory = false;
        std::string name;
    };

    void open_directory(std::uint64_t ino, std::uint64_t handle);
    void close_directory(std::uint64_t ino, std::uint64_t handle) noexcept;
    void read_directory(
        std::uint64_t ino,
        std::uint64_t handle,
        std::uint64_t offset,
        std::vector<directory_entry>& out
    ) const;
    std::optional<file> lookup(const std::string& name, std::uint64_t parent = root) const;
    static std::int64_t unix_ns();
    static attributes initial_attributes(std::uint32_t uid, std::uint32_t gid, std::uint32_t mode);
    void set_attributes(std::uint64_t ino, const attribute_change& update);
    void touch_access(std::uint64_t ino);
    file create(const std::string& name, std::uint64_t parent = root, std::optional<attributes> initial = {});
    file mkdir(const std::string& name, std::uint64_t parent = root, std::optional<attributes> initial = {});
    // With keep, a removed or replaced regular file loses its name in the
    // same transaction but stays accessible by inode number until reclaim().
    // Requires format 3 or later. A crash leaves it listed by orphans().
    void rename(
        const std::string& from,
        const std::string& to,
        std::uint64_t parent = root,
        std::uint64_t dest = root,
        bool keep = false
    );
    // Swap the names and parents of two linked inodes in one edit.
    void exchange(std::uint64_t first, std::uint64_t second);
    void unlink(const std::string& name, std::uint64_t parent = root, bool keep = false);
    std::vector<std::uint64_t> orphans() const;
    void reclaim(std::uint64_t ino);
    // Publish one edit for a strictly increasing list of orphan numbers.
    void reclaim_batch(std::span<const std::uint64_t> inodes);
    void rmdir(const std::string& name, std::uint64_t parent = root);
    void truncate(std::uint64_t ino, std::uint64_t size);

    void truncate_zero(std::uint64_t ino)
    {
        truncate(ino, 0);
    }

    // Optional warmup for one cold page. Prepare under the owner's guard.
    // If nonempty, run once without that guard, while the mounted array
    // lives. Reacquire ownership and perform a fresh, ordinary read in all
    // cases. Neither the task nor its completion authorizes a file access.
    [[nodiscard]] std::function<void()> prepare_read_hint(
        std::uint64_t ino,
        std::uint64_t offset,
        std::size_t length
    ) const;
    byte_buffer read(std::uint64_t ino, std::uint64_t offset, std::size_t length) const;
    void write(std::uint64_t ino, std::uint64_t offset, std::span<const std::uint8_t> bytes);
    enum class seek_target
    {
        data,
        hole
    };
    // Includes volatile writes. No result corresponds to ENXIO, including a start at EOF.
    std::optional<std::uint64_t> seek(std::uint64_t ino, std::uint64_t offset, seek_target target) const;
    void punch_hole(std::uint64_t ino, std::uint64_t offset, std::uint64_t length);
    void zero_range(std::uint64_t ino, std::uint64_t offset, std::uint64_t length, bool keep_size);
    // Copies at most 1 MiB with the buffering of write(). Continue a short copy at the returned byte count.
    std::size_t copy_range(
        std::uint64_t source,
        std::uint64_t from,
        std::uint64_t dest,
        std::uint64_t to,
        std::size_t length
    );
    void sync();

    // Exclusive, disposable scratch. Never replayed. Drained by sync().
    struct staging_statistics
    {
        std::uint64_t capacity = 0, dirty = 0, peak = 0, staged = 0, replaced = 0, bypass = 0;
        std::uint64_t filled = 0, bypass_overwrites = 0;
        std::uint64_t packed_runs = 0, packed_ranges = 0;
        std::uint64_t slot_writes = 0, slot_reads = 0, proactive_bytes = 0, threshold = 0;
        std::uint64_t cost_ns_per_mib = 0, paced = 0, fast_replacements = 0;
        bool cache_edits = false;
        std::uint64_t hits = 0, drained = 0, runs = 0, proactive = 0, pressure = 0, failures = 0;
    };

    // Optional edit-local decoded paths and a worker audit budget in
    // Format 3. Zero leaves the reference audit in a single turn.
    void enable_staging(std::shared_ptr<storage_device> scratch, bool cache_edits = false, std::size_t audit_nodes = 0);
    staging_statistics staging_stats() const;
    bool writeback_step(); // One bounded, age/pressure-driven pass.

    // The same serialization as user requests applies to maintenance.
    // One volatile stream of aligned appends or pipelined overwrites. The owner
    // must drain with sync() before giving up the filesystem.
    // Format 3 pipelines may also group consecutive large EOF writes in
    // a 2..8 MiB window. Zero keeps the direct path for complete 1 MiB runs.
    // Alignment can publish a shorter group at a known physical stream
    // boundary. It never splits a caller's request.
    void enable_append_batching(
        bool pipeline = false,
        std::size_t append_window = 0,
        bool defer_band_close = false,
        bool align_window = false
    );

    struct statistics
    {
        std::uint64_t overwrite_batches = 0, overwrite_calls = 0, overwrite_bytes = 0;
        std::uint64_t append_batches = 0, append_calls = 0, append_bytes = 0;
        std::uint64_t syncs = 0, drain_ns = 0, barrier_ns = 0, max_drain_ns = 0, max_barrier_ns = 0;
        std::uint64_t capacity = 0, live = 0, written = 0, reserve = 0;
        std::uint64_t files = 0;
        std::uint64_t free_files = 0;
        std::uint64_t history_slots = 0, reclaimable_history = 0, kept_history = 0, used = 0;
        std::uint64_t history_probes = 0, history_splices = 0, history_pruned = 0;
        std::uint64_t hot_bytes = 0, cold_bytes = 0, mixed_bytes = 0;
        std::uint64_t loans = 0, borrowed_bytes = 0;
        std::uint64_t placement_scans = 0, tail_hits = 0;
        std::uint64_t batches = 0, proactive = 0, proactive_resets = 0, cooled_bytes = 0;
        std::uint64_t move_us = 0, barrier_us = 0, reset_us = 0;
        // Subsets of move_us and reset_us, respectively.
        std::uint64_t gc_plan_us = 0, gc_audit_us = 0;
        std::uint64_t gc_resumed_slices = 0, gc_stale_hints = 0;
        std::uint64_t gc_full_plans = 0, gc_fragment_plans = 0, gc_fragment_fallbacks = 0;
        std::uint64_t gc_predictions = 0, gc_prediction_matches = 0, gc_prediction_misses = 0;
        std::uint64_t slices = 0, yields = 0, slice_max_us = 0, blocking_gc = 0, blocking_max_us = 0;
        std::uint64_t gc_reads = 0, gc_extents = 0, gc_dense_turns = 0, gc_paced_turns = 0, gc_spare_writes = 0;
        std::uint64_t gc_pressure_yields = 0;
        std::uint64_t gc_audit_yields = 0, gc_audit_resumes = 0, gc_audit_invalidations = 0;
        std::uint64_t handoff_requests = 0, handoff_turns = 0, handoff_timeouts = 0;
        std::uint64_t stream_turns = 0, gc_read_us = 0, gc_publish_us = 0, assists = 0;
        std::uint64_t early_slices = 0, partial_slices = 0, partial_loans = 0, sync_blocking = 0;
        std::uint64_t blocking_request = 0, blocking_free = 0, blocking_tail = 0, blocking_moved = 0;
        std::uint64_t resets = 0, relocated = 0, reclaimed = 0, packed_writes = 0, pressure = 0, refused = 0;
    };

    statistics stats() const;

    // Snapshot cumulative work under the same guard as write/sync. Does
    // not issue a volume report or include sampled capacity and reserve.
    statistics work_counters() const
    {
        return counters_;
    }

    std::uint64_t collections() const
    {
        return counters_.resets;
    }

    bool collect(); // Explicit collection of one victim.
    bool collect_batch(std::size_t limit = 4);
    bool maintain(); // One proactive pass when append headroom runs low.

    enum class selection
    {
        prefetch,
        pin,
        unpin,
        drop
    };
    // Optional recent writes only retain clean, published, full-page staged overwrites.
    void configure_cache(
        std::size_t bytes,
        bool automatic = true,
        std::shared_ptr<record_cache> tier = {},
        bool recent_writes = false
    );
    void cache_file(
        std::uint64_t ino,
        selection action,
        std::uint64_t offset = 0,
        std::optional<std::uint64_t> length = {}
    );
    file_cache::statistics cache_stats() const;
    file_cache::tier_statistics tier_stats() const;
    void clear_cache();

private:
    friend class fs_maintenance;
    friend class fs_jobs;
    friend class logged_session;
    friend class write_log_fence;
    std::optional<write_log::recovery_points> log_points_;

    // Repeat the last pack's physical verification if power failed
    // after certification but before publication of the log floor.
    struct log_pack
    {
        std::uint64_t lba = 0, bytes = 0;
        std::uint32_t crc = 0;
    };

    log_pack log_pack_;
    // RFC 0053. The certified file index holds a dense prefix followed
    // by whole delta groups. Readers share only a finished table.
    struct slot_table;
    std::shared_ptr<paged_index::dense_fold> fold_;
    std::shared_ptr<const slot_table> delta_table_;
    std::uint32_t delta_base_ = 0, delta_slots_ = 0;
    std::uint32_t delta_limit_ = 12U << 20;
    bool delta_room(std::uint32_t extra) const;
    void fold_deltas(bool sliced = false);
    void load_deltas(std::uint32_t start);
    std::uint64_t stored_keys() const;
    paged_index::index_pair slot_pair(std::uint32_t slot, stripe_array::pair_scan* scan = nullptr) const;
    enum class log_access
    {
        ordinary,
        audit,
        replay
    };
    // The mount owner serializes admission and job slices with the same lock.
    void require_writable() const;
    bool enrolling_ = false, job_failed_ = false, stop_waiters_ = false;
    std::condition_variable job_change_;
    byte_buffer enrollment_context_;
    static constexpr std::uint32_t none = UINT32_MAX;
    static constexpr unsigned inline_name = 22;
    static constexpr unsigned more_name = 47;
    static constexpr std::uint64_t page = 4096, run_bytes = 1_MiB;

    struct ordered_reads
    {
        struct segment
        {
            std::uint64_t ino, offset, lba;
            std::uint32_t length, band, before, after;
            std::uint8_t leading, trailing;
        };

        std::vector<std::uint32_t> bands;
        std::vector<segment> plan;
        std::size_t limit = 0;
    };

    struct fsck_scan
    {
        fsck_report report;
        ordered_reads* ordered = nullptr;
        std::uint64_t ino = 0;
        std::uint32_t slot = none;
        std::map<std::uint32_t, encoder> changes;
        void plan(std::string action);
        void fix(std::uint32_t target, encoder payload, const char* reason);
    };

    struct read_index
    {
        struct anchor
        {
            std::uint64_t ino;
            std::uint32_t slot;
        };

        std::vector<anchor> anchors;
        std::size_t count = 0, stride = 1, passes = 0;
        void add(std::uint64_t ino, std::uint32_t slot);

        // Stable under the exclusive, read-only lease. One position per
        // handle and just one decoded name page for the entire mount.
        struct position
        {
            std::uint64_t parent = root, start = UINT64_MAX, previous = 0;
            std::uint32_t next = none, count = 0;
            std::array<std::uint32_t, 64> slots{};
        };

        struct directory_page
        {
            std::uint64_t ino = 0;
            position cursor;
            std::vector<directory_entry> entries;
        };

        std::map<std::pair<std::uint64_t, std::uint64_t>, position> handles;
        directory_page last;
    };

    std::unique_ptr<read_index> bounded_;
    fsck_scan* scan_ = nullptr;
    shora_fs(
        stripe_array& array,
        std::string volume,
        mode access,
        std::uint32_t metadata_pages,
        std::uint32_t format_version,
        std::shared_ptr<void> lease,
        fsck_scan* scan,
        log_access log = log_access::ordinary,
        std::optional<history_options> history = {},
        bool metadata_only = false
    );
    // Tree reader for a single logged checkpoint. Inode roots are
    // supplied on demand from the visible view.
    shora_fs(stripe_array& reader, const shora_fs& source);
    void finish_slot(decoder& d, std::uint32_t slot = none) const;

    struct reference_audit;
    struct staging;
    std::unique_ptr<staging> stage_;
    byte_buffer read_overlay(std::uint64_t ino, std::uint64_t offset, std::size_t length, bool demand) const;
    byte_buffer read_clean(std::uint64_t ino, std::uint64_t offset, std::size_t length, bool demand) const;
    std::size_t reserved_slots() const;
    bool can_defer(std::size_t extra) const;
    bool can_defer_bytes(std::uint64_t bytes) const;
    void write_through(
        std::uint64_t ino,
        std::uint64_t offset,
        std::span<const std::uint8_t> bytes,
        std::size_t draining = 0
    );
    void drain_staged(std::uint64_t ino = 0);
    void discard_staged(std::uint64_t ino);
    bool staging_busy() const;
    bool staged_collection() const;

    struct extent
    {
        std::uint64_t offset = 0, length = 0, lba = 0, generation = 0;
        std::uint32_t crc = 0, slot = none;
        // Volatile checkpoints of the running CRC at page boundaries.
        std::vector<std::uint32_t> prefixes{};
        // Format 3 pages are resolved through the current index root.
        std::uint32_t left = none, right = none, proof = none;
        std::uint8_t height = 1;
        std::uint8_t proof_shift = 0; // Pages added to file offsets before cutting at 64 KiB.

        // Format 3 checks full intervals at either edge. Only the mapped
        // pages count towards ownership, allocation and relocation space.
        std::uint8_t leading = 0, trailing = 0;

        bool sliced() const
        {
            return leading || trailing;
        }

        std::uint64_t proof_start() const
        {
            return offset - leading * page;
        }

        std::uint64_t proof_bytes() const
        {
            return physical() + (std::uint64_t{leading} + trailing) * page;
        }

        std::uint64_t proof_lba(std::uint32_t sectors) const
        {
            return lba - std::uint64_t{leading} * sectors;
        }

        bool operator==(const extent&) const = default;

        void extend(std::span<const std::uint8_t> bytes);
        extent slice(std::uint64_t skip, std::uint64_t size, std::uint32_t sectors) const;

        std::uint64_t end() const
        {
            return offset + length;
        }

        std::uint64_t physical() const
        {
            return (length + page - 1) / page * page;
        }
    };

    using runs = std::map<std::uint64_t, extent>;

    // One byte of length permits at most five continuation records. Keep
    // their addresses inline even when Format 3 adds its attribute link.
    struct name_slots
    {
        std::uint32_t attrs = none;
        std::array<std::uint32_t, (max_name - inline_name + more_name - 1) / more_name> parts{};

        name_slots()
        {
            parts.fill(none);
        }
    };

    enum class path_state : std::uint8_t
    {
        unseen,
        visiting,
        connected
    };

    struct inode
    {
        file info;
        std::uint32_t slot = none;
        name_slots names;
        // Only formats 1 and 2 store an in-memory extent map. Keep an
        // empty file or a Format 3 tree root free of the map header.
        std::unique_ptr<runs> legacy;
        std::uint64_t version = 0;
        std::uint32_t tree_root = none;
        path_state path = path_state::unseen; // Used only during initial validation.

        const runs& extents() const noexcept
        {
            static const runs empty;
            return legacy ? *legacy : empty;
        }

        runs& edit_extents()
        {
            if (!legacy)
            {
                legacy = std::make_unique<runs>();
            }
            return *legacy;
        }
    };

    using key = std::pair<std::uint64_t, std::string_view>;
    class name_index;

    using change = paged_index::index_change;

    struct append
    {
        std::uint64_t lba;
        std::span<const std::uint8_t> bytes;
        std::uint64_t logical = UINT64_MAX; // Packed dirty range or a replacement edge.
        std::uint64_t visible = UINT64_MAX;
    };

    struct catalogue;
    struct history_delta;
    std::unique_ptr<catalogue> catalogue_;
    const catalogue& history() const;
    std::optional<history_gap::cause> history_payload(const extent& run, byte_buffer& data) const;
    void audit_keeps(std::vector<std::uint64_t>& live) const;
    void history_usage(statistics& result, std::span<const stripe_zone_report> zones) const;
    void replace_edges(
        inode& item,
        std::uint64_t first,
        std::uint64_t end,
        std::uint64_t size,
        const attribute_change* attrs
    );
    extent history_slice(std::uint64_t ino, const extent& run, std::uint64_t first, std::uint64_t end) const;
    void visit_range(
        const inode& item,
        std::uint64_t first,
        std::uint64_t end,
        const std::function<void(const extent&)>& visit,
        stripe_array::page_probe* probe = nullptr
    ) const;

    // A transaction borrows free slots until publication. Retired slots are
    // unreachable in the new tree and may be used immediately via index CoW.
    struct edit
    {
        explicit edit(shora_fs& owner);
        ~edit();
        std::unique_ptr<history_delta> versions;
        void remember(const file& before);
        void displace(const inode& item, std::uint64_t first, std::uint64_t end, bool writing);
        shora_fs& fs;
        std::uint64_t next;
        std::uint32_t high, head, version, cursor;
        std::size_t remaining, reserved;
        bool packed_writeback = false;
        std::optional<attributes> root_attributes;
        // Only the first run in an indexed append can extend an old run.
        std::optional<std::uint32_t> logged_prefix_crc;
        // Same-size, single-page replacements keep every tree link.
        std::set<std::uint64_t> logged_rewrites;
        // Unchanged ancestors still lead to edits and new subtree totals.
        std::set<std::uint32_t> logged_paths;
        std::map<std::uint32_t, std::size_t> modified;
        std::vector<std::uint32_t> released;
        std::map<std::size_t, std::uint64_t> retired_sectors;
        std::vector<change> changes;
        std::vector<change> deltas;
        bool encoded = false, widened = false;
        void pack_deltas();
        std::uint32_t previous_delta = 0, trimmed = 0;
        void seal_deltas();

        const std::vector<change>& publication() const
        {
            return deltas.empty() ? changes : deltas;
        }

        std::uint32_t allocate();
        void put(std::uint32_t slot, encoder e);
        void put_inode(const inode& item, std::uint32_t link, std::uint32_t first);
        void put_attributes(const inode& item, const file& updated);
        void put_root(const file& updated);
        void put_extent(std::uint64_t ino, const extent& run, std::uint32_t link);
        void put_tree(std::uint64_t ino, const extent& run);
        void put_name(inode& item);
        void release_name(const name_slots& names);
        void publish(std::span<const append> plan = {}, bool append_group = false);
    };

    static encoder encode_tree(std::uint64_t ino, const extent& run);
    struct extent_tree;
    static std::size_t proof_slots(const extent& run);
    void relocate_proofs(edit& tx, std::uint64_t ino, extent& run, std::span<const std::uint8_t> data) const;
    mutable tree_statistics tree_stats_;
    detail::split_cache split_;

    struct verified_slot
    {
        std::uint64_t transaction = 0;
        std::uint32_t slot = none;
        std::array<std::uint8_t, 60> bytes{};
    };

    mutable std::vector<verified_slot> tree_cache_;
    std::array<std::uint8_t, 60> tree_slot(std::uint32_t slot, stripe_array::pair_scan* scan = nullptr) const;

    // Volatile, logged mounts only. Format 3 does not store subtree
    // allocation totals. Allocate blocks only where there are mappings.
    struct subtree_counts
    {
        static constexpr unsigned width = 512;
        using table = std::map<std::uint32_t, std::array<std::uint64_t, width>>;
        table blocks, fresh;
        table::iterator recent = blocks.end();
        std::vector<std::pair<std::uint64_t*, std::uint64_t>> pending;

        std::uint64_t get(std::uint32_t slot) const;
        void set(std::uint32_t slot, std::uint64_t bytes);
        void stage(std::uint32_t slot, std::uint64_t bytes);
        void commit();
    };

    std::unique_ptr<subtree_counts> counts_;
    std::uint64_t tree_bytes(const inode& item, std::uint64_t end, const subtree_counts& counts) const;

    struct tree_claims;

    void claim_extent(tree_claims& claims, const extent& run, bool live = true);
    void load_history(decoder& d);
    void check_history(const std::function<void(std::uint32_t)>& mark, tree_claims& claims, bool verify_data);
    void visit_history(const std::function<void(const extent&)>& visit) const;
    void load_tree(
        inode& item,
        std::uint32_t slot,
        const std::function<void(std::uint32_t)>& mark,
        tree_claims& claims,
        bool check_data
    );
    void validate_trees(tree_claims claims, bool bounded) const;
    std::uint32_t migrate_tree(const inode& item, edit& tx, const std::function<void()>& flush_batch);
    void release_tree(const inode& item, edit& tx) const;
    void walk_tree(
        const inode& item,
        const std::function<void(const extent&)>& visit,
        std::uint64_t first = 0,
        std::uint64_t end = UINT64_MAX
    ) const;
    bool tree_overlaps(const inode& item, std::uint64_t first, std::uint64_t end) const;
    std::function<void()> tree_read_hint(
        const inode& item,
        std::uint64_t offset,
        stripe_array* logged,
        stripe_array::page_probe* probe = nullptr
    ) const;
    void prefetch_mappings(std::uint64_t ino, std::span<const std::uint64_t> offsets) const;
    std::optional<extent> tree_mapping(
        const inode& item,
        std::uint64_t offset,
        stripe_array::pair_scan* scan = nullptr
    ) const;
    std::uint64_t tree_end(const inode& item, std::uint64_t offset) const;

    // One checksum interval borrowed by the alignment and split steps
    // of the same write. Placement can run GC between those steps.
    struct write_edge
    {
        std::uint64_t transaction = 0, lba = 0;
        byte_buffer bytes;
    };

    byte_buffer read_tree(
        const inode& item,
        std::uint64_t first,
        std::uint64_t end,
        write_edge* edge = nullptr,
        stripe_array::read_plan* plan = nullptr
    ) const;
    byte_buffer read_tree_blocks(std::uint64_t lba, std::size_t size) const;
    // During open, extend the base ownership check through every
    // reference above H, including those hidden by a later edit.
    std::shared_ptr<detail::extent_ownership> replay_ownership_;

    struct logged_append : append
    {
        // Before and after CRCs for each referenced page. Empty for
        // the inline pack, whose bytes are still in memory.
        std::vector<std::array<std::uint32_t, 2>> states{};

        std::uint64_t physical() const
        {
            return states.empty() ? bytes.size() : states.size() * page;
        }
    };

    std::uint32_t logged_tree(
        edit& tx,
        const inode& item,
        std::uint64_t clip,
        const std::map<std::uint64_t, std::uint64_t>& holes,
        std::span<const logged_append> pages,
        std::vector<extent>& added
    ) const;
    void check_logged_tree(
        const inode& item,
        stripe_array::pair_scan& scan,
        edit& tx,
        std::span<const std::uint8_t> pack,
        const std::function<const extent*(std::uint64_t)>& reference
    ) const;
    void replace_tree(
        inode& item,
        std::uint64_t first,
        std::uint64_t end,
        std::uint64_t size,
        std::span<const append> plan,
        std::span<const std::uint8_t> payload,
        const attribute_change* attrs = nullptr,
        std::size_t draining = 0,
        write_edge* edge = nullptr
    );

    static constexpr std::uint32_t slots_per_page = 24;
    file root_info_{root, 0, "/", root, true};
    std::uint32_t version_ = 2;
    stripe_array& array_;
    std::string volume_, index_;
    std::shared_ptr<void> lease_;
    bool writable_;
    std::uint32_t sectors_, limit_ = 0, high_ = 0, head_ = none;
    std::uint64_t transaction_ = 0, next_ = 2, zone_length_ = 0, zone_capacity_bytes_ = 0;
    enum class stream
    {
        unknown,
        cold,
        hot
    };
    std::vector<stream> streams_;
    // Volatile tie-breaker only. A remount starts with all turns equal.
    std::vector<std::uint64_t> gc_turn_;

    // Positions worth looking up on the next turn. Never retain a slot,
    // physical address, destination or permission to release the source.
    struct evacuation_hints
    {
        std::size_t source = SIZE_MAX;
        std::uint64_t generation = 0;
        static constexpr std::size_t limit = 65536; // one MiB of logical keys
        using key = std::pair<std::uint64_t, std::uint64_t>;
        std::vector<key> pending;
        // Several packed edits can split one sealed source before its
        // last slice. Allocate this small extra buffer only on demand.
        static constexpr std::size_t fragment_limit = 256;
        std::vector<key> fragments;
        std::size_t retained = 0;
    } gc_hints_;

    // Volatile prediction only. Never consulted by selection, pressure
    // or loan accounting. The next eligible worker must independently
    // select the same sealed source before resolving any of its keys.
    std::optional<evacuation_hints> forecast_;

    // Only place() and GC can consume an empty zone under this volume
    // lease. A hint never supplies a write pointer or a zone generation.
    struct placement
    {
        std::size_t cold = SIZE_MAX, hot = SIZE_MAX;
        std::uint64_t unreserved = 0;
    } tails_;

    std::vector<std::uint64_t> live_;
    void account(const extent& run, bool add);
    void forget_inode(std::uint64_t ino);
    statistics counters_;

    struct touch
    {
        std::uint64_t ino = 0, region = 0, stamp = 0;
        bool repeated = false;
    };

    static constexpr std::uint64_t region_size = 64_KiB;
    std::vector<touch> history_;
    std::uint64_t clock_ = 0;
    std::size_t bucket(std::uint64_t ino, std::uint64_t region) const;
    bool recent(std::uint64_t ino, std::uint64_t region) const;
    std::size_t reserve_zones(std::uint64_t free, std::uint64_t zone) const;
    std::optional<append> borrow(
        std::span<const std::uint8_t> bytes,
        const std::vector<stripe_zone_report>& zones,
        bool prefix
    );
    enum class gc_trigger
    {
        foreground,
        idle,
        writeback
    };
    bool maintain_for(std::uint64_t pending, gc_trigger trigger = gc_trigger::foreground);
    bool paced_gc() const;
    void pace_admission(bool streaming);
    bool yield_pressure_drain(std::size_t pages, bool progressed);
    bool streaming_ = false;
    std::optional<append> spare_tail(
        std::span<const std::uint8_t> bytes,
        const std::vector<stripe_zone_report>& zones
    ) const;
    std::uint64_t gc_interval_ = 0, gc_read_cost_ = 0;

    bool incremental_gc() const
    {
        return append_limit_ > run_bytes && streams_.size() >= 4;
    }

    bool evacuate(std::size_t limit, bool proactive, gc_trigger trigger = gc_trigger::foreground);
    std::unique_ptr<file_cache> cache_;
    bool recent_writes_ = false;
    void remember_writes(
        std::uint64_t ino,
        std::uint64_t first,
        std::span<const extent> runs,
        std::span<const std::uint8_t> data
    );
    file_cache::file snapshot(std::uint64_t ino) const;
    byte_buffer uncached(std::uint64_t ino, std::uint64_t offset, std::size_t length, write_edge* edge = nullptr) const;
    void changed(inode& item);
    // Only a tree staging pack can publish a shorter, single-zone prefix.
    std::vector<append> place(std::span<const std::uint8_t> bytes, stream kind, bool prefix = false);
    std::vector<std::uint64_t> live_sectors(evacuation_hints* next = nullptr) const;
    bool audit_tree_step(reference_audit& audit, std::size_t budget) const;
    std::optional<std::vector<std::uint64_t>> audit_before_reset(
        std::size_t source,
        std::uint64_t generation,
        bool background,
        evacuation_hints& next
    );

    // The same bitmap checks duplicate references on mount and tracks
    // reusable slots. Transactions borrow from its high end until commit.
    struct free_slots
    {
        std::vector<std::uint64_t> words;
        std::size_t count = 0;
        std::uint32_t top = 0;
        // Logged allocation skips even a long gap between reusable slots.
        std::optional<std::map<std::uint32_t, std::uint64_t>> nonempty{};

        std::size_t size() const
        {
            return count;
        }

        void prepare(std::uint32_t high);
        void release(std::uint32_t slot);
        void claim(std::uint32_t slot);
        std::uint32_t previous(std::uint32_t cursor) const;
        void consume_to(std::size_t remaining);
    };

    free_slots free_;
    std::map<std::uint64_t, inode> nodes_;
    std::unique_ptr<name_index> names_;

    struct directory_view;
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::shared_ptr<directory_view>> views_;
    void preserve_directory(std::uint64_t parent, const std::string& name);

    static bool valid_name(const std::string& name);
    static std::uint32_t first_run(const inode& item);
    std::uint32_t next_slot(std::uint64_t ino) const;
    void load(mode access, log_access log, bool metadata_only, std::span<const stripe_zone_report> zones);

    inode decode_inode(
        std::uint32_t& slot,
        std::uint64_t& previous,
        const std::function<void(std::uint32_t)>& mark = {}
    ) const
    {
        return decode_inode(slot, previous, mark, nullptr);
    }

    inode decode_inode(
        std::uint32_t& slot,
        std::uint64_t& previous,
        const std::function<void(std::uint32_t)>& mark,
        stripe_array::pair_scan* scan
    ) const;
    std::optional<inode> cold_inode(const read_index& index, std::uint64_t ino) const;
    void validate_bounded(read_index& index);
    file describe(inode item) const;
    std::optional<file> bounded_stat(std::uint64_t ino) const;
    std::optional<file> bounded_lookup(std::string_view name, std::uint64_t parent) const;
    byte_buffer bounded_read(std::uint64_t ino, std::uint64_t offset, std::size_t length) const;
    void bounded_directory(
        std::uint64_t ino,
        std::uint64_t handle,
        std::uint64_t offset,
        std::vector<directory_entry>& out
    ) const;
    read_index::directory_page directory_page(
        std::uint64_t ino,
        const read_index::position& saved,
        std::uint64_t start
    ) const;
    std::array<std::uint8_t, 60> read_slot(std::uint32_t slot, stripe_array::pair_scan* scan = nullptr) const;
    byte_buffer context(
        std::uint32_t version,
        std::uint64_t next,
        std::uint32_t head,
        std::uint32_t high,
        std::uint32_t live,
        const std::optional<attributes>& updated_root = {},
        const catalogue* versions = nullptr
    ) const;
    void load_legacy(decoder& d);
    void validate(bool metadata_only);
    void validate_path(inode& item);
    void directory(std::uint64_t ino) const;
    static void encode_attributes(encoder& e, const file& f);
    static void decode_attributes(decoder& d, file& f);
    static void apply_attributes(file& info, const attribute_change& update);
    void stamp_content(file& info) const;
    void put_attributes(edit& tx, std::uint64_t ino, const attributes& attrs);
    void commit_attributes(std::uint64_t ino, const attributes& attrs);
    void publish_namespace(edit& tx, std::uint64_t parent, std::uint64_t other = 0);
    file add(const std::string& name, std::uint64_t parent, bool is_dir, std::optional<attributes> initial);
    void remove(const std::string& name, std::uint64_t parent, bool is_dir, bool keep = false);
    static std::string orphan_name(std::uint64_t ino);
    bool valid_orphan(const file& f) const;
    inode put_orphan(edit& tx, std::uint64_t ino) const;
    void detach(edit& tx, std::span<const std::uint64_t> inodes, const inode* moving);
    static constexpr std::size_t proof_limit = 64_MiB;
    std::size_t proof_bytes_ = 0;
    void admit_proofs(extent& run, std::size_t& used) const;
    void validate_extent(const extent& run, const stripe_zone_report& zone) const;
    byte_buffer fetch(const extent& run) const;
    byte_buffer fetch_range(
        const extent& run,
        std::size_t first,
        std::size_t size,
        stripe_array::read_plan* plan = nullptr
    ) const;
    std::size_t append_limit_ = 0, append_window_ = 0;
    bool defer_band_close_ = false, align_window_ = false;
    std::uint64_t append_ino_ = 0, window_offset_ = 0;
    byte_buffer appending_;
    void drain_append();
    file visible(const file& info) const;
    void replace(
        inode& item,
        std::uint64_t first,
        std::uint64_t end,
        std::uint64_t size,
        std::span<const append> plan,
        std::span<const std::uint8_t> payload,
        std::size_t draining = 0,
        write_edge* edge = nullptr
    );
};

// Optional exclusive Format 3 reader, serialized by the owner. Validates
// the entire live volume on open. Keep the array alive until destruction.
// No writes, scratch files or mount map. Stat and lookup return owned copies.
class shora_fs::bounded_reader
{
    shora_fs fs_;

public:
    static constexpr std::size_t max_read = 16_MiB; // After clipping at EOF.
    bounded_reader(stripe_array& array, std::string volume);

    std::size_t entry_count() const
    {
        return fs_.entry_count();
    }

    std::size_t anchors() const
    {
        return fs_.bounded_->anchors.size();
    }

    std::size_t stride() const
    {
        return fs_.bounded_->stride;
    }

    std::size_t validation_passes() const
    {
        return fs_.bounded_->passes;
    }

    std::optional<file> stat(std::uint64_t ino) const;
    std::optional<file> lookup(std::string_view name, std::uint64_t parent = root) const;
    // Descending inode number, excluding the root. Borrowed for one callback.
    void visit(const std::function<void(const file&)>& fn) const;
    byte_buffer read(std::uint64_t ino, std::uint64_t offset, std::size_t length) const;
};
} // namespace tau::shora
