#include <tau/shora/array/stripe_array.hpp>

#include <algorithm>

namespace tau::shora
{
const stripe_array::index_state& stripe_array::index(const std::string& id) const
{
    auto it = indexes_.find(id);
    require(it != indexes_.end() && it->second.tree, errc::invalid, "unknown native index");
    return it->second;
}

paged_index::root_publisher stripe_array::index_publisher(const std::string& id, std::function<void()> commit)
{
    return [this, id, commit = std::move(commit)](const byte_buffer& root)
    {
        auto& item = indexes_.at(id);
        auto old = item.root;
        item.root = root;
        try
        {
            if (commit)
            {
                commit();
            }
            else
            {
                publish(zones_);
            }
        }
        catch (...)
        {
            item.root = std::move(old);
            throw;
        }
    };
}

void stripe_array::create_index(
    const std::string& owner,
    const std::string& id,
    std::uint64_t limit,
    std::uint32_t pages,
    const std::shared_ptr<void>& lease
)
{
    std::lock_guard lock(mutex_);
    require(can_write(), errc::read_only, "native index creation needs writable members");
    require(
        volumes_.contains(owner) && !id.empty() && id.size() <= 256 && !indexes_.contains(id) && indexes_.size() < 64,
        errc::invalid,
        "invalid/duplicate native index owner/name"
    );
    authorize_zone(volumes_.at(owner).front(), lease);
    std::uint64_t offset = tail_region_size();
    for (const auto& [name, item] : indexes_)
    {
        (void)name;
        offset = std::max(offset, checked_add(item.offset, checked_mul(item.pages, paged_index::page_size)));
    }
    index_state item;
    item.owner = owner;
    item.offset = offset;
    item.pages = pages;
    auto [it, inserted] = indexes_.emplace(id, std::move(item));
    (void)inserted;
    try
    {
        it->second.tree = std::make_unique<paged_index>(
            store_,
            paged_index::page_arena{offset, limit, pages, 64},
            index_publisher(id)
        );
    }
    catch (...)
    {
        indexes_.erase(it);
        throw;
    }
}

bool stripe_array::prepare_index_step()
{
    std::lock_guard lock(mutex_);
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
                poisoned_ = true;
                throw;
            }
            return false;
        }
    }
    return true;
}

bool stripe_array::has_index(const std::string& id) const
{
    std::lock_guard lock(mutex_);
    return indexes_.contains(id);
}

bool stripe_array::index_writable(const std::string& id) const
{
    std::lock_guard lock(mutex_);
    return can_write() && index(id).tree->writable();
}

std::optional<paged_index::index_payload> stripe_array::index_get(const std::string& id, std::uint64_t key) const
{
    std::lock_guard lock(mutex_);
    require(!poisoned_, errc::unavailable, "native array needs reassembly");
    return index(id).tree->get(key);
}

byte_buffer stripe_array::index_context(const std::string& id) const
{
    std::lock_guard lock(mutex_);
    return index(id).tree->context();
}

void stripe_array::set_index_cache_pages(const std::string& id, std::size_t pages)
{
    std::lock_guard lock(mutex_);
    auto& tree = *index(id).tree;
    tree.set_cache_pages(pages);
    // A mounted export already holds a decoded map cache. Keep freshly
    // certified pages there too, avoiding a metadata seek on the next lookup.
    tree.cache_publications_ = true;
    if (paged_checksums_)
    {
        index(checksum_index).tree->cache_publications_ = true;
    }
}

paged_index::statistics stripe_array::index_stats(const std::string& id) const
{
    std::lock_guard lock(mutex_);
    return index(id).tree->stats();
}

std::uint64_t stripe_array::index_limit(const std::string& id) const
{
    std::lock_guard lock(mutex_);
    return index(id).tree->key_limit();
}

void stripe_array::index_apply(
    const std::string& owner,
    const std::string& id,
    std::span<const paged_index::index_change> changes,
    std::optional<byte_buffer> context,
    const std::shared_ptr<void>& lease
)
{
    std::lock_guard lock(mutex_);
    require(can_write(), errc::read_only, "native index mutation needs writable members");
    const auto& item = index(id);
    require(item.owner == owner, errc::invalid, "native index belongs to another volume");
    authorize_zone(volumes_.at(owner).front(), lease);
    item.tree->apply(changes, std::move(context));
}
} // namespace tau::shora
