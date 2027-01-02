#pragma once
#include <tau/shora/fs/log_profile.hpp>
#include <tau/shora/fs/shora_fs.hpp>
#include <tau/shora/fs/write_log_fence.hpp>

namespace tau::shora
{
// RFC 0047, inline and extent replay. The owner serializes requests and supplies
// exclusive, stable media. Destroying a session discards its unsynced suffix.
// Drain before closing the session for offline write_log_fence::detach.
class logged_session
{
public:
    using file = shora_fs::file;
    using attributes = shora_fs::attributes;
    using attribute_change = shora_fs::attribute_change;
    static constexpr auto root = shora_fs::root;
    static constexpr std::size_t inline_limit = 64_KiB;
    static constexpr std::size_t batch_pages = 64;
    static constexpr std::uint64_t batch_ms = 30000;
    enum class mode
    {
        writable,
        read_only
    };

    // For a known current mirror survivor only, leave the lost ordinal
    // empty and supply its original device size. Requires read_only.
    logged_session(
        const zoned_file_set& members,
        const std::string& volume,
        const write_log::devices& logs,
        mode access,
        std::optional<std::uint64_t> lost_leg_bytes = {},
        std::function<std::int64_t()> now = shora_fs::unix_ns,
        std::size_t minimum_write = 0,
        logged_index_cache cache = {}
    );
    ~logged_session();
    logged_session(const logged_session&) = delete;
    logged_session& operator=(const logged_session&) = delete;

    std::optional<file> stat(std::uint64_t ino) const;
    std::optional<file> lookup(const std::string& name, std::uint64_t parent = root) const;
    std::vector<file> list(std::uint64_t parent = root) const;
    void open_directory(std::uint64_t ino, std::uint64_t handle);
    void close_directory(std::uint64_t ino, std::uint64_t handle);
    void read_directory(
        std::uint64_t ino,
        std::uint64_t handle,
        std::uint64_t offset,
        std::vector<shora_fs::directory_entry>& out
    ) const;
    // Prepare under the request guard. Run once outside it and discard
    // before session close. With enable_pipeline, a cold index path can
    // briefly retake the registered mutex between member reads. A fill
    // serves no file bytes. Reacquire the guard and read the current
    // visible file even after success.
    [[nodiscard]] std::function<void()> prepare_read_hint(
        std::uint64_t ino,
        std::uint64_t offset,
        std::size_t length
    ) const;

    // Optional callback-local work. On miss unwind the whole request,
    // fetch without the guard, then retry under fresh admission.
    class demand
    {
        friend class logged_session;
        std::shared_ptr<stripe_array::read_plan> plan_;
        bool exhausted_ = false;

    public:
        using miss = stripe_array::page_probe::miss;
        void fetch();
    };

    byte_buffer read(std::uint64_t ino, std::uint64_t offset, std::size_t length, demand* work = nullptr) const;

    file create(const std::string& name, std::uint64_t parent = root, std::optional<attributes> initial = {});
    file mkdir(const std::string& name, std::uint64_t parent = root, std::optional<attributes> initial = {});
    void unlink(const std::string& name, std::uint64_t parent = root, bool keep = false);
    std::vector<std::uint64_t> orphans() const;
    void reclaim(std::uint64_t ino);
    void rmdir(const std::string& name, std::uint64_t parent = root);
    void rename(
        const std::string& from,
        const std::string& to,
        std::uint64_t parent = root,
        std::uint64_t dest = root,
        bool keep = false
    );
    void exchange(std::uint64_t first, std::uint64_t second);
    void touch_access(std::uint64_t ino);
    bool directory_empty(std::uint64_t ino) const;
    std::optional<std::uint64_t> seek(std::uint64_t ino, std::uint64_t offset, shora_fs::seek_target target) const;
    void punch_hole(std::uint64_t ino, std::uint64_t offset, std::uint64_t length);
    void zero_range(std::uint64_t ino, std::uint64_t offset, std::uint64_t length, bool keep_size);
    std::size_t copy_range(
        std::uint64_t source,
        std::uint64_t from,
        std::uint64_t dest,
        std::uint64_t to,
        std::size_t length
    );
    shora_fs::statistics usage() const;
    bool collect();
    // Maximum arbitrary-offset request funded by the ticket and an
    // otherwise empty ring, including a partially held floor segment.
    std::size_t max_write() const;
    void set_attributes(std::uint64_t ino, const attribute_change& update);
    void truncate(std::uint64_t ino, std::uint64_t size);
    // Before sharing the session, register the request mutex held by
    // callers. Native submissions and ticket progress can then drop it.
    // Use inline_only with a shared, deterministic power-cut scheduler.
    // The optional nonblocking hook releases the caller's receive turn
    // before sleeping on a submission or dropping the guard for I/O.
    void enable_pipeline(std::mutex& guard, io::backend backend = io::backend::threads, void (*handoff)() = nullptr);
    void write(
        std::uint64_t ino,
        std::uint64_t offset,
        std::span<const std::uint8_t> bytes,
        bool buffered = false,
        const write_log::prepared_page* prepared = nullptr,
        demand* work = nullptr
    );

    // Prepare and finish under the guard. Fetch nonresident pages outside it.
    // A ticket cannot outlive the session. Empty completion means retry
    // through the current visible file, even if the old fetch failed.
    class image_read
    {
        friend class logged_session;
        const logged_session* owner_;
        std::uint64_t ino_ = 0, offset_ = 0, position_ = 0, lsn_ = 0;
        std::uint32_t crc_ = 0;
        bool from_log_ = false;
        std::shared_ptr<const byte_buffer> bytes_;

        explicit image_read(const logged_session& owner)
            : owner_(&owner)
        {
        }

    public:
        bool resident() const
        {
            return bytes_ != nullptr;
        }

        void fetch();
        std::shared_ptr<const byte_buffer> finish() const;
    };

    std::optional<image_read> prepare_image(std::uint64_t ino, std::uint64_t offset) const;
    // Index installed images in RAM and still intact in the ring.
    // No extra payload storage. Zero disables both indexes.
    void cache_installed(std::size_t bytes);
    void drop_installed(std::uint64_t ino);
    std::uint64_t append(std::uint64_t ino, std::span<const std::uint8_t> bytes);
    // Check the fence without waiting for an in-flight native submission.
    // Only published metadata and inline images can be observed meanwhile.
    void check_health() const;
    bool submitting() const;
    // A foreground caller holding the pipeline mutex can allow
    // inline edits to continue during the log device writes.
    void sync(bool foreground_sync = false);
    // The next sync writes at most 64 KiB to the log and waits for no
    // native barrier, submission or other commit.
    bool short_sync() const;

    // A native barrier or a trial edit can release the append queue
    // before the turn ends. Return true if the caller waited for it.
    bool wait_for_flush();

    // Only a clean pre-admission refusal may restart a callback.
    // No handle, inode or name lookup survives the wait.
    struct retry : error
    {
        explicit retry(const char* reason)
            : error(errc::no_space, reason)
        {
        }
    };

    // A direct append needs its place in the append stream back.
    struct append_retry : retry
    {
        using retry::retry;
    };

    // Refuse direct appends while an older one waits for a retry.
    void hold_appends(bool hold);

    struct drain_result
    {
        std::uint64_t edits = 0, appends = 0, pages = 0;
        std::uint64_t carried = 0;
        bool remap = false, stopped = false, deltas = false, fold = false;
        // Non-root overlay keys rewound and live inodes rebased by a step.
        std::uint64_t rewound = 0, rebased = 0;
        // Logical file index keys edited and the largest refused trial.
        std::uint64_t keys = 0, refused_keys = 0, refusals = 0;
        // File radix cache hits and page reads during published path checks.
        std::uint64_t verification_probes = 0;
        log_turn timing{};
    };

    // Commit pending requests. Service at most one remap quantum or
    // one fold slice or one verified edit with at most max_pages HDD pages. A zero result
    // means idle. Force ignores batching and heat, including after ENOSPC.
    drain_result drain_step(std::size_t max_pages = batch_pages, bool force = false);

    // Single maintenance owner. Enter and return holding the same
    // guard as every request. Only normal requests (including sync)
    // may run while this drops the guard for member work. An idle
    // turn can advance one native read repair step. Commit on a selected
    // install, a remap or expiry of the pending group. The optional
    // scheduler runs without the guard between retirement slices.
    // Signal shutdown only after the final request, for a non-draining
    // close. A stopped result has committed the log and discarded the
    // installation. Only statistics and destruction are then allowed.
    drain_result background_step(
        std::unique_lock<std::mutex>& guard,
        std::size_t max_pages = batch_pages,
        bool force = false,
        const std::function<void()>& between_slices = {},
        std::stop_token shutdown = {},
        std::uint64_t start_ns = 0
    );

    // Commit the visible cut and install it in verified native batches.
    // Release consumed frames after each verified checkpoint. Stay bound.
    drain_result drain();

    // After stopping the worker, commit the log and persist any new
    // failing slots. Discard unfinished repairs on destruction.
    void close();
    bool remap_pending() const;
    bool read_repair_pending() const;
    stripe_read_stats read_stats() const;
    // Called under the request guard when a writer needs a retirement.
    void pause_scans(bool pause);

    // Set before enabling the pipeline. A fixed target is useful for
    // comparing layouts. Resource limits may only lower the defaults.
    struct scan_limits
    {
        std::size_t target = 0, bytes = 512_MiB, addresses = 512_MiB / 4_KiB;
    };

    void configure_scans(scan_limits limits);

    // Check all native replicas and stripes, the base filesystem and
    // the committed log under the writer leases. Does not drain or sync.
    void audit();
    // Verify all mapped base data after replay, including hidden bytes.
    void check() const;

    struct statistics
    {
        std::uint64_t visible = 0, committed = 0, applied = 0, next_inode = 0;
        std::uint64_t free_slots = 0, free_pages = 0, free_frames = 0;
        std::uint64_t reserved_pages = 0, reserved_copies = 0;
        std::uint64_t ring_bytes = 0, occupied_bytes = 0;
        std::uint32_t log_block = 0;
        // Live non-root shadows and nodes visited to count clipped ranges.
        std::uint64_t overlay_inodes = 0, range_nodes = 0;
        // Live or saved entries examined by listing and emptiness checks.
        std::uint64_t directory_visits = 0;
        // Inline and direct page entries examined on victim removal.
        std::uint64_t removal_visits = 0;
        // Actual selection passes and records inspected under the guard.
        std::uint64_t selection_scans = 0, selection_records = 0;
        std::uint64_t dirty_bytes = 0, retained_bytes = 0, pinned_bytes = 0;
        std::uint32_t members = 0;
        std::uint64_t referenced_pages = 0, queued_pages = 0, direct_retries = 0;
        std::uint64_t installed_hits = 0;
        std::uint64_t installed_log_hits = 0, installed_misses = 0, installed_rejected = 0;
    };

    // Immutable validation counters before applying the log suffix.
    const shora_fs::tree_statistics& open_tree_stats() const
    {
        return open_tree_;
    }

    statistics stats() const;
    // Zero means ready, UINT64_MAX means wait for a change.
    std::uint64_t service_delay_ms(std::size_t cold_pages = 0) const;
    bool needs_service(std::size_t cold_pages = 0) const;
    std::size_t background_budget() const;
    // Distinct aligned 4 KiB overwrites still funded after reserves.
    std::uint64_t write_room() const;
    // Called between turns by the sole maintenance owner.
    bool can_defer() const;
    // Diagnostic for a ready worker, before it releases the guard.
    const char* turn_reason() const;
    bool idle_fold_due() const;
    unsigned pressure_percent() const;
    log_credits credit_stats() const;

private:
    friend class write_log_fence;
    stripe_array::read_plan* plan(demand* work) const;
    shora_fs::tree_statistics open_tree_{};
    struct state;
    std::shared_ptr<state> state_;
};
} // namespace tau::shora
