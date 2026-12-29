#pragma once
#include <tau/shora/fs/shora_fs.hpp>

namespace tau::shora
{
// Format 4. Lists run from oldest to newest. The slot numbers and
// backlinks survive a remount. Last selecting cut is derived, never trusted
// from disk. With FIFO eviction an entry dies when that cut leaves.
struct shora_fs::catalogue
{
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
    };

    struct image
    {
        file info;
        std::uint64_t death = 0;
        links link{};
        name_slots names{};
    };

    struct undo
    {
        std::uint64_t ino = 0, death = 0;
        extent run;
        bool hole = false;
        links link{};
    };

    struct chain
    {
        std::uint32_t head = none, count = 0;
    };

    chain cuts, images, undos;
    std::uint32_t recorded_slots = 0;
    history_options policy;
    std::int64_t sampled = 0;
    bool changed = false;
    std::vector<point> points;
    std::vector<image> prior;
    std::vector<undo> records;

    using namespace_map = std::map<std::uint64_t, file>;
    using mappings = std::map<std::uint64_t, const undo*>;
    using selection = std::map<std::uint64_t, mappings>;

    std::size_t slots() const;
    void encode(encoder& e) const;
    void store(edit& tx);
    static void put_undo(edit& tx, const undo& u);
    void prepare(edit& tx, std::size_t begin);
    bool evict(edit& tx);
    void validate(const shora_fs& fs);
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
    namespace_map describe(const shora_fs& fs, std::uint64_t id) const;
    void capture(edit& tx, const inode& item, std::uint64_t first, std::uint64_t end, bool writing);
    std::vector<history_gap> read(
        const shora_fs& fs,
        const file& info,
        const mappings& selected,
        std::uint64_t first,
        std::uint64_t end,
        byte_buffer* output
    ) const;
};
} // namespace tau::shora
