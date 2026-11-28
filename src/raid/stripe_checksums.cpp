#include <tau/shora/raid/stripe_array.hpp>
#include <algorithm>

namespace tau::shora {
std::size_t NativeArray::stripe_count(const ZoneMapping& zone) const {
    return paged_checksums_ ? zone.sealed : zone.checksums.size();
}
std::uint64_t NativeArray::checksum_limit() const {
    auto stripes=checked_mul(geometry_.capacity_blocks,geometry_.block_size)/unit_;
    // Reserve the complete growable logical domain now; reset reuses its keys.
    return checked_mul(std::min(physical_zones_-1,1024U),stripes);
}
bool NativeArray::checksum_ready() const {
    return !paged_checksums_ || (indexes_.contains(checksum_index) &&
           indexes_.at(checksum_index).tree && indexes_.at(checksum_index).tree->writable());
}
void NativeArray::create_checksum_index() {
    auto limit=checksum_limit();
    std::uint64_t nodes=(limit+63)/64,total=nodes; unsigned levels=1;
    while (nodes>1) { nodes=(nodes+63)/64; total=checked_add(total,nodes); ++levels; }
    total=checked_add(total,65ULL*levels);
    require(total<=PagedIndex::max_pages,Errc::no_space,"native checksum arena exceeds index limit");
    Index item; item.offset=tail_region_size();
    item.pages=static_cast<std::uint32_t>(total);
    auto [it,inserted]=indexes_.emplace(checksum_index,std::move(item)); (void)inserted;
    it->second.tree=std::make_unique<PagedIndex>(store_,PagedIndex::Arena{it->second.offset,limit,it->second.pages,64},index_publisher(checksum_index));
    it->second.tree->cache_publications_ = store_.config().layout == Layout::stripe;
}
std::vector<std::uint32_t> NativeArray::stripe_checksums(const ZoneMapping& zone,std::size_t stripe) const {
    require(stripe<stripe_count(zone),Errc::bounds,"native checksum stripe out of bounds");
    if (!paged_checksums_) return zone.checksums[stripe];
    auto per_zone=checked_mul(geometry_.capacity_blocks,geometry_.block_size)/unit_;
    auto value=index(checksum_index).tree->get(checked_add(checked_mul(zone.logical,per_zone),stripe));
    require(value.has_value(),Errc::corrupt,"sealed native stripe lacks protected checksums");
    Decoder d{*value}; std::vector<std::uint32_t> sums;
    for (unsigned i=0;i<store_.config().members;++i) sums.push_back(d.u32());
    while (d.pos<d.bytes.size()) require(d.u8()==0,Errc::corrupt,"nonzero native checksum padding");
    return sums;
}
void NativeArray::persist_checksums(std::uint32_t zone,std::size_t first,
                                   const std::vector<std::vector<std::uint32_t>>& sums, const std::function<void()>& finish) {
    if (!paged_checksums_ || sums.empty()) {
        if (finish) finish();
        return;
    }
    require(first==stripe_count(zones_.at(zone)),Errc::corrupt,"checksum publication would replace committed stripes");
    auto per_zone=checked_mul(geometry_.capacity_blocks,geometry_.block_size)/unit_;
    require(first<=per_zone && sums.size()<=per_zone-first,Errc::bounds,"checksum publication exceeds zone capacity");
    // Intermediate batches keep the old sealed count. Only the final batch can join
    // the block map and zone publication after all sealed stripes are durable.
    for (std::size_t at=0;at<sums.size();) {
        std::vector<PagedIndex::Change> batch;
        auto limit = finish && store_.config().layout == Layout::stripe && sums.size() <= PagedIndex::max_contiguous_changes ?
                     PagedIndex::max_contiguous_changes : PagedIndex::max_changes;
        auto end=std::min(sums.size(),at+limit);
        for (;at<end;++at) {
            require(sums[at].size()==store_.config().members,Errc::invalid,"native checksum width mismatch");
            Encoder e; for (auto sum:sums[at]) e.u32(sum);
            PagedIndex::Value value{};
            require(e.bytes.size() <= value.size(), Errc::bounds, "stripe checksums exceed the index value");
            std::copy(e.bytes.begin(), e.bytes.end(), value.begin());
            batch.push_back({checked_add(checked_mul(zone,per_zone),first+at),value});
        }
        auto& tree = *index(checksum_index).tree;
        if (finish && at == sums.size())
            tree.apply_joined(batch, {}, index_publisher(checksum_index, finish));
        else tree.apply(batch);
    }
}
std::optional<PagedIndex::Stats> NativeArray::checksum_stats() const {
    std::lock_guard lock(mutex_); if (!paged_checksums_) return {};
    return index(checksum_index).tree->stats();
}
}
