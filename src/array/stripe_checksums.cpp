#include <tau/shora/array/stripe_array.hpp>
#include "stripe_internal.hpp"

#include <algorithm>

namespace tau::shora
{
std::size_t stripe_array::stripe_count(const zone_mapping& zone) const
{
    return zone.sealed;
}

namespace
{
// Member checksums held by one index entry.
constexpr std::uint32_t checksums_per_entry = std::tuple_size_v<paged_index::index_payload> / sizeof(std::uint32_t);
} // namespace

// Each stripe uses ceil(members / 8) consecutive keys, so arrays of up to eight
// members keep one key per stripe and wider rosters remain supported.
std::uint32_t stripe_array::checksum_slots() const
{
    return (store_.config().members + checksums_per_entry - 1) / checksums_per_entry;
}

std::uint64_t stripe_array::checksum_key(std::uint32_t zone, std::size_t stripe, std::uint32_t slot) const
{
    auto per_zone = checked_mul(geometry_.capacity_blocks, geometry_.block_size) / unit_;
    return checked_add(checked_mul(checked_add(checked_mul(zone, per_zone), stripe), checksum_slots()), slot);
}

std::uint64_t stripe_array::checksum_limit() const
{
    auto stripes = checked_mul(geometry_.capacity_blocks, geometry_.block_size) / unit_;
    // Reserve the complete growable logical domain. Reset reuses its keys.
    return checked_mul(checked_mul(logical_zone_limit(), stripes), checksum_slots());
}

bool stripe_array::checksum_ready() const
{
    return indexes_.contains(checksum_index) && indexes_.at(checksum_index).tree
           && indexes_.at(checksum_index).tree->writable();
}

// Every node of a full checksum tree plus a copy-on-write path reserve per level. Deferred
// publication reserves journal_.dirty_page_limit more pages (RFC 0023 3.2).
std::uint64_t stripe_array::checksum_tree_pages(unsigned* levels_out) const
{
    std::uint64_t nodes = (checksum_limit() + 63) / 64;
    std::uint64_t total = nodes;
    unsigned levels = 1;
    while (nodes > 1)
    {
        nodes = (nodes + 63) / 64;
        total = checked_add(total, nodes);
        ++levels;
    }
    if (levels_out)
    {
        *levels_out = levels;
    }
    return checked_add(total, 65ULL * levels);
}

void stripe_array::create_checksum_index()
{
    auto limit = checksum_limit();
    auto total = checked_add(checksum_tree_pages(), journal_.dirty_page_limit);
    require(total <= paged_index::max_pages, errc::no_space, "native checksum arena exceeds index limit");
    index_state item;
    item.offset = tail_region_size();
    item.pages = static_cast<std::uint32_t>(total);
    auto [it, inserted] = indexes_.emplace(checksum_index, std::move(item));
    (void)inserted;
    it->second.tree = std::make_unique<paged_index>(
        store_,
        paged_index::page_arena{it->second.offset, limit, it->second.pages, options_.index_cache_pages},
        index_publisher(checksum_index)
    );
    it->second.tree->cache_publications_ = store_.config().layout == raid_layout::stripe;
    it->second.tree->set_publication(index_publication::deferred, journal_.dirty_page_limit);
}

std::vector<std::uint32_t> stripe_array::stripe_checksums(
    const zone_mapping& zone,
    std::size_t stripe,
    page_probe* probe
) const
{
    require(stripe < stripe_count(zone), errc::bounds, "native checksum stripe out of bounds");
    std::vector<std::uint32_t> sums;
    const auto members = store_.config().members;
    for (std::uint32_t slot = 0; slot < checksum_slots(); ++slot)
    {
        const auto value = require_value(
            index(checksum_index).tree->lookup(checksum_key(zone.logical, stripe, slot), nullptr, nullptr, probe),
            errc::corrupt,
            "sealed native stripe lacks protected checksums"
        );
        decoder d{value};
        for (std::uint32_t i = 0; i < checksums_per_entry && sums.size() < members; ++i)
        {
            sums.push_back(d.u32());
        }
        while (d.pos < d.bytes.size())
        {
            require(d.u8() == 0, errc::corrupt, "nonzero native checksum padding");
        }
    }
    return sums;
}

std::vector<paged_index::index_change> stripe_array::checksum_changes(
    std::uint32_t zone,
    std::size_t first,
    std::span<const std::uint32_t> sums
) const
{
    const auto members = store_.config().members;
    require(sums.size() % members == 0, errc::invalid, "native checksum width mismatch");
    const auto slots = checksum_slots();
    std::vector<paged_index::index_change> changes;
    changes.reserve(sums.size() / members * slots);
    for (std::size_t stripe = 0; stripe < sums.size() / members; ++stripe)
    {
        const auto shard = sums.subspan(stripe * members, members);
        for (std::uint32_t slot = 0; slot < slots; ++slot)
        {
            encoder e;
            const std::size_t from = static_cast<std::size_t>(slot) * checksums_per_entry;
            const auto to = std::min<std::size_t>(members, from + checksums_per_entry);
            for (auto i = from; i < to; ++i)
            {
                e.u32(shard[i]);
            }
            paged_index::index_payload value{};
            std::copy(e.bytes.begin(), e.bytes.end(), value.begin());
            changes.push_back({checksum_key(zone, first + stripe, slot), value});
        }
    }
    return changes;
}

// The checksum tree publishes deferred (RFC 0023 4.7.2): the changes go to its overlay, the journal
// carries them as zone_delta sums, and the next checkpoint captures the overlay.
stripe_array::staged stripe_array::persist_checksums(
    std::uint32_t zone,
    std::size_t first,
    const std::vector<std::vector<std::uint32_t>>& sums,
    deferred_source source
)
{
    if (!sums.empty())
    {
        require(
            first == stripe_count(mapping(zone)),
            errc::corrupt,
            "checksum publication would replace committed stripes"
        );
        auto per_zone = checked_mul(geometry_.capacity_blocks, geometry_.block_size) / unit_;
        require(
            first <= per_zone && sums.size() <= per_zone - first,
            errc::bounds,
            "checksum publication exceeds zone capacity"
        );
        std::vector<std::uint32_t> flat;
        flat.reserve(sums.size() * store_.config().members);
        for (const auto& stripe : sums)
        {
            require(stripe.size() == store_.config().members, errc::invalid, "native checksum width mismatch");
            flat.insert(flat.end(), stripe.begin(), stripe.end());
        }
        const auto changes = checksum_changes(zone, first, flat);
        auto& tree = *index(checksum_index).tree;
        for (std::size_t at = 0; at < changes.size();)
        {
            const auto n = std::min(changes.size() - at, paged_index::max_deferred_changes);
            const auto batch = std::span(changes).subspan(at, n);
            try
            {
                if (!tree.apply_deferred(batch, {}, source))
                {
                    return staged::cold;
                }
            }
            catch (const error& e)
            {
                // The overlay is full (J7): the caller checkpoints the committed state, which empties
                // it, and retries; the batches applied so far are applied again, with the same values.
                if (e.code != errc::no_space)
                {
                    throw;
                }
                return staged::full;
            }
            at += n;
        }
    }
    return staged::applied;
}

std::optional<paged_index::statistics> stripe_array::checksum_stats() const
{
    const std::shared_lock state(sync_->state);
    return index(checksum_index).tree->stats();
}
} // namespace tau::shora
