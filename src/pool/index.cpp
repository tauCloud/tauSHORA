#include <tau/shora/pool/pool.hpp>
namespace tau::shora {
std::string NativePool::index_name(const std::string& name) const { return "block/"+state_.id+"/"+volume(name).uuid; }
void NativePool::create_index(const std::string& name,std::uint64_t limit,std::uint32_t pages,const std::shared_ptr<void>& lease) {
    std::lock_guard lock(mutex_); can_modify(); authorize_volume(name,lease); const auto& anchor=attached(0);
    anchor.array->create_index(anchor.volume,index_name(name),limit,pages,anchor.lease);
}
bool NativePool::has_index(const std::string& name) const { std::lock_guard lock(mutex_); return attached(0).array->has_index(index_name(name)); }
bool NativePool::index_writable(const std::string& name) const { std::lock_guard lock(mutex_); return !poisoned_ && attached(0).array->index_writable(index_name(name)); }
std::uint64_t NativePool::index_limit(const std::string& name) const { std::lock_guard lock(mutex_); return attached(0).array->index_limit(index_name(name)); }
std::optional<PagedIndex::Value> NativePool::index_get(const std::string& name,std::uint64_t key) const {
    std::lock_guard lock(mutex_); require(!poisoned_,Errc::unavailable,"pool needs reassembly"); return attached(0).array->index_get(index_name(name),key);
}
Bytes NativePool::index_context(const std::string& name) const { std::lock_guard lock(mutex_); return attached(0).array->index_context(index_name(name)); }
void NativePool::set_index_cache_pages(const std::string& name, std::size_t pages) {
    std::lock_guard lock(mutex_);
    attached(0).array->set_index_cache_pages(index_name(name),pages);
}
PagedIndex::Stats NativePool::index_stats(const std::string& name) const { std::lock_guard lock(mutex_); return attached(0).array->index_stats(index_name(name)); }
void NativePool::index_apply(const std::string& name,std::span<const PagedIndex::Change> changes,std::optional<Bytes> context,const std::shared_ptr<void>& lease) {
    std::lock_guard lock(mutex_); can_modify(); authorize_volume(name,lease); const auto& anchor=attached(0);
    anchor.array->index_apply(anchor.volume,index_name(name),changes,std::move(context),anchor.lease);
}
}
