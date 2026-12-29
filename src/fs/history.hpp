#pragma once
#include <tau/shora/fs/shora_fs.hpp>

namespace tau::shora
{
// Format 4. The order keys are independent of slot reuse. The RAM
// indexes are disposable and rebuilt from checked chains on every open.
struct shora_fs::catalogue
{
    catalogue() = default;
    ~catalogue() = default;
    catalogue(const catalogue&) = delete;
    catalogue& operator=(const catalogue&) = delete;
    catalogue(catalogue&&) = delete;
    catalogue& operator=(catalogue&&) = delete;

    using stamp = std::pair<std::uint64_t, std::uint64_t>;

    struct links
    {
        std::uint32_t slot = none, prev = none, next = none;
        std::uint64_t last = 0;
    };

    struct point
    {
        history_point info{};
        std::uint64_t high = 0;
        links link{};
        std::size_t weight = 1;
    };

    struct image
    {
        file info;
        std::uint64_t death = 0;
        links link{};
        name_slots names{};
        std::size_t slots() const;
    };

    struct undo
    {
        std::uint64_t ino = 0, death = 0;
        extent run;
        bool hole = false;
        links link{};
        bool protect_on_insert = false;
    };

    struct chain
    {
        std::uint32_t head = none, count = 0;
    };

    struct hold
    {
        history_keep info{};
        links link{};
        std::map<std::uint64_t, image> members;
        std::uint32_t digest() const;
        void verify(const catalogue& c, const shora_fs& fs) const;
    };

    chain cuts, images, undos, descriptors;
    std::map<std::uint64_t, hold> keeps;
    std::set<stamp> pins;
    std::uint64_t kept_bytes = 0;
    std::uint32_t kept_crc = 0;
    void protect(const undo& u, bool add);
    std::uint32_t recorded_slots = 0, cached = 0;
    history_options policy;
    std::int64_t sampled = 0;
    bool changed = false;
    std::map<std::uint64_t, point> points;
    std::map<stamp, image> prior;
    std::map<stamp, undo> records;

    // The latest cut at each EOF is sufficient under FIFO expiration.
    // At most 24 * 2^24 slots. 29 jumps can cross any retained prefix.
    struct readers
    {
        struct jump
        {
            std::uint64_t end = 0;
            std::array<std::uint64_t, 29> up{};
        };

        std::map<stamp, std::uint64_t> ends;
        std::map<stamp, jump> chain;
        void add(const file& f, std::uint64_t cut, const readers* base = nullptr);
        void remove(const file& f, std::uint64_t cut);
        void install(readers& added);
        std::uint64_t latest(std::uint64_t ino, std::uint64_t pos) const;
        void split(std::uint64_t ino, std::uint64_t pos, std::uint64_t& end) const;
    };

    // A range of at most 2048 pages needs at most two aligned blocks
    // per level. A point lookup visits exactly twelve ancestor keys.
    struct intervals
    {
        using key = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>;
        std::set<key> blocks, edges;
        void update(const undo& u, bool insert);
        std::uint64_t covering(
            std::uint64_t ino,
            std::uint64_t pos,
            std::uint64_t cut = UINT64_MAX,
            statistics* work = nullptr
        ) const;
        void split(std::uint64_t ino, std::uint64_t pos, std::uint64_t& end) const;
    };

    struct charge
    {
        std::uint64_t generation = 0, bytes = 0;
    };

    using expiry = std::tuple<std::uint64_t, bool, stamp>;
    std::set<expiry> expires;
    std::set<stamp> by_inode;
    readers sampled_files, held_files;
    intervals displaced;
    std::vector<charge> payload;
    void account(const shora_fs& fs, const undo& u, bool add);

    using namespace_map = std::map<std::uint64_t, file>;
    using mappings = std::map<std::uint64_t, const undo*>;
    using selection = std::map<std::uint64_t, mappings>;

    void encode(encoder& e) const;
    const hold& kept(std::uint64_t id) const;
    namespace_map entries(const shora_fs& fs, std::uint64_t id, bool saved) const;
    static void put_keep(edit& tx, const hold& k);
    static void put_member(edit& tx, image& i, bool manifest);
    static void put_undo(edit& tx, const undo& u);
    void validate(const shora_fs& fs);
    void validate_names(const shora_fs& fs) const;
    void check_tail(const shora_fs& fs, const file& f, std::uint64_t cut) const;
    const point& find(std::uint64_t id) const;
    namespace_map names(const shora_fs& fs, const point& cut) const;
    selection select(const namespace_map& entries, std::uint64_t id) const;
    void walk(
        const shora_fs& fs,
        const file& info,
        const mappings& selected,
        std::uint64_t first,
        std::uint64_t end,
        const std::function<void(const extent&, std::uint64_t, std::uint64_t)>& visit
    ) const;
    namespace_map describe(const shora_fs& fs, std::uint64_t id, bool saved) const;
    std::vector<history_gap> read(
        const shora_fs& fs,
        const file& info,
        const mappings& selected,
        std::uint64_t first,
        std::uint64_t end,
        byte_buffer* output
    ) const;
};

// Only new nodes, retired keys and link replacements. No shared mutation
// until publication succeeds, including during unreachable batch writes.
struct shora_fs::history_delta : catalogue
{
    catalogue& old;
    explicit history_delta(catalogue& current);
    std::uint64_t through = 0;
    std::set<stamp> drop_images, drop_undos;
    std::vector<std::pair<links*, links>> patches;
    std::set<expiry>::iterator cursor;
    std::set<std::uint64_t> released_keeps;
    std::map<std::uint64_t, std::size_t> weights;
    bool relocating = false;
    bool administrative() const;
    void refresh();
    void manifest(edit& tx, hold& k);
    void install_keeps(shora_fs& fs) noexcept;
    bool evict(edit& tx);
    bool prune(edit& tx);
    void capture(edit& tx, const inode& item, std::uint64_t first, std::uint64_t end, bool writing);
    void prepare(edit& tx);
    void link_lists(edit& tx);
    bool store(edit& tx);
    void commit(shora_fs& fs) noexcept;
};
} // namespace tau::shora
