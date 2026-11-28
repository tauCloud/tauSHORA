#pragma once
#include <tau/shora/meta/checkpoint_store.hpp>
#include <array>
#include <list>

namespace tau::shora {
// Persistent fixed-value radix index on protected HDD conventional metadata.
// Owns an independent Store, or borrows a native Store with an atomic root
// publisher. Native-owned block mappings use the embedded form.
class PagedIndex {
public:
    using Value = std::array<std::uint8_t, 32>;
    struct Change { std::uint64_t key; std::optional<Value> value; };
    struct Stats {
        std::uint64_t entries = 0, reads = 0, writes = 0, hits = 0;
        std::size_t cached_pages = 0, allocator_bytes = 0;
        std::uint32_t used_pages = 0, total_pages = 0;
        std::uint8_t height = 0;
    };
    static constexpr std::uint32_t page_size = 4096, max_pages = 1U << 24;
    static constexpr std::size_t max_changes = 64;
    static constexpr std::size_t max_context = 32 * 1024;
    PagedIndex(Store store, std::uint64_t key_limit, std::uint32_t pages, std::size_t cache_pages = 64);
    explicit PagedIndex(Store store, std::size_t cache_pages = 64);
    using Publisher = std::function<void(const Bytes&)>;
    struct Arena { std::uint64_t offset, key_limit; std::uint32_t pages; std::size_t cache_pages = 64; };
    // Borrowed Store lifetime and non-overlapping arena ownership belong to the
    // caller. Publisher must commit this exact root in ONE Store transaction.
    PagedIndex(Store& store, Arena arena, Publisher publisher);
    PagedIndex(Store& store, std::uint64_t offset, std::span<const std::uint8_t> root,
               Publisher publisher, std::size_t cache_pages = 64);
    Bytes context() const;
    std::uint64_t key_limit() const { return key_limit_; }
    std::optional<Value> get(std::uint64_t key) const;
    // Atomic batch. No-space/invalid input is rejected before member writes.
    void apply(std::span<const Change> changes, std::optional<Bytes> context = {});
    void scrub() const;
    // After Store roster enrollment, verify/copy one reachable page per call.
    // The new membership epoch is published only after every page is complete.
    bool repair_membership_step();
    bool membership_ready() const;
    bool writable() const;
    Stats stats() const;
    // Volatile decoded metadata only. Changing the bound never publishes media.
    static constexpr std::size_t max_cache_pages = 4096;
    void set_cache_pages(std::size_t pages);
private:
    struct Ref {
        std::uint32_t slot = UINT32_MAX;
        std::uint64_t generation = 0;
        std::uint32_t checksum = 0;
        bool operator==(const Ref&) const = default;
        bool operator<(const Ref& b) const;
        bool present() const { return slot != UINT32_MAX; }
    };
    struct Node {
        std::uint8_t level = 0;
        std::uint64_t prefix = 0, mask = 0;
        std::array<Value,64> values{};
        std::array<Ref,64> children{};
    };
    struct Cached { Ref ref; Node node; };
    struct Pending { Ref ref; Bytes bytes; std::unique_ptr<Node> cache_node; };
    struct Transaction {
        std::uint64_t entries;
        std::vector<Pending> pages;
        std::vector<Ref> retired;
        std::vector<std::uint32_t> allocated;
    };
    std::unique_ptr<Store> owned_store_;
    Store& store_;
    Publisher publisher_;
    std::uint64_t offset_ = 0;
    std::string identity_;
    Bytes context_;
    std::uint64_t key_limit_ = 0, entries_ = 0, membership_epoch_ = 0;
    std::uint32_t pages_ = 0, used_ = 0, cursor_ = 0;
    std::uint8_t height_ = 0;
    Ref root_;
    std::size_t cache_limit_;
    std::vector<std::uint64_t> bitmap_;
    mutable std::list<Cached> cache_;
    mutable std::map<Ref,std::list<Cached>::iterator> cache_index_;
    mutable std::uint64_t reads_ = 0, writes_ = 0, hits_ = 0;
    struct PageVisit { Ref ref; std::uint8_t level; std::uint64_t prefix; };
    std::optional<std::vector<PageVisit>> repair_;
    bool poisoned_ = false, cache_publications_ = false;
    mutable std::mutex mutex_;
    void geometry();
    void format(bool whole_auxiliary);
    void recover(std::span<const std::uint8_t> bytes);
    friend class NativeArray;
    static constexpr std::size_t max_contiguous_changes = 1024;
    // The enclosing native write can publish several embedded roots in one Store commit.
    void apply_joined(std::span<const Change> changes, std::optional<Bytes> context,
                      const Publisher& publisher, std::optional<Store::AuxiliaryPage> tail = {});
    void publish(const Bytes& root, const Publisher& publisher = {});
    Bytes checkpoint(const Ref& root, std::uint64_t entries, std::span<const std::uint8_t> context) const;
    Bytes encode(const Node& node, const Ref& ref) const;
    Node decode(std::span<const std::uint8_t> bytes, const Ref& ref, std::uint8_t level, std::uint64_t prefix) const;
    void remember(const Ref& ref, const Node& node) const;
    Node load(const Ref& ref, std::uint8_t level, std::uint64_t prefix, bool strict = false) const;
    static void put_ref(Encoder& e, const Ref& ref);
    Ref get_ref(Decoder& d) const;
    void mark(std::uint32_t slot, bool used);
    bool marked(std::uint32_t slot) const;
    std::uint32_t allocate(Transaction& tx);
    Ref edit(const Ref& ref, std::uint8_t level, std::uint64_t prefix, std::span<const Change> changes, Transaction& tx);
    std::uint64_t visit_page(std::vector<PageVisit>& pending, bool strict, std::vector<std::uint64_t>& seen) const;
    std::uint64_t walk(bool strict, std::vector<std::uint64_t>& seen) const;
public:
    // Volatile progress for one tree. A foreground COW update restarts traversal.
    class ScrubCursor {
        friend class PagedIndex;
        const PagedIndex* owner = nullptr;
        Ref root;
        std::vector<PageVisit> pending;
        std::vector<std::uint64_t> seen;
        std::uint64_t entries = 0;
    };
    bool scrub_pages(ScrubCursor& cursor, std::size_t max_pages_per_step) const;
};
}
