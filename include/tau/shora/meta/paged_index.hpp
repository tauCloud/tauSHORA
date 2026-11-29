#pragma once
#include <tau/shora/meta/checkpoint_store.hpp>

#include <array>
#include <list>

namespace tau::shora
{
// Persistent fixed-value radix index on protected HDD conventional metadata.
// Owns an independent checkpoint_store, or borrows a native checkpoint_store with an atomic root
// publisher. Native-owned block mappings use the embedded form.
class paged_index
{
public:
    using index_payload = std::array<std::uint8_t, 32>;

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
    paged_index(checkpoint_store store, std::uint64_t key_limit, std::uint32_t pages, std::size_t cache_pages = 64);
    explicit paged_index(checkpoint_store store, std::size_t cache_pages = 64);
    using root_publisher = std::function<void(const byte_buffer&)>;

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
    void set_cache_pages(std::size_t pages);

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

    struct cached_node
    {
        page_ref ref;
        index_node node;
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
    std::vector<std::uint64_t> bitmap_;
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
    bool poisoned_ = false, cache_publications_ = false;
    mutable std::mutex mutex_;
    void geometry();
    void format(bool whole_auxiliary);
    void recover(std::span<const std::uint8_t> bytes);
    friend class stripe_array;
    static constexpr std::size_t max_contiguous_changes = 1024;
    // The enclosing native write can publish several embedded roots in one checkpoint_store commit.
    void apply_joined(
        std::span<const index_change> input,
        std::optional<byte_buffer> context,
        const root_publisher& publisher,
        std::optional<checkpoint_store::auxiliary_page> tail = {}
    );
    void publish(const byte_buffer& root, const root_publisher& publisher = {});
    byte_buffer checkpoint(const page_ref& root, std::uint64_t entries, std::span<const std::uint8_t> context) const;
    byte_buffer encode(const index_node& node, const page_ref& ref) const;
    index_node decode(
        std::span<const std::uint8_t> bytes,
        const page_ref& ref,
        std::uint8_t level,
        std::uint64_t prefix
    ) const;
    void remember(const page_ref& ref, const index_node& node) const;
    index_node load(const page_ref& ref, std::uint8_t level, std::uint64_t prefix, bool strict = false) const;
    static void put_ref(encoder& e, const page_ref& ref);
    page_ref get_ref(decoder& d) const;
    void mark(std::uint32_t slot, bool used);
    bool marked(std::uint32_t slot) const;
    std::uint32_t allocate(index_transaction& tx);
    page_ref edit(
        const page_ref& ref,
        std::uint8_t level,
        std::uint64_t prefix,
        std::span<const index_change> changes,
        index_transaction& tx
    );
    std::uint64_t visit_page(std::vector<page_visit>& pending, bool strict, std::vector<std::uint64_t>& seen) const;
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
    };

    bool scrub_pages(scrub_cursor& cursor, std::size_t max_pages_per_step) const;
};
} // namespace tau::shora
