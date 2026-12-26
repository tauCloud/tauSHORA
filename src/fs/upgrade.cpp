#include <tau/shora/fs/shora_fs.hpp>

namespace tau::shora
{
shora_fs::growth_plan shora_fs::plan_growth(std::uint32_t volume_zones, std::uint32_t metadata_pages) const
{
    require(version_ == 2 || version_ == 3, errc::unsupported, "unsupported filesystem growth format");
    return array_.grow_leased(volume_, index_, lease_, volume_zones, metadata_pages, 2 * slots_per_page, false);
}

shora_fs::growth_plan shora_fs::grow(std::uint32_t volume_zones, std::uint32_t metadata_pages)
{
    require(writable_, errc::read_only, "read-only filesystem");
    const auto plan = plan_growth(volume_zones, metadata_pages);
    if (!plan.changed())
    {
        return plan;
    }
    // Never allocate new bookkeeping after the new geometry is durable.
    // Draining may change existing entries, so preserve the vectors in place.
    streams_.reserve(plan.target_volume_zones);
    live_.reserve(plan.target_volume_zones);
    sync();
    const auto applied =
        array_.grow_leased(volume_, index_, lease_, volume_zones, metadata_pages, 2 * slots_per_page, true);
    streams_.resize(applied.target_volume_zones, stream::unknown);
    live_.resize(applied.target_volume_zones, 0);
    limit_ = applied.target_metadata_pages * slots_per_page;
    return applied;
}

void shora_fs::grow_metadata(std::uint32_t pages)
{
    require(pages, errc::bounds, "invalid arena growth");
    grow(0, pages);
}

void shora_fs::upgrade_format(std::uint32_t uid, std::uint32_t gid)
{
    require(writable_, errc::read_only, "read-only filesystem");
    if (version_ == 3)
    {
        return;
    }
    require(version_ == 2, errc::unsupported, "migration requires format 2");
    require(uid != UINT32_MAX && gid != UINT32_MAX, errc::invalid, "invalid migration owner");
    sync();

    // Old inodes and mappings remain reachable throughout preparation.
    // Long-name continuations, file data and zone generations are shared.
    std::size_t needed = 2 * nodes_.size();
    for (const auto& [ino, item] : nodes_)
    {
        (void)ino;
        needed += item.data.size();
    }
    const auto old_live = static_cast<std::uint32_t>(high_ - free_.size());
    require(needed <= limit_ - old_live, errc::no_space, "grow metadata before format 3 migration");

    edit tx(*this);
    tx.version = 3;
    tx.head = none;
    auto root_entry = root_info_;
    root_entry.attrs = {uid, gid, 0700};
    tx.put_root(root_entry);
    // Publish shadow slots as unreachable under the *old* root. They
    // immediately qualify for reuse after an interruption, even in a
    // pre-upgrade reader. Only this edit borrows them until activation.
    auto publish_shadow = [&](auto&& self, std::span<const change> batch) -> void
    {
        // Post-order writes populate fresh slots in allocation order. Each
        // durable prefix therefore has two keys for every slot below high.
        auto high = high_;
        for (std::size_t i = 0; i < batch.size(); i += 2)
        {
            const auto slot = batch[i].key / 2;
            require(slot <= high, errc::corrupt, "gap in shadow allocation");
            if (slot == high)
            {
                ++high;
            }
        }
        auto header = context(2, next_, head_, high, old_live);
        try
        {
            array_.index_apply(volume_, index_, batch, header, lease_);
        }
        catch (const error& e)
        {
            // A fragmented free list can touch more radix leaves than
            // fit in the CoW reserve. Split at a whole record boundary.
            if (e.code != errc::no_space || batch.size() <= 2)
            {
                throw;
            }
            const auto split = (batch.size() / 4) * 2;
            self(self, batch.first(split));
            self(self, batch.subspan(split));
            return;
        }
        ++transaction_;
        while (high_ < high)
        {
            free_.release(high_++);
        }
    };
    const auto flush_batch = [&]
    {
        if (tx.changes.empty())
        {
            return;
        }
        free_.prepare(tx.high);
        publish_shadow(publish_shadow, tx.changes);
        require(high_ == tx.high, errc::corrupt, "incomplete shadow batch");
        tx.changes.clear();
        tx.modified.clear();
    };

    struct replacement
    {
        std::uint32_t inode_slot, attrs, tree;
    };

    std::vector<replacement> roots;
    roots.reserve(nodes_.size());
    tx.released.reserve(needed - nodes_.size());
    for (auto& [ino, old] : nodes_)
    {
        (void)ino;
        old.names.reserve(old.names.size() + 1);
        const auto tree = migrate_tree(old, tx, flush_batch);
        inode item{old.info, tx.allocate(), old.names, {}};
        item.info.attrs = {uid, gid, item.info.directory ? 0700U : 0600U};
        item.names.insert(item.names.begin(), tx.allocate());
        tx.put_inode(item, tx.head, tree);
        roots.push_back({item.slot, item.names.front(), tree});
        tx.head = item.slot;
        if (tx.changes.size() >= 64)
        {
            flush_batch();
        }
    }
    flush_batch();
    array_.flush();

    // No more allocations until the new graph becomes authoritative.
    for (const auto& [ino, old] : nodes_)
    {
        (void)ino;
        tx.released.push_back(old.slot);
        for (const auto& entry : old.data)
        {
            tx.released.push_back(entry.second.slot);
        }
    }
    tx.publish();
    auto current = roots.begin();
    for (auto& [ino, item] : nodes_)
    {
        (void)ino;
        item.slot = current->inode_slot;
        item.names.insert(item.names.begin(), current->attrs);
        item.tree_root = current->tree;
        item.info.attrs = {uid, gid, item.info.directory ? 0700U : 0600U};
        item.data.clear();
        ++current;
    }
    proof_bytes_ = 0;
    array_.flush();
}
} // namespace tau::shora
