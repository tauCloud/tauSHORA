#include <tau/shora/meta/paged_index.hpp>
#include <tau/shora/device/file_device.hpp>
#include <algorithm>
#include <bit>
#include <tuple>

namespace tau::shora {
bool PagedIndex::Ref::operator<(const Ref& b) const {
    return std::tie(slot,generation,checksum)<std::tie(b.slot,b.generation,b.checksum);
}
void PagedIndex::put_ref(Encoder& e,const Ref& r) { e.u32(r.slot); e.u64(r.generation); e.u32(r.checksum); }
PagedIndex::Ref PagedIndex::get_ref(Decoder& d) const {
    Ref r{d.u32(),d.u64(),d.u32()};
    require(r.present() ? (r.slot<pages_ && r.generation && r.generation<=store_.sequence()) : (!r.generation && !r.checksum),
            Errc::corrupt,"invalid index page reference"); return r;
}
void PagedIndex::geometry() {
    require(key_limit_ && pages_ && pages_<=max_pages && cache_limit_ && cache_limit_<=max_cache_pages,
            Errc::bounds,"invalid paged index geometry/cache budget");
    height_=static_cast<std::uint8_t>((std::bit_width(key_limit_-1) ? std::bit_width(key_limit_-1)-1 : 0)/6);
    require(pages_>=2U*(height_+1U) && offset_%page_size==0 && checked_add(offset_,checked_mul(pages_,page_size))<=store_.auxiliary_size(),Errc::no_space,"index needs page arena and COW reserve");
    bitmap_.assign((pages_+63U)/64U,0);
}
Bytes PagedIndex::checkpoint(const Ref& root,std::uint64_t entries,std::span<const std::uint8_t> context) const {
    Encoder e; e.string("tauSHORA-paged-index"); e.u32(2); e.string(store_.incarnation()); e.u64(membership_epoch_); e.string(identity_); e.u64(offset_); e.blob(context);
    e.u64(key_limit_); e.u32(pages_); e.u64(entries); e.u8(height_); put_ref(e,root); return e.bytes;
}
PagedIndex::PagedIndex(Store store,std::uint64_t limit,std::uint32_t pages,std::size_t cache_pages)
    :owned_store_(std::make_unique<Store>(std::move(store))),store_(*owned_store_),key_limit_(limit),pages_(pages),cache_limit_(cache_pages) {
    require(!store_.sequence(),Errc::invalid,"index format needs an empty Store"); format(true);
}
PagedIndex::PagedIndex(Store store,std::size_t cache_pages)
    :owned_store_(std::make_unique<Store>(std::move(store))),store_(*owned_store_),cache_limit_(cache_pages) { recover(store_.payload()); }
PagedIndex::PagedIndex(Store& store,Arena arena,Publisher publisher)
    :store_(store),publisher_(std::move(publisher)),offset_(arena.offset),key_limit_(arena.key_limit),pages_(arena.pages),cache_limit_(arena.cache_pages) {
    require(bool(publisher_),Errc::invalid,"embedded index needs a root publisher"); format(false);
}
PagedIndex::PagedIndex(Store& store,std::uint64_t offset,std::span<const std::uint8_t> root,Publisher publisher,std::size_t cache_pages)
    :store_(store),publisher_(std::move(publisher)),offset_(offset),cache_limit_(cache_pages) {
    require(bool(publisher_),Errc::invalid,"embedded index needs a root publisher"); recover(root);
}
void PagedIndex::publish(const Bytes& root, const Publisher& publisher) {
    auto expected=checked_add(store_.sequence(),1);
    const auto& commit = publisher ? publisher : publisher_;
    if (commit) commit(root); else store_.commit(root);
    require(store_.sequence()==expected,Errc::corrupt,"index publisher must commit exactly once");
}
void PagedIndex::format(bool whole) {
    require(store_.writable(),Errc::read_only,"index format needs healthy writable members");
    membership_epoch_=store_.membership_epoch(); identity_=random_uuid(); geometry();
    // Independent Stores reject unrelated bytes anywhere; embedded callers own
    // a specified disjoint arena and must preserve other native auxiliary data.
    auto begin=whole ? 0 : offset_, end=whole ? store_.auxiliary_size() : offset_+std::uint64_t(pages_)*page_size;
    for (std::uint32_t member=0;member<store_.config().members;++member)
        for (auto at=begin;at<end;) {
            auto count=static_cast<std::size_t>(std::min<std::uint64_t>(1024*1024,end-at));
            auto data=store_.read_auxiliary(member,at,count);
            require(data.size()==count && std::all_of(data.begin(),data.end(),[](auto b) { return !b; }),Errc::invalid,"index format needs zero arena bytes");
            at+=count;
        }
    publish(checkpoint(root_,0,context_));
}
void PagedIndex::recover(std::span<const std::uint8_t> bytes) {
    Decoder d{bytes};
    require(d.string()=="tauSHORA-paged-index" && d.u32()==2,Errc::unsupported,"not a supported paged index");
    require(d.string()==store_.incarnation(),Errc::corrupt,"index incarnation mismatch");
    membership_epoch_=d.u64();
    require(membership_epoch_<=store_.membership_epoch(),Errc::corrupt,"invalid index membership epoch");
    identity_=d.string(); require(!identity_.empty() && identity_.size()<=128 && d.u64()==offset_,Errc::corrupt,"index arena identity/offset mismatch");
    context_=d.blob(max_context);
    key_limit_=d.u64(); pages_=d.u32(); entries_=d.u64(); auto level=d.u8(); geometry(); root_=get_ref(d); d.end();
    require(level==height_ && entries_<=key_limit_ && bool(entries_)==root_.present(),Errc::corrupt,"invalid index root summary");
    auto count=walk(false,bitmap_);
    require(count==entries_,Errc::corrupt,"index entry count mismatch");
    for (auto bits:bitmap_) used_+=std::popcount(bits);
    require(used_<=pages_-(height_+1U),Errc::corrupt,"index lacks committed COW reserve");
}
Bytes PagedIndex::context() const { std::lock_guard lock(mutex_); return context_; }
Bytes PagedIndex::encode(const Node& n,const Ref& r) const {
    Encoder e; e.string("tauSHORA-index-page"); e.u32(2); e.string(store_.incarnation()); e.string(identity_);
    e.u32(r.slot); e.u64(r.generation); e.u8(n.level); e.u64(n.prefix); e.u64(n.mask);
    for (unsigned i=0;i<64;++i) if (n.level) put_ref(e,n.children[i]);
        else e.bytes.insert(e.bytes.end(),n.values[i].begin(),n.values[i].end());
    auto bytes=frame(e.bytes); require(bytes.size()<=page_size,Errc::bounds,"index page overflow"); bytes.resize(page_size); return bytes;
}
PagedIndex::Node PagedIndex::decode(std::span<const std::uint8_t> bytes,const Ref& r,std::uint8_t level,std::uint64_t prefix) const {
    require(bytes.size()==page_size && crc32c(bytes)==r.checksum,Errc::corrupt,"index page checksum mismatch");
    auto payload=unframe(bytes); Decoder d{payload};
    require(d.string()=="tauSHORA-index-page" && d.u32()==2 && d.string()==store_.incarnation() && d.string()==identity_,Errc::corrupt,"index page role/incarnation mismatch");
    require(d.u32()==r.slot && d.u64()==r.generation,Errc::corrupt,"index page address/generation mismatch");
    Node n; n.level=d.u8(); n.prefix=d.u64(); n.mask=d.u64();
    auto shift=6U*(unsigned(level)+1U);
    require(level<=10 && n.level==level && n.prefix==prefix && n.mask &&
            (shift>=64 ? !prefix : prefix<=(UINT64_MAX>>shift)),Errc::corrupt,"index page path mismatch");
    for (unsigned i=0;i<64;++i) {
        bool present=(n.mask>>i)&1;
        if (level) {
            n.children[i]=get_ref(d);
            require(present==n.children[i].present() && n.children[i].generation<=r.generation,
                    Errc::corrupt,"index child mask/generation mismatch");
        }
        else {
            for (auto& b:n.values[i]) b=d.u8();
            if (present) require(((prefix<<6)|i)<key_limit_,Errc::corrupt,"index leaf key exceeds domain");
            else require(std::all_of(n.values[i].begin(),n.values[i].end(),[](auto b) { return !b; }),Errc::corrupt,"nonzero absent index value");
        }
    }
    d.end(); return n;
}
void PagedIndex::set_cache_pages(std::size_t pages) {
    std::lock_guard lock(mutex_);
    require(pages && pages <= max_cache_pages, Errc::bounds, "invalid index cache limit");
    cache_limit_ = pages;
    while (cache_.size() > cache_limit_) {
        cache_index_.erase(cache_.back().ref);
        cache_.pop_back();
    }
}
void PagedIndex::remember(const Ref& ref, const Node& node) const {
    cache_.push_front({ref,node});
    try { cache_index_.emplace(ref,cache_.begin()); }
    catch (...) { cache_.pop_front(); throw; }
    if (cache_.size() > cache_limit_) {
        cache_index_.erase(cache_.back().ref);
        cache_.pop_back();
    }
}
PagedIndex::Node PagedIndex::load(const Ref& r,std::uint8_t level,std::uint64_t prefix,bool strict) const {
    if (!strict) if (auto it=cache_index_.find(r);it!=cache_index_.end()) {
        const auto& n=it->second->node; require(n.level==level && n.prefix==prefix,Errc::corrupt,"cached index path mismatch");
        cache_.splice(cache_.begin(),cache_,it->second); ++hits_; return n;
    }
    std::optional<Node> node;
    const auto members = store_.config().members;
    // All replicas have the same checked page. Distribute cold metadata I/O
    // by logical path, which survives COW slot reuse. Scrub visits every copy.
    const auto first = strict ? 0U : static_cast<unsigned>(prefix % members);
    for (std::uint32_t i = 0; i < members; ++i) {
        const auto member = (first + i) % members;
        try {
            ++reads_; auto bytes=store_.read_auxiliary(member,offset_+std::uint64_t(r.slot)*page_size,page_size);
            auto candidate=decode(bytes,r,level,prefix);
            if (!node) node=std::move(candidate);
            if (!strict) break;
        } catch (const Error&) { if (strict) throw; }
    }
    require(node.has_value(),Errc::unavailable,"no valid HDD copy of index page");
    if (!strict) remember(r, *node);
    return *node;
}
bool PagedIndex::marked(std::uint32_t slot) const { return (bitmap_[slot/64]>>(slot%64))&1; }
void PagedIndex::mark(std::uint32_t slot,bool used) {
    if (used) bitmap_[slot/64]|=1ULL<<(slot%64); else bitmap_[slot/64]&=~(1ULL<<(slot%64));
}
std::uint32_t PagedIndex::allocate(Transaction& tx) {
    require(used_+tx.allocated.size()<pages_,Errc::no_space,"index transaction cannot allocate COW pages");
    auto first=cursor_/64;
    for (std::size_t scanned=0;scanned<bitmap_.size();++scanned) {
        auto word=(first+scanned)%bitmap_.size(); auto available=~bitmap_[word];
        if (word==bitmap_.size()-1 && pages_%64) available&=(1ULL<<(pages_%64))-1;
        if (available) {
            auto slot=static_cast<std::uint32_t>(word*64+std::countr_zero(available));
            tx.allocated.push_back(slot); mark(slot,true); cursor_=slot; return slot;
        }
    }
    throw Error(Errc::corrupt,"index allocation bitmap disagrees with count");
}
PagedIndex::Ref PagedIndex::edit(const Ref& ref,std::uint8_t level,std::uint64_t prefix,std::span<const Change> changes,Transaction& tx) {
    Node n; n.level=level; n.prefix=prefix; if (ref.present()) n=load(ref,level,prefix);
    bool changed=false;
    if (!level) {
        for (const auto& c:changes) {
            auto slot=static_cast<unsigned>(c.key&63); bool present=(n.mask>>slot)&1;
            if (c.value) {
                if (!present || n.values[slot]!=*c.value) { n.values[slot]=*c.value; n.mask|=1ULL<<slot; changed=true; }
                if (!present) ++tx.entries;
            } else if (present) { n.values[slot]={}; n.mask&=~(1ULL<<slot); --tx.entries; changed=true; }
        }
    } else {
        for (std::size_t begin=0;begin<changes.size();) {
            auto slot=static_cast<unsigned>((changes[begin].key>>(level*6))&63); auto end=begin+1;
            while (end<changes.size() && ((changes[end].key>>(level*6))&63)==slot) ++end;
            auto next=edit(n.children[slot],level-1,(prefix<<6)|slot,changes.subspan(begin,end-begin),tx);
            if (next!=n.children[slot]) { n.children[slot]=next; changed=true;
                if (next.present()) n.mask|=1ULL<<slot; else n.mask&=~(1ULL<<slot); }
            begin=end;
        }
    }
    if (!changed) return ref;
    if (ref.present()) tx.retired.push_back(ref);
    if (!n.mask) return {};
    Ref next{allocate(tx),checked_add(store_.sequence(),1),0}; auto bytes=encode(n,next); next.checksum=crc32c(bytes);
    auto cache_node = cache_publications_ ? std::make_unique<Node>(std::move(n)) : nullptr;
    tx.pages.push_back({next,std::move(bytes),std::move(cache_node)}); return next;
}
std::optional<PagedIndex::Value> PagedIndex::get(std::uint64_t key) const {
    std::lock_guard lock(mutex_);
    require(!poisoned_,Errc::unavailable,"index needs reassembly after interrupted publication");
    require(key<key_limit_,Errc::bounds,"index key out of range");
    auto ref=root_; std::uint64_t prefix=0;
    for (int level=height_;ref.present();--level) {
        auto n=load(ref,static_cast<std::uint8_t>(level),prefix); auto slot=static_cast<unsigned>((key>>(level*6))&63);
        if (!(n.mask&(1ULL<<slot))) return {};
        if (!level) return n.values[slot];
        ref=n.children[slot]; prefix=(prefix<<6)|slot;
    }
    return {};
}
void PagedIndex::apply(std::span<const Change> input, std::optional<Bytes> context) {
    apply_joined(input, std::move(context), {});
}
void PagedIndex::apply_joined(std::span<const Change> input, std::optional<Bytes> context,
                              const Publisher& publisher, std::optional<Store::AuxiliaryPage> tail) {
    std::lock_guard lock(mutex_);
    require(!poisoned_ && store_.writable() && membership_epoch_==store_.membership_epoch(),Errc::read_only,"index needs healthy HDD assembly");
    // A contiguous checksum run covers at most 17 leaf pages, even when
    // misaligned. Preserve the smaller budget for arbitrary or public edits.
    const bool contiguous = input.size() > max_changes && publisher && input.size() <= max_contiguous_changes &&
        std::adjacent_find(input.begin(), input.end(), [](const Change& a, const Change& b) {
            return a.key == UINT64_MAX || a.key + 1 != b.key;
        }) == input.end();
    require((!input.empty() || context.has_value()) && (input.size() <= max_changes || contiguous), Errc::bounds,
            "index transaction exceeds mutation budget");
    auto next_context=context ? std::move(*context) : context_;
    require(next_context.size()<=max_context,Errc::bounds,"index context exceeds budget");
    std::vector<Change> changes(input.begin(),input.end());
    std::sort(changes.begin(),changes.end(),[](const auto& a,const auto& b) { return a.key<b.key; });
    for (std::size_t i=0;i<changes.size();++i) require(changes[i].key<key_limit_ && (!i || changes[i-1].key!=changes[i].key),Errc::invalid,"invalid or duplicate index key");
    Transaction tx{entries_,{},{},{}}; Ref next;
    // Plan before any write. Even ENOSPC halfway through this recursion leaves
    // both authoritative pages and the root untouched and the writer usable.
    try {
        next=changes.empty() ? root_ : edit(root_,height_,0,changes,tx);
        require(used_+tx.pages.size()-tx.retired.size()<=pages_-(height_+1U),Errc::no_space,"index update would consume COW reserve");
    } catch (...) { for (auto slot:tx.allocated) mark(slot,false); throw; }
    if (!publisher && next==root_ && next_context==context_) return;
    try {
        std::vector<Store::AuxiliaryPage> pages;
        pages.reserve(tx.pages.size() + tail.has_value());
        if (tail) pages.push_back(*tail);
        for (const auto& page : tx.pages)
            pages.push_back({offset_ + std::uint64_t(page.ref.slot) * page_size, page.bytes});
        auto commit = [&] { publish(checkpoint(next,tx.entries,next_context), publisher); };
        if (publisher) store_.publish_with_pages(pages, commit);
        else {
            store_.write_verified_pages(pages);
            commit();
        }
        writes_ += tx.pages.size();
        root_=next; context_=std::move(next_context); entries_=tx.entries; used_=static_cast<std::uint32_t>(used_+tx.pages.size()-tx.retired.size());
        for (const auto& old:tx.retired) {
            mark(old.slot,false);
            if (auto it=cache_index_.find(old);it!=cache_index_.end()) { cache_.erase(it->second); cache_index_.erase(it); }
        }
        // Only certified COW pages can enter the read cache. Reassembly still
        // starts from media, and strict scrubs always visit every HDD replica.
        for (const auto& page : tx.pages) if (page.cache_node) {
            try { remember(page.ref, *page.cache_node); }
            catch (const std::bad_alloc&) { break; }
        }
    } catch (...) { poisoned_=true; throw; }
}
std::uint64_t PagedIndex::visit_page(std::vector<PageVisit>& pending, bool strict, std::vector<std::uint64_t>& seen) const {
    const auto [ref, level, prefix] = pending.back();
    auto mask = 1ULL << (ref.slot % 64);
    auto& word = seen[ref.slot / 64];
    require(!(word & mask), Errc::corrupt, "index page is referenced more than once");
    auto node = load(ref, level, prefix, strict);
    pending.pop_back();
    word |= mask;
    if (!level) return std::popcount(node.mask);
    for (unsigned i = 64; i-- > 0;) {
        if ((node.mask >> i) & 1)
            pending.push_back({node.children[i], static_cast<std::uint8_t>(level - 1), (prefix << 6) | i});
    }
    return 0;
}
std::uint64_t PagedIndex::walk(bool strict, std::vector<std::uint64_t>& seen) const {
    std::vector<PageVisit> pending;
    if (root_.present()) pending.push_back({root_, height_, 0});
    std::uint64_t count = 0;
    while (!pending.empty()) count = checked_add(count, visit_page(pending, strict, seen));
    return count;
}
bool PagedIndex::scrub_pages(ScrubCursor& cursor, std::size_t max_pages_per_step) const {
    std::lock_guard lock(mutex_);
    require(max_pages_per_step > 0, Errc::invalid, "empty index scrub budget");
    require(!poisoned_ && membership_epoch_ == store_.membership_epoch(), Errc::unavailable, "index needs recovery before scrub");
    if (cursor.owner != this || cursor.root != root_) {
        cursor = {};
        cursor.owner = this;
        cursor.root = root_;
        cursor.seen.resize(bitmap_.size());
        if (root_.present()) cursor.pending.push_back({root_, height_, 0});
    }
    for (std::size_t i = 0; i < max_pages_per_step && !cursor.pending.empty(); ++i)
        cursor.entries = checked_add(cursor.entries, visit_page(cursor.pending, true, cursor.seen));
    if (!cursor.pending.empty()) return false;
    require(cursor.entries == entries_ && cursor.seen == bitmap_, Errc::corrupt, "index allocation/root summary mismatch");
    cursor = {};
    return true;
}
void PagedIndex::scrub() const {
    std::lock_guard lock(mutex_);
    require(!poisoned_,Errc::unavailable,"index needs reassembly after interrupted publication");
    require(membership_epoch_==store_.membership_epoch(),Errc::unavailable,"index pages need qualified member reconstruction");
    store_.scrub(); std::vector<std::uint64_t> seen(bitmap_.size());
    require(walk(true,seen)==entries_ && seen==bitmap_,Errc::corrupt,"index allocation/root summary mismatch");
}
bool PagedIndex::membership_ready() const { std::lock_guard lock(mutex_); return membership_epoch_==store_.membership_epoch(); }
bool PagedIndex::repair_membership_step() {
    std::lock_guard lock(mutex_);
    require(!poisoned_ && store_.writable(),Errc::read_only,"index reconstruction needs healthy enrolled members");
    if (membership_epoch_==store_.membership_epoch()) return true;
    require(membership_epoch_<store_.membership_epoch(),Errc::corrupt,"index membership moved backwards");
    try {
        if (!repair_) { repair_.emplace(); if (root_.present()) repair_->push_back({root_,height_,0}); }
        if (!repair_->empty()) {
            auto work=repair_->back(); std::optional<Bytes> bytes; std::optional<Node> node;
            auto at=offset_+std::uint64_t(work.ref.slot)*page_size;
            for (std::uint32_t m=0;m<store_.config().members && !bytes;++m) {
                try { auto candidate=store_.read_auxiliary(m,at,page_size); node=decode(candidate,work.ref,work.level,work.prefix); bytes=std::move(candidate); }
                catch (const Error&) {}
            }
            require(bytes.has_value(),Errc::unavailable,"no surviving source for index reconstruction");
            for (std::uint32_t m=0;m<store_.config().members;++m) {
                bool valid=false; try { valid=store_.read_auxiliary(m,at,page_size)==*bytes; } catch (const Error&) {}
                if (!valid) store_.write_auxiliary_member(m,at,*bytes);
                require(store_.read_auxiliary(m,at,page_size)==*bytes,Errc::io,"rebuilt index page failed verification");
            }
            repair_->pop_back();
            if (work.level) for (unsigned i=0;i<64;++i) if ((node->mask>>i)&1)
                repair_->push_back({node->children[i],static_cast<std::uint8_t>(work.level-1),(work.prefix<<6)|i});
            // Separate page verification from the root publication quantum.
            return false;
        }
        auto previous=membership_epoch_; membership_epoch_=store_.membership_epoch();
        try { publish(checkpoint(root_,entries_,context_)); }
        catch (...) { membership_epoch_=previous; throw; }
        repair_.reset(); return true;
    } catch (...) { poisoned_=true; throw; }
}
bool PagedIndex::writable() const { std::lock_guard lock(mutex_); return !poisoned_ && store_.writable() && membership_epoch_==store_.membership_epoch(); }
PagedIndex::Stats PagedIndex::stats() const {
    std::lock_guard lock(mutex_); return {entries_,reads_,writes_,hits_,cache_.size(),bitmap_.size()*sizeof(std::uint64_t),used_,pages_,height_};
}
}
