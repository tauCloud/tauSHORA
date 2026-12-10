#include <tau/shora/pool/pool.hpp>

namespace tau::shora
{
std::string storage_pool::index_name(const std::string& name) const
{
    return "block/" + state_.id + "/" + volume(name).uuid;
}

void storage_pool::create_index(
    const std::string& name,
    std::uint64_t limit,
    std::uint32_t pages,
    const std::shared_ptr<void>& lease
)
{
    std::scoped_lock lock(mutex_);
    can_modify();
    authorize_volume(name, lease);
    const auto& anchor = attached(0);
    anchor.array->create_index(anchor.volume, index_name(name), limit, pages, anchor.lease);
}

bool storage_pool::has_index(const std::string& name) const
{
    std::scoped_lock lock(mutex_);
    return attached(0).array->has_index(index_name(name));
}

bool storage_pool::index_writable(const std::string& name) const
{
    std::scoped_lock lock(mutex_);
    return !poisoned_ && attached(0).array->index_writable(index_name(name));
}

std::uint64_t storage_pool::index_limit(const std::string& name) const
{
    std::scoped_lock lock(mutex_);
    return attached(0).array->index_limit(index_name(name));
}

std::optional<paged_index::index_payload> storage_pool::index_get(const std::string& name, std::uint64_t key) const
{
    std::scoped_lock lock(mutex_);
    require(!poisoned_, errc::unavailable, "pool needs reassembly");
    return attached(0).array->index_get(index_name(name), key);
}

byte_buffer storage_pool::index_context(const std::string& name) const
{
    std::scoped_lock lock(mutex_);
    return attached(0).array->index_context(index_name(name));
}

void storage_pool::set_index_cache_pages(const std::string& name, std::size_t pages)
{
    std::scoped_lock lock(mutex_);
    attached(0).array->set_index_cache_pages(index_name(name), pages);
}

paged_index::statistics storage_pool::index_stats(const std::string& name) const
{
    std::scoped_lock lock(mutex_);
    return attached(0).array->index_stats(index_name(name));
}

void storage_pool::index_apply(
    const std::string& name,
    std::span<const paged_index::index_change> changes,
    std::optional<byte_buffer> context,
    const std::shared_ptr<void>& lease
)
{
    std::scoped_lock lock(mutex_);
    can_modify();
    authorize_volume(name, lease);
    const auto& anchor = attached(0);
    // Completes in RAM like a write; the next commit of group 0 carries it (S1-8b).
    anchor.array->index_apply(anchor.volume, index_name(name), changes, std::move(context), anchor.lease);
}
} // namespace tau::shora
