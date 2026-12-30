#include <tau/shora/array/stripe_array.hpp>
#include "stripe_internal.hpp"

#include <algorithm>

namespace tau::shora
{
stripe_array::root_reservation::root_reservation(stripe_array& array, const std::string& id, std::size_t context)
    : sync(*array.sync_)
{
    require(context <= paged_index::max_context, errc::bounds, "index context exceeds budget");
    const auto bytes = array.index(id).root_header + context;
    if (bytes <= index_root_reserve)
    {
        return;
    }
    const std::scoped_lock lock(sync.pending);
    entry = sync.reserved_roots.emplace(id, bytes);
    try
    {
        array.check_checkpoint_budget(array.zone_count_);
    }
    catch (...)
    {
        sync.reserved_roots.erase(*entry);
        throw;
    }
}

stripe_array::root_reservation::~root_reservation()
{
    if (entry)
    {
        const std::scoped_lock lock(sync.pending);
        sync.reserved_roots.erase(*entry);
    }
}

std::size_t stripe_array::index_cache_limit(const std::string& id) const
{
    return id == checksum_index || id == options_.index_cache_id ? options_.index_cache_pages : 64;
}

const stripe_array::index_state& stripe_array::index(const std::string& id) const
{
    auto it = indexes_.find(id);
    require(it != indexes_.end() && it->second.tree, errc::invalid, "unknown native index");
    return it->second;
}

paged_index::root_publisher stripe_array::index_publisher(const std::string& id)
{
    return [this, id](const byte_buffer& root)
    {
        auto& item = indexes_.at(id);
        auto old = item.root;
        item.root = root;
        // A deferred tree publishes its own root only with a clean overlay (membership repair), outside
        // its lock: the checkpoint must not capture it again. A tree being created is not set yet.
        publishing_ = item.tree.get();
        try
        {
            publish();
        }
        catch (...)
        {
            publishing_ = nullptr;
            item.root = std::move(old);
            throw;
        }
        publishing_ = nullptr;
    };
}

// Called only on assembly before replay or immediately after a checkpoint
// under exclusive admission. Repartitioning a dirty tree would lose context.
void stripe_array::configure_overlay_limits()
{
    const auto count = static_cast<std::uint32_t>(indexes_.size());
    require(count && count <= 64 && indexes_.contains(checksum_index), errc::corrupt, "bad native index roster");
    auto checksums = journal_.dirty_page_limit;
    auto other = paged_index::default_dirty_page_limit;
    if (format_version_ == native_format_version_v9 && count > 1)
    {
        // Reserve at least a quarter of the array budget for user indexes.
        // Even 63 trees get at least 65 nodes each, enough for two radix paths.
        checksums = std::min(checksums, v9_overlay_pages * 3 / 4);
        other = std::min(other, (v9_overlay_pages - checksums) / (count - 1));
    }
    for (auto& [id, item] : indexes_)
    {
        const auto limit = id == checksum_index ? checksums : std::min(other, item.pages);
        item.tree->set_publication(index_publication::deferred, limit);
    }
}

void stripe_array::create_index(
    const std::string& owner,
    const std::string& id,
    std::uint64_t limit,
    std::uint32_t pages,
    const std::shared_ptr<void>& lease
)
{
    const exclusive_section section(*this);
    require_mutable();
    require(can_write(), errc::read_only, "native index creation needs writable members");
    require(
        volumes_.contains(owner) && !id.empty() && id.size() <= 256 && !indexes_.contains(id) && indexes_.size() < 64,
        errc::invalid,
        "invalid/duplicate native index owner/name"
    );
    authorize_zone(volumes_.at(owner).front(), lease);
    // After the last arena and the journal region (3.2).
    const auto offset = metadata_end();
    index_state item;
    item.owner = owner;
    item.offset = offset;
    item.pages = pages;
    auto [it, inserted] = indexes_.emplace(id, std::move(item));
    (void)inserted;
    try
    {
        {
            const std::scoped_lock lock(sync_->pending);
            check_checkpoint_budget(zone_count_);
        }
        it->second.tree = std::make_unique<paged_index>(
            store_,
            paged_index::page_arena{offset, limit, pages, index_cache_limit(id)},
            index_publisher(id)
        );
    }
    catch (...)
    {
        indexes_.erase(it);
        throw;
    }
    // Its format checkpoint is durable; from now on its changes go to the journal (4.7.2, S1-7e).
    if (format_version_ == native_format_version_v9)
    {
        configure_overlay_limits();
    }
    else
    {
        it->second.tree->set_publication(index_publication::deferred);
    }
    it->second.committed_context = it->second.tree->context();
    it->second.root_header = it->second.root.size();
    it->second.live_root_bytes = it->second.root.size();
}

void stripe_array::check_index_growth(const index_state& item, std::uint64_t limit, std::uint32_t pages) const
{
    const auto end = item.offset + std::uint64_t{item.pages} * paged_index::page_size;
    require(end == metadata_end(), errc::no_space, "another index follows this arena");
    item.tree->check_growth(limit, pages);
    const auto next = checked_add(item.offset, checked_mul(pages, paged_index::page_size));
    require(next <= store_.auxiliary_size(), errc::no_space, "insufficient conventional metadata space");
    store_.require_zero_auxiliary(end, next - end, "index growth requires a zero extension");
}

void stripe_array::grow_index(
    const std::string& owner,
    const std::string& id,
    std::uint64_t limit,
    std::uint32_t pages,
    const std::shared_ptr<void>& lease
)
{
    const exclusive_section section(*this);
    require_mutable();
    require(can_write(), errc::read_only, "index growth needs writable members");
    require(volumes_.contains(owner) && index(id).owner == owner, errc::invalid, "invalid native index owner");
    authorize_zone(volumes_.at(owner).front(), lease);
    auto& item = indexes_.at(id);
    require(item.tree->writable(), errc::read_only, "index growth requires healthy members");
    check_index_growth(item, limit, pages);
    // Commit pending deltas at their original radix height. Then certify the
    // arena descriptor and the expanded root in one native checkpoint.
    publish();
    const auto old = item.pages;
    item.pages = pages;
    try
    {
        item.tree->grow_arena(limit, pages);
    }
    catch (...)
    {
        item.pages = old;
        if (!store_.writable())
        {
            poison();
        }
        throw;
    }
    if (format_version_ == native_format_version_v9)
    {
        configure_overlay_limits();
    }
}

bool stripe_array::prepare_index_step()
{
    const exclusive_section section(*this);
    require_mutable();
    require(can_write(), errc::read_only, "index recovery needs enrolled writable members");
    for (const auto& [id, item] : indexes_)
    {
        if (!item.tree->membership_ready())
        {
            (void)id;
            require(rebuild_.has_value(), errc::corrupt, "index membership change lacks native reconstruction intent");
            try
            {
                item.tree->repair_membership_step();
            }
            catch (...)
            {
                poison();
                throw;
            }
            return false;
        }
    }
    return true;
}

bool stripe_array::has_index(const std::string& id) const
{
    const std::shared_lock state(sync_->state);
    return indexes_.contains(id);
}

bool stripe_array::index_writable(const std::string& id) const
{
    const std::shared_lock state(sync_->state);
    return can_write() && index(id).tree->writable();
}

std::optional<paged_index::index_payload> stripe_array::index_get(const std::string& id, std::uint64_t key) const
{
    const std::shared_lock state(sync_->state);
    require_live();
    return index(id).tree->get(key);
}

std::optional<paged_index::index_pair> stripe_array::index_get_pair(const std::string& id, std::uint64_t first) const
{
    const std::shared_lock state(sync_->state);
    require_live();
    return index(id).tree->get_pair(first);
}

std::shared_ptr<const void> stripe_array::begin_index_scan(const std::string& id, std::size_t pages) const
{
    const std::shared_lock state(sync_->state);
    require_live();
    return index(id).tree->begin_scan(pages);
}

std::optional<paged_index::index_pair> stripe_array::scan_index_pair(
    const std::string& id,
    std::uint64_t first,
    pair_scan& scan
) const
{
    if (options_.test_hook)
    {
        test_point("index.scan_pair", first);
    }
    const std::shared_lock state(sync_->state);
    require_live();
    return index(id).tree->read_pair(first, &scan);
}

byte_buffer stripe_array::index_context(const std::string& id) const
{
    const std::shared_lock state(sync_->state);
    require_live();
    return index(id).tree->context();
}

// A bound session owns the only mutating filesystem. Keep the validated
// working set through capture and verification. No journal replay can
// inherit the larger batch limit. Preserve the checksum tree's share.
void stripe_array::configure_logged_index(const std::string& id)
{
    auto& tree = *index(id).tree;
    tree.set_cache_pages(paged_index::max_array_cache_pages);
    auto& sums = *index(checksum_index).tree;
    sums.prefer_runs_ = tree.prefer_runs_ = true;
    sums.set_cache_pages(std::max<std::size_t>(sums.cache_limit_, 512));
    if (indexes_.size() == 2)
    {
        tree.dirty_limit_ = std::min(tree.pages_, v9_overlay_pages - sums.dirty_limit_);
    }
}

void stripe_array::set_index_cache_pages(const std::string& id, std::size_t pages)
{
    const exclusive_section section(*this);
    auto& tree = *index(id).tree;
    tree.set_cache_pages(pages);
    // A mounted export already holds a decoded map cache. Keep freshly
    // certified pages there too, avoiding a metadata seek on the next lookup.
    tree.cache_publications_ = true;
    index(checksum_index).tree->cache_publications_ = true;
}

paged_index::statistics stripe_array::index_stats(const std::string& id) const
{
    const std::shared_lock state(sync_->state);
    return index(id).tree->stats();
}

bool stripe_array::index_batch_fits(const std::string& id, std::span<const paged_index::index_change> changes) const
{
    const std::shared_lock state(sync_->state);
    require_live();
    return index(id).tree->fits_clean_overlay(changes);
}

std::uint64_t stripe_array::index_limit(const std::string& id) const
{
    const std::shared_lock state(sync_->state);
    return index(id).tree->key_limit();
}

void stripe_array::index_apply(
    const std::string& owner,
    const std::string& id,
    std::span<const paged_index::index_change> changes,
    const std::optional<byte_buffer>& context,
    const std::shared_ptr<void>& lease
)
{
    const operation op(*this);
    for (bool full = false;; full = true)
    {
        if (full)
        {
            // The overlay is full (J7): a checkpoint of the committed state empties it. A failed one
            // poisons the array.
            checkpoint_now();
        }
        const std::shared_lock state(sync_->state);
        require_live();
        require(can_write(), errc::read_only, "native index mutation needs writable members");
        (void)index(id);
        auto& item = indexes_.at(id);
        require(item.owner == owner, errc::invalid, "native index belongs to another volume");
        authorize_zone(volumes_.at(owner).front(), lease);
        std::optional<root_reservation> reserve;
        if (context)
        {
            reserve.emplace(*this, id, context->size());
        }
        // It completes in RAM; the next commit carries it (S1-8a). A refused change leaves everything as
        // it was.
        if (stage_index(item, changes, context) == staged::applied)
        {
            const std::scoped_lock lock(sync_->pending);
            ++sync_->stats.admissions;
            sync_->stats.overlapped += sync_->committing ? 1 : 0;
            return;
        }
        // A change set that does not fit even an emptied overlay is refused.
        require(!full, errc::no_space, "native index overlay cannot hold the change set");
    }
}

stripe_array::staged stripe_array::stage_index(
    index_state& item,
    std::span<const paged_index::index_change> changes,
    const std::optional<byte_buffer>& context,
    deferred_source source
)
{
    auto& tree = *item.tree;
    // One change set at a time per index: the overlay and the recorded changes stay in step, whatever
    // order concurrent requests apply in. Captures hold L4 exclusively, so none runs meanwhile.
    const std::scoped_lock stage(*item.stage);
    require(tree.writable(), errc::read_only, "native index needs healthy writable members");
    try
    {
        if (!tree.apply_deferred(changes, context, source))
        {
            return staged::cold;
        }
    }
    catch (const error& e)
    {
        if (e.code != errc::no_space)
        {
            throw;
        }
        return staged::full;
    }
    const auto before = item.pending.size();
    for (const auto& change : changes)
    {
        item.pending.insert_or_assign(change.key, change.value);
    }
    item.dirty = true;
    if (context && item.live_root_bytes != item.root_header + context->size())
    {
        const std::scoped_lock lock(sync_->pending);
        item.live_root_bytes = item.root_header + context->size();
    }
    // Capture writes one record per distinct key, even when an inode
    // changes several times before the next commit.
    complete((item.pending.size() - before) * journal_format::index_change_bytes);
    return staged::applied;
}

void stripe_array::indexes_committed()
{
    for (auto& [id, item] : indexes_)
    {
        (void)id;
        if (item.tree && item.dirty)
        {
            item.pending.clear();
            item.dirty = false;
            item.committed_context = item.tree->context();
        }
    }
}
} // namespace tau::shora
