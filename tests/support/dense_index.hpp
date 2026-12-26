#pragma once
// Metadata-only exercise of the embedded checksum index. Sample the
// production v9 geometry and payload format without simulating data I/O
// for every stripe. Only the calibration stripe runs through RAID.
#include "v9.hpp"

#include <random>

namespace tau::shora::test::dense_index
{
inline constexpr raid_config layout{raid_layout::raid10, 4};
inline constexpr std::uint32_t unit = 64_KiB;
inline constexpr auto stripes = hc620_geometry.capacity_blocks * hc620_geometry.block_size / unit;

struct geometry
{
    std::uint64_t keys;
    std::uint32_t pages, dirty;
    std::size_t cache;

    std::uint64_t bytes() const
    {
        return checkpoint_store::media_size + std::uint64_t{pages} * paged_index::page_size;
    }
};

// One 32-bit checksum per member, little endian followed by zero padding.
// The calibration stripe has different data in each mirror pair. Other keys
// contain deterministic synthetic values, including identical mirror pairs.
inline paged_index::index_payload value(std::uint64_t key, bool updated = false)
{
    static const std::array seed{crc32c(byte_buffer(unit, 0x53)), crc32c(byte_buffer(unit, 0x54))};
    paged_index::index_payload out{};
    for (unsigned i = 0; i < 4; ++i)
    {
        auto crc = seed[i % 2] + static_cast<std::uint32_t>(key) * (0x9e3779b9U + (i % 2) * 2);
        crc ^= updated ? UINT32_MAX : 0;
        for (unsigned byte = 0; byte < 4; ++byte)
        {
            out[4 * i + byte] = static_cast<std::uint8_t>(crc >> (8 * byte));
        }
    }
    return out;
}

inline geometry calibrate(std::uint32_t zones, std::uint32_t dirty = 16384)
{
    require(zones && zones <= hc620_logical, errc::invalid, "invalid logical zone count");
    v9_rig rig(layout, zones + (zones >= 1024 ? 4 : 1));
    array_options options;
    options.journal_bytes = 128_MiB;
    options.dirty_page_limit = dirty;
    auto a = rig.create(zones, unit, options);
    const auto keys = a->index_limit("native/checksums");
    byte_buffer stripe(std::size_t{2} * unit, 0x53);
    std::fill_n(stripe.begin() + unit, unit, 0x54);
    a->append(0, stripe, true);
    const auto stats = require_value(a->checksum_stats(), errc::corrupt, "missing checksum tree");
    check(
        keys == std::uint64_t{zones} * stripes && stats.entries == 1 && a->index_get("native/checksums", 0) == value(0),
        "synthetic checksum geometry or encoding differs from native v9"
    );
    return {keys, stats.total_pages, a->journal_layout().dirty_page_limit, options.index_cache_pages};
}

inline std::uint64_t dense_pages(std::uint64_t keys)
{
    std::uint64_t sum = 0;
    do
    {
        keys = (keys + 63) / 64;
        sum += keys;
    } while (keys > 1);
    return sum;
}

struct progress
{
    std::uint64_t entries = 0, checkpoints = 0, pages_written = 0, peak_dirty = 0;
};

template <typename Observer>
progress populate(checkpoint_store& store, geometry g, Observer observe)
{
    paged_index tree(store, {0, g.keys, g.pages, g.cache}, [&](const byte_buffer& root) { store.commit(root); });
    tree.set_publication(index_publication::deferred, g.dirty);
    progress p;
    auto publish = [&]
    {
        p.peak_dirty = std::max<std::uint64_t>(p.peak_dirty, tree.dirty_pages());
        auto capture = value_or_throw(tree.capture(store.sequence() + 1));
        // Merge adjacent pages into bounded runs for the public store API.
        // Verify all four copies before committing the small root.
        std::ranges::sort(capture.pages, {}, &checkpoint_store::auxiliary_page::offset);
        // runs owns spans into the separately allocated chunk payloads.
        std::vector<byte_buffer> chunks;
        std::vector<checkpoint_store::auxiliary_page> runs;
        for (const auto& page : capture.pages)
        {
            if (runs.empty() || page.offset != runs.back().offset + chunks.back().size()
                || chunks.back().size() == 1_MiB)
            {
                runs.push_back({page.offset, {}});
                chunks.emplace_back();
            }
            auto& bytes = chunks.back();
            bytes.insert(bytes.end(), page.bytes.begin(), page.bytes.end());
            runs.back().bytes = bytes;
        }
        store.write_verified_pages(runs);
        store.commit(capture.root);
        tree.checkpoint_durable(capture);
        ++p.checkpoints;
        p.pages_written += capture.pages.size();
        observe(p);
    };

    std::vector<paged_index::index_change> changes(stripes);
    while (p.entries < g.keys)
    {
        for (auto& change : changes)
        {
            change = {p.entries, value(p.entries)};
            ++p.entries;
        }
        // Aligned groups of 4096 keys visit 64 leaves and one ancestor
        // per level. Leave room for the next complete zone.
        tree.apply_deferred(changes);
        if (tree.checkpoint_due() || tree.dirty_pages() + 64 + tree.stats().height > g.dirty || p.entries == g.keys)
        {
            publish();
        }
    }
    const auto used = tree.stats().used_pages;
    check(used == dense_pages(g.keys) && p.peak_dirty <= g.dirty, "dense checksum budget mismatch");

    // A fully occupied key space must still have room for a COW update.
    const std::array<paged_index::index_change, 2> ends{{{0, value(0, true)}, {g.keys - 1, value(g.keys - 1, true)}}};
    tree.apply_deferred(ends);
    publish();
    check(tree.stats().used_pages == used, "boundary update leaked pages");
    return p;
}

inline void verify(const paged_index& tree, std::uint64_t keys, bool exhaustive)
{
    const auto stats = tree.stats();
    check(
        tree.key_limit() == keys && stats.entries == keys && stats.used_pages == dense_pages(keys)
            && stats.allocator_bytes == (stats.total_pages + 63ULL) / 64 * 8,
        "dense index or allocation bitmap did not recover"
    );
    const auto verify_key = [&](std::uint64_t key)
    { check(tree.get(key) == value(key, key == 0 || key == keys - 1), "dense checksum value mismatch"); };
    if (exhaustive)
    {
        for (std::uint64_t i = 0; i < keys; ++i)
        {
            verify_key(i);
        }
        return;
    }
    for (std::uint64_t i : {0U, 1U, 63U, 64U, 4094U, 4095U})
    {
        verify_key(i);
        verify_key(keys - i - 1);
    }
    std::mt19937_64 random(47011); // NOLINT(bugprone-random-generator-seed) Fixed probes.
    for (unsigned i = 0; i < 256; ++i)
    {
        verify_key(random() % keys);
    }
}
} // namespace tau::shora::test::dense_index
