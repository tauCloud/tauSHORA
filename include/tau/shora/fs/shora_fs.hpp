#pragma once
#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/cache/file_cache.hpp>

#include <map>

namespace tau::shora
{
// RFC 0026. The owner serializes requests and keeps the array alive.
class shora_fs
{
public:
    enum class mode
    {
        format,
        mount,
        check
    };

    struct file
    {
        std::uint64_t ino = 0, size = 0;
        std::string name;
        std::uint64_t parent = 1;
        bool directory = false;
        std::uint64_t allocated = 0;
    };

    static constexpr std::uint64_t root = 1;
    shora_fs(stripe_array& array, std::string volume, mode access, std::uint32_t metadata_pages = 0);
    ~shora_fs();
    shora_fs(shora_fs&&) = delete;
    shora_fs& operator=(shora_fs&&) = delete;
    shora_fs(const shora_fs&) = delete;
    shora_fs& operator=(const shora_fs&) = delete;

    std::size_t entry_count() const
    {
        return nodes_.size();
    }

    bool writable() const
    {
        return writable_;
    }

    std::optional<file> stat(std::uint64_t ino) const;
    std::size_t extent_count(std::uint64_t ino) const;
    std::vector<file> list(std::uint64_t parent = root) const;
    std::optional<file> lookup(const std::string& name, std::uint64_t parent = root) const;
    file create(const std::string& name, std::uint64_t parent = root);
    file mkdir(const std::string& name, std::uint64_t parent = root);
    void rename(const std::string& from, const std::string& to, std::uint64_t parent = root, std::uint64_t dest = root);
    void unlink(const std::string& name, std::uint64_t parent = root);
    void rmdir(const std::string& name, std::uint64_t parent = root);
    void truncate(std::uint64_t ino, std::uint64_t size);

    void truncate_zero(std::uint64_t ino)
    {
        truncate(ino, 0);
    }

    byte_buffer read(std::uint64_t ino, std::uint64_t offset, std::size_t length) const;
    void write(std::uint64_t ino, std::uint64_t offset, std::span<const std::uint8_t> bytes);
    void sync();

    // Exclusive, disposable scratch. Never replayed. Drained by sync().
    struct staging_statistics
    {
        std::uint64_t capacity = 0, dirty = 0, peak = 0, staged = 0, replaced = 0, bypass = 0;
        std::uint64_t filled = 0, bypass_overwrites = 0;
        std::uint64_t packed_runs = 0, packed_ranges = 0;
        std::uint64_t slot_writes = 0, slot_reads = 0, proactive_bytes = 0, threshold = 0;
        std::uint64_t cost_ns_per_mib = 0, paced = 0;
        std::uint64_t hits = 0, drained = 0, runs = 0, proactive = 0, pressure = 0, failures = 0;
    };

    void enable_staging(std::shared_ptr<storage_device> scratch);
    staging_statistics staging_stats() const;
    bool writeback_step(); // One bounded, age/pressure-driven pass.

    // The same serialization as user requests applies to maintenance.
    // One volatile stream of aligned appends or pipelined overwrites. The owner
    // must drain with sync() before giving up the filesystem.
    void enable_append_batching(bool pipeline = false);

    struct statistics
    {
        std::uint64_t overwrite_batches = 0, overwrite_calls = 0, overwrite_bytes = 0;
        std::uint64_t append_batches = 0, append_calls = 0, append_bytes = 0;
        std::uint64_t syncs = 0, drain_ns = 0, barrier_ns = 0, max_drain_ns = 0, max_barrier_ns = 0;
        std::uint64_t capacity = 0, live = 0, written = 0, reserve = 0;
        std::uint64_t hot_bytes = 0, cold_bytes = 0, mixed_bytes = 0;
        std::uint64_t loans = 0, borrowed_bytes = 0;
        std::uint64_t batches = 0, proactive = 0, proactive_resets = 0, cooled_bytes = 0;
        std::uint64_t move_us = 0, barrier_us = 0, reset_us = 0;
        std::uint64_t slices = 0, yields = 0, slice_max_us = 0, blocking_gc = 0, blocking_max_us = 0;
        std::uint64_t gc_read_us = 0, gc_publish_us = 0, assists = 0;
        std::uint64_t early_slices = 0, partial_slices = 0, partial_loans = 0, sync_blocking = 0;
        std::uint64_t blocking_request = 0, blocking_free = 0, blocking_tail = 0, blocking_moved = 0;
        std::uint64_t resets = 0, relocated = 0, reclaimed = 0, packed_writes = 0, pressure = 0, refused = 0;
    };

    statistics stats() const;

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
    void configure_cache(std::size_t bytes, bool automatic = true, std::shared_ptr<record_cache> tier = {});
    void cache_file(
        std::uint64_t ino,
        selection action,
        std::uint64_t offset = 0,
        std::optional<std::uint64_t> length = {}
    );
    file_cache::statistics cache_stats() const;
    void clear_cache();

private:
    friend class fs_maintenance;
    static constexpr std::uint32_t none = UINT32_MAX;
    static constexpr std::uint64_t page = 4096, run_bytes = 1_MiB;

    struct staging;
    std::unique_ptr<staging> stage_;
    byte_buffer read_clean(std::uint64_t ino, std::uint64_t offset, std::size_t length) const;
    void write_through(std::uint64_t ino, std::uint64_t offset, std::span<const std::uint8_t> bytes);
    void drain_staged(std::uint64_t ino = 0);
    void discard_staged(std::uint64_t ino);
    bool staging_busy() const;

    struct extent
    {
        std::uint64_t offset = 0, length = 0, lba = 0, generation = 0;
        std::uint32_t crc = 0, slot = none;
        // Volatile checkpoints of the running CRC at page boundaries.
        std::vector<std::uint32_t> prefixes{};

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

    struct inode
    {
        file info;
        std::uint32_t slot = none;
        std::vector<std::uint32_t> names;
        runs data;
        std::uint64_t version = 0;
    };

    using key = std::pair<std::uint64_t, std::string>;
    using change = paged_index::index_change;

    struct append
    {
        std::uint64_t lba;
        std::span<const std::uint8_t> bytes;
        std::uint64_t logical = UINT64_MAX; // Explicit offset for packed dirty ranges.
    };

    // A transaction borrows free slots until publication. Retired slots are
    // unreachable in the new tree and may be used immediately via index CoW.
    struct edit
    {
        explicit edit(shora_fs& owner);
        shora_fs& fs;
        std::uint64_t next;
        std::uint32_t high, head;
        std::size_t remaining;
        std::vector<std::uint32_t> released;
        std::vector<change> changes;
        std::uint32_t allocate();
        void put(std::uint32_t slot, encoder e);
        void put_inode(const inode& item, std::uint32_t link, std::uint32_t first);
        void put_extent(std::uint64_t ino, const extent& run, std::uint32_t link);
        void put_name(inode& item);
        void publish(std::span<const append> plan = {});
    };

    stripe_array& array_;
    std::string volume_, index_;
    std::shared_ptr<void> lease_;
    bool writable_;
    std::uint32_t sectors_, limit_ = 0, high_ = 0, head_ = none;
    std::uint64_t transaction_ = 0, next_ = 2, zone_length_ = 0;
    enum class stream
    {
        unknown,
        cold,
        hot
    };
    std::vector<stream> streams_;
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
    std::optional<append> borrow(std::span<const std::uint8_t> bytes, const std::vector<stripe_zone_report>& zones);
    bool maintain_for(std::uint64_t pending);

    bool incremental_gc() const
    {
        return append_limit_ > run_bytes && streams_.size() >= 4;
    }

    bool evacuate(std::size_t limit, bool proactive);
    std::unique_ptr<file_cache> cache_;
    file_cache::file snapshot(std::uint64_t ino) const;
    byte_buffer uncached(std::uint64_t ino, std::uint64_t offset, std::size_t length) const;
    void changed(inode& item);
    std::vector<append> place(std::span<const std::uint8_t> bytes, stream kind);
    std::vector<std::uint64_t> live_sectors() const;
    std::vector<std::uint32_t> free_;
    std::map<std::uint64_t, inode> nodes_;
    std::map<key, std::uint64_t> names_;

    static bool valid_name(const std::string& name);
    static std::uint32_t first_run(const inode& item);
    std::uint32_t next_slot(std::uint64_t ino) const;
    void load();
    void load_legacy(decoder& d);
    void validate();
    void directory(std::uint64_t ino) const;
    file add(const std::string& name, std::uint64_t parent, bool is_dir);
    void remove(const std::string& name, std::uint64_t parent, bool is_dir);
    void detach(edit& tx, std::uint64_t ino, inode* moving);
    static constexpr std::size_t proof_limit = 64_MiB;
    std::size_t proof_bytes_ = 0;
    void admit_proofs(extent& run, std::size_t& used) const;
    byte_buffer fetch(const extent& run) const;
    byte_buffer fetch_range(const extent& run, std::size_t first, std::size_t size) const;
    std::size_t append_limit_ = 0;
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
        std::span<const std::uint8_t> payload
    );
};
} // namespace tau::shora
