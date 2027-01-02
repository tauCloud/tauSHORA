#pragma once
#include <tau/shora/device/device.hpp>
#include <tau/shora/io/engine.hpp>
#include <tau/shora/meta/scrub.hpp>
#include <tau/shora/raid/layout.hpp>

#include <map>
#include <stop_token>

namespace tau::shora
{
// Experimental bounded CMR image store, not an SMR data-placement backend.
// Banks hold a replicated certificate and an erasure-coded preparation area.
// Small joined roots can instead carry the entire payload inside each certificate.
class checkpoint_store
{
public:
    // Per-slot sums. Independent members and queued requests overlap.
    // Invalidation and certification include their own durable writes.
    struct member_times
    {
        std::uint64_t queue_ns = 0, invalidate_ns = 0, write_ns = 0, flush_ns = 0, verify_ns = 0, certificate_ns = 0;
        std::uint64_t queued_ops = 0;
    };

    // Non-overlapping wall times for the last successful commit. The short
    // synchronous path includes page I/O in prepare_ns (member-local ordering).
    struct commit_times
    {
        std::shared_ptr<const std::vector<member_times>> members;
        std::uint64_t encode_ns = 0, invalidate_ns = 0, prepare_ns = 0;
        std::uint64_t write_ns = 0, flush_ns = 0, verify_ns = 0, certificate_ns = 0;
        std::uint64_t page_bytes = 0, span_bytes = 0;
        // Subsets of write, flush and verify time, never additive to them.
        std::uint64_t write_submit_ns = 0, write_wait_ns = 0, flush_submit_ns = 0, flush_wait_ns = 0;
        std::uint64_t verify_submit_ns = 0, verify_wait_ns = 0, max_window_ns = 0;
    };

    static constexpr std::size_t page_size = 4096;
    static constexpr std::size_t bank_size = 256_KiB;
    static constexpr std::size_t maintenance_page_size = 16_KiB;
    static constexpr std::size_t maintenance_offset = 2 * bank_size;
    static constexpr std::size_t media_size = maintenance_offset + 2 * maintenance_page_size;
    static_assert(media_size == checkpoint_reservation_bytes);
    static constexpr std::size_t max_payload = 192_KiB;
    static constexpr std::size_t max_payload_suffix = 4_KiB;
    static checkpoint_store create(
        std::vector<std::shared_ptr<storage_device>> devices,
        raid_config config,
        std::string pool
    );
    static checkpoint_store assemble(std::vector<std::shared_ptr<storage_device>> devices, bool allow_writes = true);
    checkpoint_store() = default;
    checkpoint_store(checkpoint_store&&) = default;
    checkpoint_store& operator=(checkpoint_store&&) = default;
    checkpoint_store(const checkpoint_store&) = delete;
    checkpoint_store& operator=(const checkpoint_store&) = delete;
    ~checkpoint_store() = default;
    void commit(std::span<const std::uint8_t> payload);

    const byte_buffer& payload() const
    {
        return payload_;
    }

    const std::string& incarnation() const
    {
        return incarnation_;
    }

    const std::string& pool() const
    {
        return pool_;
    }

    const raid_config& config() const
    {
        return config_;
    }

    std::uint64_t sequence() const
    {
        return sequence_;
    }

    bool writable() const;

    bool healthy() const
    {
        return healthy_;
    }

    std::uint64_t membership_epoch() const
    {
        return epoch_;
    }

    const std::vector<std::string>& members() const
    {
        return members_;
    }

    struct maintenance_state
    {
        enum class phase_kind : std::uint8_t
        {
            invalidate,
            copy,
            publish
        };
        phase_kind phase = phase_kind::invalidate;
        std::uint32_t member = 0;
        std::uint64_t offset = 0;
        std::uint64_t version = 1;
        byte_buffer base_descriptor;
        byte_buffer next_descriptor;
        // Small, durable annotation appended atomically with roster enrollment.
        // Native rebuilding uses it to distinguish enrollment from completion.
        byte_buffer payload_suffix;
    };

    const std::optional<maintenance_state>& maintenance() const
    {
        return maintenance_;
    }

    // A new device identity replaces a slot only after verified publication.
    void begin_replacement(
        const std::map<std::uint32_t, std::shared_ptr<storage_device>>& replacements,
        std::span<const std::uint8_t> payload_suffix = {}
    );
    void begin_repair();
    bool step_maintenance(std::size_t max_bytes = 64_KiB);
    bool maintenance_writable() const;
    std::vector<std::string> proposed_members() const;

    bool knows_device(const std::string& id) const
    {
        return static_cast<bool>(find_device(id));
    }

    // Reads durable records again, verifies checksums and parity. Does not repair.
    void scrub() const;
    // Reserved conventional area beyond checkpoint/maintenance banks. Native
    // logs use it under the same writer lease and member durability policy.
    std::uint64_t auxiliary_size() const;
    bool auxiliary_is_zero(std::uint32_t member, std::uint64_t offset, std::uint64_t length) const;
    // Verify the full range before publishing a new arena. Independent
    // members scan concurrently. A missing member or a failed read rejects it.
    void require_zero_auxiliary(std::uint64_t offset, std::uint64_t length, const std::string& message) const;
    byte_buffer read_auxiliary(std::uint32_t member, std::uint64_t offset, std::size_t length) const;
    void write_auxiliary(std::uint64_t offset, std::span<const std::uint8_t> bytes);

    struct auxiliary_page
    {
        std::uint64_t offset{};
        std::span<const std::uint8_t> bytes;
    };

    void write_verified_pages(std::span<const auxiliary_page> pages);
    void write_auxiliary_member(std::uint32_t member, std::uint64_t offset, std::span<const std::uint8_t> bytes);

    // Per-member helpers for the metadata journal (RFC 0023 S1-5). Both need writable(), name each
    // member at most once, run on the members in parallel when they allow it, and poison the store
    // when a member fails.
    struct member_write
    {
        std::uint32_t member{};
        std::uint64_t offset{}; // auxiliary-relative
        std::span<const std::uint8_t> bytes;
    };

    // One FUA piece per member per round. Each round is durable before the
    // next is submitted. No additional flush is issued.
    void write_auxiliary_fua(std::span<const member_write> writes);
    // Flushes the volatile cache of each listed member (a barrier) through the members' queues, and
    // returns once every flush has completed.
    void flush_members(std::span<const std::uint32_t> members);

    // The I/O queues of this store's members and of the array that owns it (RFC 0023 7, S1-9). Created
    // with backend::automatic on first use unless set_io gave one.
    io::engine& io();
    void set_io(std::shared_ptr<io::engine> engine);
    // Drops the queue of `device`, or of every device of this store, from the engine, if there is one
    // (a detached member, or an owner done with a store whose engine it shares).
    void release_io(const storage_device* device);
    void release_io();

    // Stops all further writes, as a failed write does: a journal commit whose barrier failed may have
    // left members in an unknown state.
    void poison()
    {
        poisoned_ = true;
    }

private:
    friend class paged_index;
    friend class stripe_array;
    friend class write_log_fence;
    friend class logged_session;
    friend class shora_fs;

    // Exclusively leased, checkpoint-only installation. The shutdown
    // signal is checked only between synchronous operations. An interrupted
    // publisher is discarded, never resumed or closed with pending state.
    struct interrupted
    {
    };

    struct installation
    {
        const class paged_index* file = nullptr;
        std::stop_token stop{};

        void check() const
        {
            if (stop.stop_requested())
            {
                throw interrupted{};
            }
        }
    } install_;

    // Sorted, unique slots in an auxiliary arena. An empty span means
    // the run failed or was short. The owner verifies and retries by page.
    // The result counts the requested pages read, without any gaps.
    using page_reader = std::function<void(std::size_t, std::uint32_t, std::span<const std::uint8_t>)>;
    std::size_t read_pages(std::uint64_t base, std::span<const std::uint32_t> slots, const page_reader& visit);
    // One result per roster slot, valid only during the callback. A
    // false return stops the walk after this page.
    using replicas = std::span<const result<std::span<const std::uint8_t>>>;
    void read_replicas(
        std::uint64_t base,
        std::span<const std::uint32_t> slots,
        const std::function<bool(std::size_t, replicas)>& visit
    );
    static std::size_t read_page_runs(
        io::engine& engine,
        std::span<const std::shared_ptr<storage_device>> devices,
        std::uint64_t base,
        std::span<const std::uint32_t> slots,
        const page_reader& visit,
        std::size_t distance,
        const installation& install,
        const std::atomic<bool>* cancelled = nullptr
    );
    static checkpoint_store select(
        std::vector<std::shared_ptr<storage_device>> devices,
        bool allow_writes,
        bool allow_log
    );
    void commit_image(std::span<const std::uint8_t> payload, const byte_buffer* fence, bool verify = false);
    byte_buffer log_fence() const;
    byte_buffer detach_receipt() const;
    byte_buffer detaching_; // Only for the two final offline checkpoints.
    void verify_bank(std::uint64_t sequence, const byte_buffer& fence, bool finish = false);
    void verify_bound_predecessor(const byte_buffer& fence) const;
    void repair_bound_preparations();
    void audit_history() const;
    void scrub_copies(scrub_report& report) const;

    // True when a flush of metadata member `slot` also drains `data`'s earlier writes.
    bool shares_flush_domain(std::size_t slot, const storage_device& data) const;
    void publish_with_pages(std::span<const auxiliary_page> pages, const std::function<void()>& publish);
    std::vector<auxiliary_page> checkpoint_pages_;
    commit_times last_commit_;
    std::size_t last_page_runs_ = 0; // contiguous extents in the last successful commit
    std::vector<std::shared_ptr<storage_device>> devices_;
    raid_config config_;
    std::string pool_;
    std::vector<std::string> members_;
    byte_buffer payload_;
    byte_buffer descriptor_;
    std::string incarnation_;
    std::uint64_t epoch_ = 0;
    std::uint64_t sequence_ = 0;
    bool healthy_ = false;
    bool allow_writes_ = true;
    bool poisoned_ = false;
    std::optional<maintenance_state> maintenance_;
    std::shared_ptr<io::engine> io_;
    std::map<std::string, std::shared_ptr<void>> writer_leases_;
    bool acquire_writers(const std::vector<std::string>& members);
    bool own_writers(const std::vector<std::string>& members) const;
    std::shared_ptr<storage_device> find_device(const std::string& id) const;
    std::vector<std::shared_ptr<storage_device>> current_devices() const;
    void persist_maintenance();
    void begin_maintenance(
        const std::map<std::uint32_t, std::shared_ptr<storage_device>>& replacements,
        std::span<const std::uint8_t> payload_suffix = {}
    );
    byte_buffer maintenance_payload() const;
    std::vector<std::shared_ptr<storage_device>> distinct_members(std::span<const std::uint32_t> members) const;
};
} // namespace tau::shora
