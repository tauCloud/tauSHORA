#include <tau/shora/block/block_volume.hpp>
#include <tau/shora/pool/pool.hpp>

namespace tau::shora
{
paged_index::index_payload block_volume::map_value(const block_map_entry& e)
{
    encoder out;
    out.u64(e.sequence);
    out.u32(e.zone);
    out.u32(e.slot);
    out.u8(e.discarded);
    out.u32(e.checksum);
    paged_index::index_payload value{};
    std::copy(out.bytes.begin(), out.bytes.end(), value.begin());
    return value;
}

block_volume::block_map_entry block_volume::map_decode(const paged_index::index_payload& value)
{
    decoder d{value};
    block_map_entry e;
    e.sequence = d.u64();
    e.zone = d.u32();
    e.slot = d.u32();
    auto discarded = d.u8();
    e.checksum = d.u32();
    require(e.sequence && discarded <= 1, errc::corrupt, "invalid paged block entry");
    e.discarded = discarded;
    while (d.pos < d.bytes.size())
    {
        require(d.u8() == 0, errc::corrupt, "nonzero block index padding");
    }
    return e;
}

block_volume::block_map_entry block_volume::map_entry(std::uint64_t lba) const
{
    if (!paged_)
    {
        return map_.at(static_cast<std::size_t>(lba));
    }
    if (auto it = recovery_overlay_.find(lba); it != recovery_overlay_.end())
    {
        return it->second;
    }
    auto value = pool_ ? pool_->index_get(id_, lba) : array_->index_get("block/" + id_, lba);
    auto entry = value ? map_decode(*value) : block_map_entry{};
    require(
        !entry.sequence || (entry.zone > 0 && entry.zone < zones_.size() && entry.slot < slots_),
        errc::corrupt,
        "block index address exceeds geometry"
    );
    return entry;
}

bool block_volume::map_writable() const
{
    return !paged_ || (pool_ ? pool_->index_writable(id_) : array_->index_writable("block/" + id_));
}

byte_buffer block_volume::map_context() const
{
    return pool_ ? pool_->index_context(id_) : array_->index_context("block/" + id_);
}

byte_buffer block_volume::map_checkpoint(
    std::uint64_t sequence,
    const std::vector<std::uint32_t>& used,
    const std::vector<std::uint32_t>& live
) const
{
    if (checkpointed_)
    {
        return recovery_checkpoint(sequence, used, live);
    }
    encoder legacy;
    legacy.u64(sequence);
    return std::move(legacy.bytes);
}

void block_volume::map_apply(
    std::span<const paged_index::index_change> changes,
    std::uint64_t sequence,
    const std::vector<std::uint32_t>* used,
    const std::vector<std::uint32_t>* live
)
{
    auto context = map_checkpoint(sequence, used ? *used : used_, live ? *live : live_);
    if (pool_)
    {
        pool_->index_apply(id_, changes, context, lease_);
    }
    else
    {
        array_->index_apply(id_, "block/" + id_, changes, context, lease_);
    }
}

void block_volume::create_map(std::uint64_t blocks)
{
    if (pool_ ? pool_->has_index(id_) : array_->has_index("block/" + id_))
    {
        auto limit = pool_ ? pool_->index_limit(id_) : array_->index_limit("block/" + id_);
        auto stats = pool_ ? pool_->index_stats(id_) : array_->index_stats("block/" + id_);
        auto context = map_context();
        bool format_context = context.empty() || (checkpointed_ && context == recovery_checkpoint(0, used_, live_));
        require(
            limit == blocks && !stats.entries && format_context && map_writable(),
            errc::invalid,
            "existing block index is not an empty format intent"
        );
        return;
    }
    // Provision every possible leaf plus a full 32-key COW path budget, so a
    // native append cannot run out of map space after its data is durable.
    std::uint64_t nodes = (blocks + 63) / 64, total = nodes;
    unsigned levels = 1;
    while (nodes > 1)
    {
        nodes = (nodes + 63) / 64;
        total = checked_add(total, nodes);
        ++levels;
    }
    total = checked_add(total, 33ULL * levels);
    require(total <= paged_index::max_pages, errc::no_space, "block map exceeds paged arena limit");
    if (pool_)
    {
        pool_->create_index(id_, blocks, static_cast<std::uint32_t>(total), lease_);
    }
    else
    {
        array_->create_index(id_, "block/" + id_, blocks, static_cast<std::uint32_t>(total), lease_);
    }
}

void block_volume::set_map_cache_pages(std::size_t pages)
{
    std::lock_guard lock(mutex_);
    if (!paged_)
    {
        return;
    }
    if (pool_)
    {
        pool_->set_index_cache_pages(id_, pages);
    }
    else
    {
        array_->set_index_cache_pages("block/" + id_, pages);
    }
}

std::optional<paged_index::statistics> block_volume::map_stats() const
{
    std::lock_guard lock(mutex_);
    if (!paged_)
    {
        return {};
    }
    return pool_ ? pool_->index_stats(id_) : array_->index_stats("block/" + id_);
}
} // namespace tau::shora
