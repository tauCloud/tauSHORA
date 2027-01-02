#pragma once
#include <tau/shora/base/ranked_mutex.hpp>
#include <tau/shora/meta/checkpoint_store.hpp>

#include <array>
#include <list>
#include <map>
#include <utility>

namespace tau::shora
{
// How an index publishes its changes (RFC 0023 4.7.2). Immediate: every apply() writes its COW pages
// and commits a root. Deferred (embedded indexes only): apply_deferred() changes a RAM overlay, and
// the owner publishes the overlay at its checkpoints through capture() and checkpoint_durable().
enum class index_publication : std::uint8_t
{
    immediate,
    deferred
};

// Who applies a deferred batch: a request, admitted against the dirty limit and the COW reserve, or
// journal replay, which rebuilds changes requests already admitted and is bounded by the arena only.
enum class deferred_source : std::uint8_t
{
    request,
    replay,
    // A request that must not read media (S1-12a): a node it would load is not cached, so the batch is
    // refused, nothing changed, and apply_deferred returns false. The caller prefetches and retries.
    resident
};

// Persistent fixed-value radix index on protected HDD conventional metadata.
// Owns an independent checkpoint_store, or borrows a native checkpoint_store with an atomic root
// publisher. Native-owned block mappings use the embedded form.
class paged_index
{
public:
    using index_payload = std::array<std::uint8_t, 32>;
    using index_pair = std::array<index_payload, 2>;

    struct index_change
    {
        std::uint64_t key{};
        std::optional<index_payload> value;
    };

    struct statistics
    {
        std::uint64_t entries = 0, reads = 0, writes = 0, hits = 0;
        std::size_t cached_pages = 0, allocator_bytes = 0;
        std::uint32_t used_pages = 0, total_pages = 0;
        std::uint8_t height = 0;
    };

    static constexpr std::uint32_t page_size = 4096, max_pages = 1U << 24;
    static constexpr std::size_t max_changes = 64;
    static constexpr std::size_t max_context = 32_KiB;
    // One apply_deferred() batch: the change bound of one journal index_delta (4.3).
    static constexpr std::size_t max_deferred_changes = 65536;
    // One exclusive, checkpoint-only file installation (RFC 0052).
    static constexpr std::size_t max_install_changes = 6 * max_deferred_changes;
    static constexpr std::uint32_t max_install_nodes = 49152;
    // The default overlay limit (array_options::dirty_page_limit, 7.3).
    static constexpr std::uint32_t default_dirty_page_limit = 4096;
    paged_index(checkpoint_store store, std::uint64_t key_limit, std::uint32_t pages, std::size_t cache_pages = 64);
    explicit paged_index(checkpoint_store store, std::size_t cache_pages = 64);
    using root_publisher = std::function<void(const byte_buffer&)>;

    struct dense_fold;

    struct page_arena
    {
        std::uint64_t offset{}, key_limit{};
        std::uint32_t pages{};
        std::size_t cache_pages = 64;
    };

    // Borrowed checkpoint_store lifetime and non-overlapping arena ownership belong to the
    // caller. The root_publisher must commit this exact root in ONE checkpoint_store transaction.
    paged_index(checkpoint_store& store, page_arena arena, root_publisher publisher);
    paged_index(
        checkpoint_store& store,
        std::uint64_t offset,
        std::span<const std::uint8_t> root,
        root_publisher publisher,
        std::size_t cache_pages = 64
    );
    byte_buffer context() const;

    std::uint64_t key_limit() const
    {
        return key_limit_;
    }

    std::optional<index_payload> get(std::uint64_t key) const;
    // Read two adjacent keys in the same radix leaf under one lock.
    // Returns no value if either key is absent.
    std::optional<index_pair> get_pair(std::uint64_t first) const;
    // Atomic batch. No-space/invalid input is rejected before member writes.
    void apply(std::span<const index_change> input, std::optional<byte_buffer> context = {});
    void scrub() const;
    // After checkpoint_store roster enrollment, verify/copy one reachable page per call.
    // The new membership epoch is published only after every page is complete.
    bool repair_membership_step();
    bool membership_ready() const;
    bool writable() const;
    statistics stats() const;
    // Volatile decoded metadata only. Changing the bound never publishes media.
    static constexpr std::size_t max_cache_pages = 4096;
    // Embedded arrays may opt in to a larger recovery working set without
    // changing the existing standalone index or block export defaults.
    static constexpr std::size_t max_array_cache_pages = 65536;
    // A fenced filesystem can have more than 65,536 live radix pages
    // after a million scattered overwrites. This is clean memory only.
    static constexpr std::size_t max_logged_cache_pages = 131072;
    void set_cache_pages(std::size_t pages);

    // --- Deferred publication (RFC 0023 4.7.2) ---------------------------------------------------
    //
    // The overlay holds every node changed since the durable checkpoint, keyed by (level, prefix), and
    // get(), context() and stats().entries read through it. J7: the nodes changed since the capture in
    // flight (all of them when none is) never exceed the dirty page limit, so the overlay replay can
    // need is that limit plus the one capture in flight, whose nodes stay until checkpoint_durable().
    //
    // At most one capture is in flight. Its owner ends it with exactly one of checkpoint_durable()
    // (its checkpoint committed) or abandon_capture() (it provably never reached the store). Any other
    // ending (a mismatched acknowledgement, or a commit the index learns of without one) poisons the
    // index: only a reassembly from media recovers it.
    //
    // Switches the mode. Deferred needs an embedded index; either switch needs a clean overlay and
    // context and no capture in flight (errc::invalid). The dirty page limit must hold two root paths,
    // 2 * (height + 1), and fit the arena (errc::bounds); 0 means min(default, arena pages).
    void set_publication(index_publication mode, std::uint32_t dirty_page_limit = 0);
    index_publication publication() const;

    // What one checkpoint publishes for this index. The owner writes `pages` with the checkpoint
    // (checkpoint_store::publish_with_pages) and embeds `root` in the payload it commits, at store
    // sequence `sequence`. Move-only: `pages` views the buffers in `page_bytes`.
    struct index_capture
    {
        byte_buffer root;
        std::vector<checkpoint_store::auxiliary_page> pages;
        std::vector<std::uint32_t> retire; // freed once this checkpoint is durable
        std::uint64_t sequence = 0;
        std::uint64_t id = 0; // which capture, for checkpoint_durable() and abandon_capture()
        std::vector<byte_buffer> page_bytes;

        index_capture() = default;
        index_capture(index_capture&&) = default;
        index_capture& operator=(index_capture&&) = default;
        index_capture(const index_capture&) = delete;
        index_capture& operator=(const index_capture&) = delete;
        ~index_capture() = default;
    };

    // Atomic batch into the overlay. Only the file index of an exclusive
    // installation can exceed max_deferred_changes. Journal replay and
    // ordinary requests retain the original bound. A refusal changes nothing.
    //
    // A request is admitted against the dirty page limit and the COW reserve:
    // - errc::bounds: the batch alone visits more nodes than the dirty page limit, or needs more
    //   pages than the arena has; it can never be admitted.
    // - errc::no_space: the overlay is full (J7), or a capture could not place it (free arena pages,
    //   COW reserve). With no capture in flight the owner checkpoints and retries; with one in flight
    //   it waits for checkpoint_durable() and retries. With a clean overlay it means the index is full.
    // Replay, on a writable or a read-only assembly, rebuilds changes requests admitted, in batches
    // that need not match theirs, so neither the dirty limit nor the reserve applies: the overlay can
    // be that limit plus the capture that was in flight. Only an overlay with more nodes than the
    // arena has pages is refused (errc::bounds). Returns false only for a resident batch that needs a
    // node that is not cached.
    bool apply_deferred(
        std::span<const index_change> input,
        std::optional<byte_buffer> context = {},
        deferred_source source = deferred_source::request
    );
    // Loads into the cache every node a batch of these changes visits (S1-12a): a request reads cold
    // pages here, under the index's own lock only, before it stages the batch with its zone locked.
    void prefetch(std::span<const index_change> changes) const;
    // Encodes the overlay children-first into pages of generation `next_sequence`, which must be the
    // store's next sequence, in slots free in the durable bitmap and not taken earlier in this capture;
    // the slots the overlay replaces go to `retire`. A capture never writes a page the durable tree
    // references. Nodes changed after it stay dirty. errc::invalid while another capture is in flight.
    result<index_capture> capture(std::uint64_t next_sequence);
    // After the checkpoint carrying `captured` is durable (store sequence == captured.sequence): the
    // captured tree becomes the durable tree, its retired slots are freed, and the nodes not changed
    // since the capture leave the overlay. J6: a slot retired while that checkpoint was in flight
    // belongs to the next capture's `retire` and is freed only when that one is durable.
    void checkpoint_durable(const index_capture& captured);
    // Ends the capture `id` whose checkpoint failed before its commit: its pages are unreachable, and
    // the next capture places the whole overlay again. errc::invalid (and poisoned) if the store has
    // already reached its sequence.
    void abandon_capture(std::uint64_t id);
    // Overlay nodes, plus one while the context differs from the durable one.
    std::size_t dirty_pages() const;
    // dirty_pages() is non-zero and at least min(dirty page limit, free arena pages / 2) (4.5).
    // Optional early triggers count disjoint extents or nonempty pages
    // to be written at this commit. Neither changes admission.
    bool checkpoint_due(std::uint32_t run_target = 0, std::uint32_t page_target = 0) const;

private:
    struct page_ref
    {
        std::uint32_t slot = UINT32_MAX;
        std::uint64_t generation = 0;
        std::uint32_t checksum = 0;
        bool operator==(const page_ref&) const = default;
        bool operator<(const page_ref& b) const;

        bool present() const
        {
            return slot != UINT32_MAX;
        }
    };

    struct index_node
    {
        std::uint8_t level = 0;
        std::uint64_t prefix = 0, mask = 0;
        std::array<index_payload, 64> values{};
        std::array<page_ref, 64> children{};
    };

    struct overlay_node
    {
        index_node node;   // live content; children[] are the refs of clean children
        page_ref base;     // this node in the durable tree: retired by the next capture
        page_ref captured; // this node in the capture `captured_by`
        std::uint64_t captured_by = 0;
        bool changed = false; // changed since capture `captured_by`
    };

    using node_key = std::pair<std::uint8_t, std::uint64_t>; // (level, prefix): children sort first

    struct pending_capture
    {
        std::uint64_t id = 0, sequence = 0, entries = 0;
        page_ref root;
        byte_buffer context;
        std::vector<std::uint32_t> allocated;
        std::vector<page_ref> retired;
        std::uint32_t used_after = 0;
    };

    struct cached_node
    {
        page_ref ref;
        std::shared_ptr<const index_node> node;
    };

    struct pending_write
    {
        page_ref ref;
        byte_buffer bytes;
        std::unique_ptr<index_node> cache_node;
    };

    struct index_transaction
    {
        std::uint64_t entries;
        std::vector<pending_write> pages;
        std::vector<page_ref> retired;
        std::vector<std::uint32_t> allocated;
    };

    std::unique_ptr<checkpoint_store> owned_store_;
    checkpoint_store& store_;
    root_publisher publisher_;
    std::uint64_t offset_ = 0;
    std::string identity_;
    byte_buffer context_;
    std::uint64_t key_limit_ = 0, entries_ = 0, membership_epoch_ = 0;
    std::uint32_t pages_ = 0, used_ = 0, cursor_ = 0;
    std::uint8_t height_ = 0;
    page_ref root_;
    std::size_t cache_limit_;

    std::size_t cache_ceiling() const
    {
        if (!publisher_)
        {
            return max_cache_pages;
        }
        // A newly formatted array has no descriptor before its first root.
        return store_.sequence() && !store_.log_fence().empty() ? max_logged_cache_pages : max_array_cache_pages;
    }

    std::vector<std::uint64_t> bitmap_;
    // The temporary logged reader shares immutable decoded images,
    // never the live LRU links or dirty overlay.
    std::vector<cached_node> snapshot_;
    mutable std::list<cached_node> cache_;
    mutable std::map<page_ref, std::list<cached_node>::iterator> cache_index_;
    mutable std::uint64_t reads_ = 0, writes_ = 0, hits_ = 0;

    struct page_visit
    {
        page_ref ref;
        std::uint8_t level{};
        std::uint64_t prefix{};
    };

    std::optional<std::vector<page_visit>> repair_;
    bool stage_repair(const page_visit& damaged, scrub_report& copies);
    index_publication publication_ = index_publication::immediate;
    std::uint32_t dirty_limit_ = default_dirty_page_limit;
    std::map<node_key, overlay_node> overlay_;
    // Only the index owns this token. A scan can borrow a leaf under
    // mutex_ through a weak alias until the next overlay mutation.
    mutable std::shared_ptr<const void> overlay_lifetime_;
    // Overlay nodes with entries (each needs a page at capture) and with a durable base.
    std::uint32_t overlay_pages_ = 0, overlay_bases_ = 0;
    // While a capture is in flight: overlay nodes changed since it, and those of them with entries.
    std::uint32_t fresh_nodes_ = 0, fresh_pages_ = 0;
    std::uint64_t live_entries_ = 0, captures_ = 0;
    byte_buffer live_context_;
    std::optional<pending_capture> pending_;
    bool poisoned_ = false, cache_publications_ = false, prefer_runs_ = false;
    mutable ranked_mutex mutex_{lock_rank::index};

    // A speculative lookup stops at its first missing clean page. The
    // device and authenticated reference survive retirement of the reader.
    // Only another walk from a current root may admit the returned bytes.
    struct page_read
    {
        page_visit visit;
        std::uint64_t offset;
        std::vector<std::shared_ptr<storage_device>> devices;
        std::once_flag once{};
        byte_buffer bytes{};
        void fetch();
    };

    struct page_probe
    {
        struct miss
        {
        };

        // Accessed under the request guard. Collisions only lose sharing.
        using table = std::array<std::weak_ptr<page_read>, 128>;
        table& loading;
        std::shared_ptr<page_read> pending{};

        // One arena per walk. Never keep a reader, cache entry or pin.
        struct batch
        {
            static constexpr std::size_t limit = 1024;
            std::uint64_t base = 0;
            std::vector<std::shared_ptr<storage_device>> devices;
            io::engine engine;
            std::vector<page_visit> missing;
            std::map<page_ref, byte_buffer> fetched;
            std::uint64_t pages = 0, splits = 0;

            using pass = std::function<bool(std::span<const std::size_t>, std::vector<std::size_t>&)>;
            bool walk(std::size_t count, const std::atomic<bool>& cancelled, const pass& visit);
            void fetch(const std::atomic<bool>& cancelled);
        };

        batch* group = nullptr;
    };

    // One read-only shoraFS walk under a volume lease. A first descent
    // always authenticates the full route from the current root.
    struct pair_scan
    {
        std::uint64_t transaction;
        std::size_t limit;
        unsigned warmup = 128;
        page_probe* probe = nullptr;

        struct shortcut
        {
            std::weak_ptr<const index_node> page{};
            bool overlay = false;
        };

        // A streaming walk needs just the last leaf, even when the
        // cache is smaller than a single root-to-leaf path.
        struct last_leaf
        {
            std::uint64_t prefix = UINT64_MAX;
            shortcut entry{};
        };

        std::optional<last_leaf> sequential{};
        static constexpr std::size_t per_block = 256;
        using block = std::array<shortcut, per_block>;
        std::vector<std::unique_ptr<block>> blocks{};
    };

    std::optional<index_pair> read_pair(std::uint64_t first, pair_scan* scan) const;
    pair_scan::shortcut* scan_slot(pair_scan& scan, std::uint64_t prefix) const;
    std::optional<index_payload> lookup(
        std::uint64_t key,
        index_payload* next,
        pair_scan* scan = nullptr,
        page_probe* probe = nullptr
    ) const;
    void geometry();
    void check_growth(std::uint64_t limit, std::uint32_t pages) const;
    void grow_arena(std::uint64_t limit, std::uint32_t pages);
    void format(bool whole_auxiliary);
    void recover(std::span<const std::uint8_t> bytes);
    friend class stripe_array;
    // Root and replay overlay for lookups through one concurrent CoW
    // checkpoint. No allocator, publisher or shared mutable cache.
    paged_index(checkpoint_store& store, const paged_index& source);
    friend class native_migration;
    // Native write-size policy (stripe_array's write limits): the changes of one contiguous run.
    static constexpr std::size_t max_contiguous_changes = 1024;
    void publish(const byte_buffer& root);
    byte_buffer checkpoint(const page_ref& root, std::uint64_t entries, std::span<const std::uint8_t> context) const;
    byte_buffer encode(const index_node& node, const page_ref& ref) const;
    index_node decode(
        std::span<const std::uint8_t> bytes,
        const page_ref& ref,
        std::uint8_t level,
        std::uint64_t prefix
    ) const;
    void remember(const page_ref& ref, const index_node& node) const;
    index_node read_node(
        const page_ref& ref,
        std::uint8_t level,
        std::uint64_t prefix,
        bool strict,
        scrub_report* report = nullptr,
        checkpoint_store::replicas copies = {}
    ) const;
    // A reference is valid under mutex_ only until the next cache access.
    // A recursive operation must take a copy before visiting its child.
    const std::shared_ptr<const index_node>& cached(
        const page_ref& ref,
        std::uint8_t level,
        std::uint64_t prefix,
        page_probe* probe = nullptr
    ) const;
    index_node load(const page_ref& ref, std::uint8_t level, std::uint64_t prefix, bool strict = false) const;
    static void put_ref(encoder& e, const page_ref& ref);
    page_ref get_ref(decoder& d) const;
    void mark(std::uint32_t slot, bool used);
    bool marked(std::uint32_t slot) const;
    std::uint32_t allocate(index_transaction& tx);
    std::uint64_t free_word(const std::vector<std::uint64_t>& bits, std::size_t word) const;
    bool compact_overlay() const;
    std::vector<std::uint32_t> capture_slots(std::uint32_t count) const;
    // Exclusive, checkpoint-only replacement of the whole dense prefix.
    bool replace_dense(
        std::shared_ptr<dense_fold>& job,
        std::uint32_t pairs,
        const std::function<index_pair(std::uint32_t)>& read,
        const byte_buffer& context,
        bool sliced
    );
    std::uint32_t next_free(const std::vector<std::uint64_t>& bits) const;

    struct staged_node
    {
        overlay_node entry;
        bool added = false, touched = false;
    };

    // One apply_deferred() batch, built beside the overlay and merged only once it is admitted.
    struct stage_batch
    {
        std::map<node_key, staged_node> nodes;
        std::size_t added = 0;
        std::uint64_t entries = 0;
        std::uint64_t limit = 0; // nodes the batch may visit
        bool resident = false;   // must not load: a cold node sets `cold` instead
        bool cold = false;
    };

    bool fits_clean_overlay(std::span<const index_change> input) const;
    void clear_ahead(stage_batch& batch) const;
    bool stage(
        stage_batch& batch,
        std::uint8_t level,
        std::uint64_t prefix,
        const page_ref& ref,
        std::span<const index_change> changes
    ) const;
    void count_overlay(const overlay_node& node, bool add);
    std::size_t dirty_count() const;
    bool fresh(const overlay_node& node) const;
    page_ref edit(
        const page_ref& ref,
        std::uint8_t level,
        std::uint64_t prefix,
        std::span<const index_change> changes,
        index_transaction& tx
    );
    // A filesystem open can revisit every leaf in arbitrary slot order.
    // Keep only the opaque records for this walk, outside the decoded LRU.
    struct open_scan;
    std::weak_ptr<const open_scan> opening_;
    std::shared_ptr<const open_scan> begin_scan(std::size_t limit);
    std::uint64_t read_level(std::span<page_visit> level, std::vector<std::uint64_t>& seen, open_scan* scan) const;
    using page_check = std::function<index_node(const page_visit&, checkpoint_store::replicas)>;
    std::uint64_t visit_pages(
        std::vector<page_visit>& pending,
        std::vector<std::uint64_t>& seen,
        std::size_t budget,
        scrub_report* report = nullptr,
        page_visit* damaged = nullptr,
        const page_check& audit = {}
    ) const;
    std::uint64_t walk(bool strict, std::vector<std::uint64_t>& seen) const;

public:
    // Volatile progress for one tree. A foreground COW update restarts traversal.
    class scrub_cursor
    {
        friend class paged_index;
        const paged_index* owner_ = nullptr;
        page_ref root_;
        std::vector<page_visit> pending_;
        std::vector<std::uint64_t> seen_;
        std::uint64_t entries_ = 0;
        // Discard tentative findings when a concurrent publication changes the root.
        scrub_report report_;
    };

    bool scrub_pages(
        scrub_cursor& cursor,
        std::size_t max_pages_per_step,
        scrub_report* report = nullptr,
        page_visit* damaged = nullptr
    ) const;
};
} // namespace tau::shora
