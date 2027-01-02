#include <tau/shora/device/file_device.hpp>
#include <tau/shora/meta/journal_format.hpp>
#include <tau/shora/meta/paged_index.hpp>

#include <algorithm>
#include <bit>
#include <cstring>
#include <numeric>
#include <tuple>

namespace tau::shora
{
static_assert(paged_index::max_deferred_changes == journal_format::max_index_changes);

bool paged_index::page_ref::operator<(const page_ref& b) const
{
    return std::tie(slot, generation, checksum) < std::tie(b.slot, b.generation, b.checksum);
}

void paged_index::put_ref(encoder& e, const page_ref& r)
{
    e.u32(r.slot);
    e.u64(r.generation);
    e.u32(r.checksum);
}

paged_index::page_ref paged_index::get_ref(decoder& d) const
{
    page_ref r{d.u32(), d.u64(), d.u32()};
    require(
        r.present() ? (r.slot < pages_ && r.generation && r.generation <= store_.sequence())
                    : (!r.generation && !r.checksum),
        errc::corrupt,
        "invalid index page reference"
    );
    return r;
}

static std::uint8_t radix_height(std::uint64_t limit)
{
    return static_cast<std::uint8_t>((std::bit_width(limit - 1) ? std::bit_width(limit - 1) - 1 : 0) / 6);
}

paged_index::paged_index(checkpoint_store& store, const paged_index& source)
    : store_(store)
    , offset_(source.offset_)
    , identity_(source.identity_)
    , key_limit_(source.key_limit_)
    , pages_(source.pages_)
    , used_(source.used_)
    , height_(source.height_)
    , root_(source.root_)
    , cache_limit_(source.cache_limit_)
    , overlay_(source.overlay_)
    , overlay_pages_(source.overlay_pages_)
{
    require(!source.pending_ && !source.poisoned_, errc::io, "unstable index read root");
    if (source.prefer_runs_)
    {
        {
            const std::scoped_lock lock(source.mutex_);
            snapshot_.assign(source.cache_.begin(), source.cache_.end());
        }
        std::ranges::sort(snapshot_, {}, [](const auto& item) { return item.ref.slot; });
    }
}

void paged_index::geometry()
{
    require(
        key_limit_ && pages_ && pages_ <= max_pages && cache_limit_ && cache_limit_ <= cache_ceiling(),
        errc::bounds,
        "invalid paged index geometry/cache budget"
    );
    height_ = radix_height(key_limit_);
    require(
        pages_ >= 2U * (height_ + 1U) && offset_ % page_size == 0
            && checked_add(offset_, checked_mul(pages_, page_size)) <= store_.auxiliary_size(),
        errc::no_space,
        "index needs page arena and COW reserve"
    );
    bitmap_.assign((pages_ + 63U) / 64U, 0);
}

// Exclusive array admission holds the overlay stable. Include all pages
// that the next checkpoint will allocate and retire before adding ancestors.
void paged_index::check_growth(std::uint64_t limit, std::uint32_t pages) const
{
    require(
        publication_ == index_publication::deferred && !pending_ && !repair_ && !poisoned_,
        errc::resource,
        "index is not ready for growth"
    );
    require(pages > pages_ && pages <= max_pages && limit > key_limit_, errc::bounds, "invalid index growth");
    const auto height = radix_height(limit);
    const auto added = live_entries_ ? height - height_ : 0U;
    const auto occupied = used_ + overlay_pages_ - overlay_bases_;
    require(
        overlay_pages_ <= pages_ - used_ && occupied + added <= pages_ && occupied + added + height + 1 <= pages
            && pages >= 2U * (height + 1U),
        errc::no_space,
        "index growth would consume COW reserve"
    );
}

// Called under the owning array's exclusive section after a clean capture.
// Only new radix ancestors are needed. Allocate them from the OLD arena so
// an interrupted expansion leaves the proposed extension zero and retryable.
void paged_index::grow_arena(std::uint64_t limit, std::uint32_t pages)
{
    require(
        publication_ == index_publication::deferred && overlay_.empty() && !pending_ && !repair_
            && live_context_ == context_ && pages > pages_ && limit > key_limit_,
        errc::invalid,
        "index growth requires a clean embedded index"
    );
    check_growth(limit, pages);
    const auto height = radix_height(limit);
    const auto added = root_.present() ? height - height_ : 0U;
    const auto old_height = height_;
    const auto old_pages = pages_;
    const auto old_limit = key_limit_;
    index_transaction tx{entries_, {}, {}, {}};
    auto root = root_;
    try
    {
        for (unsigned i = 1; i <= added; ++i)
        {
            index_node parent{};
            parent.level = static_cast<std::uint8_t>(height_ + i);
            parent.mask = 1;
            parent.children[0] = root;
            root = {allocate(tx), checked_add(store_.sequence(), 1), 0};
            auto bytes = encode(parent, root);
            root.checksum = crc32c(bytes);
            tx.pages.push_back({root, std::move(bytes), {}});
        }
        std::vector<checkpoint_store::auxiliary_page> writes;
        writes.reserve(tx.pages.size());
        for (const auto& page : tx.pages)
        {
            writes.push_back({offset_ + std::uint64_t{page.ref.slot} * page_size, page.bytes});
        }
        bitmap_.resize((pages + 63U) / 64U);
        pages_ = pages;
        key_limit_ = limit;
        height_ = height;
        store_.write_verified_pages(writes);
        publish(checkpoint(root, entries_, context_));
    }
    catch (...)
    {
        pages_ = old_pages;
        key_limit_ = old_limit;
        height_ = old_height;
        bitmap_.resize((pages_ + 63U) / 64U);
        for (auto slot : tx.allocated)
        {
            mark(slot, false);
        }
        throw;
    }
    root_ = root;
    used_ += added;
    writes_ += added;
    dirty_limit_ = std::min(default_dirty_page_limit, pages_);
}

byte_buffer paged_index::checkpoint(
    const page_ref& root,
    std::uint64_t entries,
    std::span<const std::uint8_t> context
) const
{
    encoder e;
    e.string("tauSHORA-paged-index");
    e.u32(2);
    e.string(store_.incarnation());
    e.u64(membership_epoch_);
    e.string(identity_);
    e.u64(offset_);
    e.blob(context);
    e.u64(key_limit_);
    e.u32(pages_);
    e.u64(entries);
    e.u8(height_);
    put_ref(e, root);
    return e.bytes;
}

paged_index::paged_index(checkpoint_store store, std::uint64_t limit, std::uint32_t pages, std::size_t cache_pages)
    : owned_store_(std::make_unique<checkpoint_store>(std::move(store)))
    , store_(*owned_store_)
    , key_limit_(limit)
    , pages_(pages)
    , cache_limit_(cache_pages)
{
    require(!store_.sequence(), errc::invalid, "index format needs an empty Store");
    format(true);
}

paged_index::paged_index(checkpoint_store store, std::size_t cache_pages)
    : owned_store_(std::make_unique<checkpoint_store>(std::move(store)))
    , store_(*owned_store_)
    , cache_limit_(cache_pages)
{
    recover(store_.payload());
}

paged_index::paged_index(checkpoint_store& store, page_arena arena, root_publisher publisher)
    : store_(store)
    , publisher_(std::move(publisher))
    , offset_(arena.offset)
    , key_limit_(arena.key_limit)
    , pages_(arena.pages)
    , cache_limit_(arena.cache_pages)
{
    require(static_cast<bool>(publisher_), errc::invalid, "embedded index needs a root publisher");
    format(false);
}

paged_index::paged_index(
    checkpoint_store& store,
    std::uint64_t offset,
    std::span<const std::uint8_t> root,
    root_publisher publisher,
    std::size_t cache_pages
)
    : store_(store)
    , publisher_(std::move(publisher))
    , offset_(offset)
    , cache_limit_(cache_pages)
{
    require(static_cast<bool>(publisher_), errc::invalid, "embedded index needs a root publisher");
    recover(root);
}

void paged_index::publish(const byte_buffer& root)
{
    auto expected = checked_add(store_.sequence(), 1);
    if (publisher_)
    {
        publisher_(root);
    }
    else
    {
        store_.commit(root);
    }
    require(store_.sequence() == expected, errc::corrupt, "index publisher must commit exactly once");
}

void paged_index::format(bool whole)
{
    require(store_.writable(), errc::read_only, "index format needs healthy writable members");
    membership_epoch_ = store_.membership_epoch();
    identity_ = random_uuid();
    geometry();
    // Independent Stores reject unrelated bytes anywhere; embedded callers own
    // a specified disjoint arena and must preserve other native auxiliary data.
    auto begin = whole ? 0 : offset_;
    auto end = whole ? store_.auxiliary_size() : offset_ + static_cast<std::uint64_t>(pages_) * page_size;
    store_.require_zero_auxiliary(begin, end - begin, "index format needs zero arena bytes");
    publish(checkpoint(root_, 0, context_));
}

void paged_index::recover(std::span<const std::uint8_t> bytes)
{
    decoder d{bytes};
    require(d.string() == "tauSHORA-paged-index" && d.u32() == 2, errc::unsupported, "not a supported paged index");
    require(d.string() == store_.incarnation(), errc::corrupt, "index incarnation mismatch");
    membership_epoch_ = d.u64();
    require(membership_epoch_ <= store_.membership_epoch(), errc::corrupt, "invalid index membership epoch");
    identity_ = d.string();
    require(
        !identity_.empty() && identity_.size() <= 128 && d.u64() == offset_,
        errc::corrupt,
        "index arena identity/offset mismatch"
    );
    context_ = d.blob(max_context);
    key_limit_ = d.u64();
    pages_ = d.u32();
    entries_ = d.u64();
    auto level = d.u8();
    geometry();
    root_ = get_ref(d);
    d.end();
    require(
        level == height_ && entries_ <= key_limit_ && static_cast<bool>(entries_) == root_.present(),
        errc::corrupt,
        "invalid index root summary"
    );
    auto count = walk(false, bitmap_);
    require(count == entries_, errc::corrupt, "index entry count mismatch");
    for (auto bits : bitmap_)
    {
        used_ += std::popcount(bits);
    }
    require(used_ <= pages_ - (height_ + 1U), errc::corrupt, "index lacks committed COW reserve");
}

byte_buffer paged_index::context() const
{
    std::scoped_lock lock(mutex_);
    return publication_ == index_publication::deferred ? live_context_ : context_;
}

byte_buffer paged_index::encode(const index_node& n, const page_ref& r) const
{
    encoder e;
    e.bytes.reserve(page_size);
    e.string("tauSHORA-index-page");
    e.u32(2);
    e.string(store_.incarnation());
    e.string(identity_);
    e.u32(r.slot);
    e.u64(r.generation);
    e.u8(n.level);
    e.u64(n.prefix);
    e.u64(n.mask);
    if (n.level)
    {
        for (const auto& child : n.children)
        {
            put_ref(e, child);
        }
    }
    else
    {
        // Leaf records are opaque byte arrays. Keep the slot order and
        // encode the complete fixed-size payload, including empty slots.
        const auto pos = e.bytes.size();
        static_assert(sizeof(n.values) == std::size_t{64} * 32);
        e.bytes.resize(pos + sizeof(n.values));
        std::memcpy(e.bytes.data() + pos, n.values.data(), sizeof(n.values));
    }
    auto bytes = frame(e.bytes);
    require(bytes.size() <= page_size, errc::bounds, "index page overflow");
    bytes.resize(page_size);
    return bytes;
}

paged_index::index_node paged_index::decode(
    std::span<const std::uint8_t> bytes,
    const page_ref& r,
    std::uint8_t level,
    std::uint64_t prefix
) const
{
    require(bytes.size() == page_size && crc32c(bytes) == r.checksum, errc::corrupt, "index page checksum mismatch");
    auto payload = unframe(bytes);
    decoder d{payload};
    require(
        d.string() == "tauSHORA-index-page" && d.u32() == 2 && d.string() == store_.incarnation()
            && d.string() == identity_,
        errc::corrupt,
        "index page role/incarnation mismatch"
    );
    require(d.u32() == r.slot && d.u64() == r.generation, errc::corrupt, "index page address/generation mismatch");
    index_node n;
    n.level = d.u8();
    n.prefix = d.u64();
    n.mask = d.u64();
    auto shift = 6U * (static_cast<unsigned>(level) + 1U);
    require(
        level <= 10 && n.level == level && n.prefix == prefix && n.mask
            && (shift >= 64 ? !prefix : prefix <= (UINT64_MAX >> shift)),
        errc::corrupt,
        "index page path mismatch"
    );
    for (unsigned i = 0; i < 64; ++i)
    {
        bool present = (n.mask >> i) & 1;
        if (level)
        {
            n.children[i] = get_ref(d);
            require(
                present == n.children[i].present() && n.children[i].generation <= r.generation,
                errc::corrupt,
                "index child mask/generation mismatch"
            );
        }
        else
        {
            for (auto& b : n.values[i])
            {
                b = d.u8();
            }
            if (present)
            {
                require(((prefix << 6) | i) < key_limit_, errc::corrupt, "index leaf key exceeds domain");
            }
            else
            {
                require(
                    std::all_of(n.values[i].begin(), n.values[i].end(), [](auto b) { return !b; }),
                    errc::corrupt,
                    "nonzero absent index value"
                );
            }
        }
    }
    d.end();
    return n;
}

void paged_index::set_cache_pages(std::size_t pages)
{
    std::scoped_lock lock(mutex_);
    require(pages && pages <= cache_ceiling(), errc::bounds, "invalid index cache limit");
    cache_limit_ = pages;
    while (cache_.size() > cache_limit_)
    {
        cache_index_.erase(cache_.back().ref);
        cache_.pop_back();
    }
}

void paged_index::remember(const page_ref& ref, const index_node& node) const
{
    // Allocate the page separately from the control block. A walk's
    // weak references must not keep evicted page storage alive.
    cache_.push_front({ref, std::make_unique<const index_node>(node)});
    try
    {
        cache_index_.emplace(ref, cache_.begin());
    }
    catch (...)
    {
        cache_.pop_front();
        throw;
    }
    if (cache_.size() > cache_limit_)
    {
        cache_index_.erase(cache_.back().ref);
        cache_.pop_back();
    }
}

paged_index::index_node paged_index::load(
    const page_ref& r,
    std::uint8_t level,
    std::uint64_t prefix,
    bool strict
) const
{
    // Scrub always rereads every physical copy, even for a warm tree.
    return strict ? read_node(r, level, prefix, true) : *cached(r, level, prefix);
}

void paged_index::page_read::fetch()
{
    // Any waiter can issue the read. A dropped hint never strands others.
    std::call_once(
        once,
        [&]
        {
            for (std::size_t i = 0; i < devices.size(); ++i)
            {
                const auto& device = devices[(visit.prefix + i) % devices.size()];
                if (!device)
                {
                    continue;
                }
                auto candidate = try_or_none([&] { return device->read_range(offset, page_size); });
                if (candidate && candidate->size() == page_size && crc32c(*candidate) == visit.ref.checksum)
                {
                    bytes = std::move(*candidate);
                    return;
                }
            }
        }
    );
}

// Keep unresolved probes across passes. A small LRU can evict even the
// parent of a miss, so retain the raw replies until this group finishes.
bool paged_index::page_probe::batch::walk(std::size_t count, const std::atomic<bool>& cancelled, const pass& visit)
{
    constexpr auto probes = 8 * limit;
    missing.reserve(probes);
    std::vector<std::size_t> todo(count);
    std::vector<std::size_t> retry;
    retry.reserve(probes);
    bool isolated = false;
    std::iota(todo.begin(), todo.end(), 0);
    auto width = probes;
    while (!todo.empty())
    {
        const auto n = std::min(width, todo.size());
        retry.clear();
        missing.clear();
        if (cancelled || !visit(std::span(todo).last(n), retry) || cancelled)
        {
            return false;
        }
        todo.resize(todo.size() - n);
        todo.insert(todo.end(), retry.begin(), retry.end());
        if (retry.empty())
        {
            fetched.clear();
            width = probes;
            isolated = false;
            continue;
        }
        std::ranges::sort(missing, {}, [](const auto& p) { return p.ref.slot; });
        const auto same = [](const auto& a, const auto& b) { return a.ref.slot == b.ref.slot; };
        missing.erase(std::unique(missing.begin(), missing.end(), same), missing.end());
        if (fetched.size() + missing.size() > limit)
        {
            if (isolated)
            {
                return false;
            }
            ++splits;
            width = std::max<std::size_t>(1, retry.size() / 2);
            isolated = width == 1;
            fetched.clear();
            continue;
        }
        width = retry.size();
        fetch(cancelled);
    }
    return true;
}

void paged_index::page_probe::batch::fetch(const std::atomic<bool>& cancelled)
{
    std::vector<std::uint32_t> slots;
    slots.reserve(missing.size());
    for (const auto& page : missing)
    {
        slots.push_back(page.ref.slot);
    }
    pages += slots.size();
    checkpoint_store::read_page_runs(
        engine,
        devices,
        base,
        slots,
        [&](std::size_t i, std::uint32_t, std::span<const std::uint8_t> bytes)
        {
            const auto& ref = missing[i].ref;
            if (!bytes.empty() && crc32c(bytes) == ref.checksum)
            {
                fetched[ref].assign(bytes.begin(), bytes.end());
            }
        },
        1_MiB / page_size, // Crossing any gap within one run costs less than a seek.
        {},
        &cancelled
    );
    for (const auto& page : missing)
    {
        if (!cancelled && !fetched.contains(page.ref))
        {
            page_read retry{
                page,
                checkpoint_store::media_size + base + std::uint64_t{page.ref.slot} * page_size,
                devices
            };
            retry.fetch();
            fetched.emplace(page.ref, std::move(retry.bytes));
        }
    }
}

const std::shared_ptr<const paged_index::index_node>& paged_index::cached(
    const page_ref& r,
    std::uint8_t level,
    std::uint64_t prefix,
    page_probe* probe
) const
{
    if (auto it = cache_index_.find(r); it != cache_index_.end())
    {
        const auto& n = it->second->node;
        require(n->level == level && n->prefix == prefix, errc::corrupt, "cached index path mismatch");
        cache_.splice(cache_.begin(), cache_, it->second);
        ++hits_;
        return n;
    }
    if (!snapshot_.empty())
    {
        const auto it = std::ranges::lower_bound(snapshot_, r.slot, {}, [](const auto& item) { return item.ref.slot; });
        if (it != snapshot_.end() && it->ref == r)
        {
            require(it->node->level == level && it->node->prefix == prefix, errc::corrupt, "invalid snapshot path");
            ++hits_;
            return it->node;
        }
    }
    if (probe && probe->group)
    {
        auto& group = *probe->group;
        if (group.devices.empty())
        {
            group.devices = store_.current_devices();
        }
        const auto it = group.fetched.find(r);
        if (it == group.fetched.end() || group.base != offset_)
        {
            group.base = offset_;
            group.missing.push_back({r, level, prefix});
            throw page_probe::miss{};
        }
        ++reads_;
        remember(r, decode(it->second, r, level, prefix));
    }
    else if (probe)
    {
        const auto offset = checkpoint_store::media_size + offset_ + std::uint64_t{r.slot} * page_size;
        const auto matches = [&](const std::shared_ptr<page_read>& p)
        {
            return p && p->offset == offset && p->visit.ref == r && p->visit.level == level
                   && p->visit.prefix == prefix;
        };
        if (!matches(probe->pending))
        {
            auto& entry = probe->loading[offset / page_size % probe->loading.size()];
            auto next = entry.lock();
            if (!matches(next))
            {
                next = std::make_shared<page_read>(page_visit{r, level, prefix}, offset, store_.current_devices());
                entry = next;
                ++reads_;
            }
            probe->pending = std::move(next);
            throw page_probe::miss{};
        }
        // A later checkpoint may have reused this slot. Decode against
        // the current incarnation, role, generation, CRC and radix path.
        remember(r, decode(probe->pending->bytes, r, level, prefix));
    }
    else
    {
        remember(r, read_node(r, level, prefix, false));
    }
    return cache_.front().node; // The minimum cache size is one page.
}

paged_index::index_node paged_index::read_node(
    const page_ref& r,
    std::uint8_t level,
    std::uint64_t prefix,
    bool strict,
    scrub_report* report,
    checkpoint_store::replicas copies
) const
{
    std::optional<index_node> node;
    byte_buffer verified;
    std::vector<std::uint32_t> bad;
    bool conflict = false;
    const auto offset = offset_ + static_cast<std::uint64_t>(r.slot) * page_size;
    const auto members = store_.config().members;
    // All replicas have the same checked page. Distribute cold metadata I/O
    // by logical path, which survives COW slot reuse. Scrub visits every copy.
    const auto first = strict ? 0U : static_cast<unsigned>(prefix % members);
    for (std::uint32_t i = 0; i < members; ++i)
    {
        const auto member = (first + i) % members;
        try
        {
            ++reads_;
            byte_buffer raw;
            if (copies.empty())
            {
                raw = store_.read_auxiliary(member, offset, page_size);
            }
            const auto bytes = copies.empty() ? std::span<const std::uint8_t>(raw) : value_or_throw(copies[member]);
            auto candidate = decode(bytes, r, level, prefix);
            if (!node)
            {
                node = candidate;
                if (strict)
                {
                    verified.assign(bytes.begin(), bytes.end());
                }
            }
            else if (!std::ranges::equal(verified, bytes))
            {
                conflict = true;
            }
            if (!strict)
            {
                break;
            }
        }
        catch (const error&)
        {
            if (report)
            {
                bad.push_back(member);
            }
            else if (strict)
            {
                throw;
            }
        }
    }
    if (report)
    {
        for (auto member : bad)
        {
            report->add({damage_kind::index_page, member, node && !conflict, offset});
        }
        if (conflict)
        {
            report->add({damage_kind::index_page, UINT32_MAX, false, offset});
        }
        if (!node || conflict)
        {
            // No trustworthy child links. Keep the siblings on the stack.
            report->complete &= level == 0;
            return {};
        }
    }
    require(!conflict, errc::corrupt, "conflicting index replicas");
    return require_value(node, errc::unavailable, "no valid HDD copy of index page");
}

bool paged_index::marked(std::uint32_t slot) const
{
    return (bitmap_[slot / 64] >> (slot % 64)) & 1;
}

void paged_index::mark(std::uint32_t slot, bool used)
{
    if (used)
    {
        bitmap_[slot / 64] |= 1ULL << (slot % 64);
    }
    else
    {
        bitmap_[slot / 64] &= ~(1ULL << (slot % 64));
    }
}

std::uint64_t paged_index::free_word(const std::vector<std::uint64_t>& bits, std::size_t word) const
{
    auto available = ~bits[word];
    if (word + 1 == bits.size() && pages_ % 64)
    {
        available &= (1ULL << (pages_ % 64)) - 1;
    }
    return available;
}

// The first clear bit of `bits` at or after the allocation cursor's word, wrapping; UINT32_MAX if none.
std::uint32_t paged_index::next_free(const std::vector<std::uint64_t>& bits) const
{
    auto first = cursor_ / 64;
    for (std::size_t scanned = 0; scanned < bits.size(); ++scanned)
    {
        auto word = (first + scanned) % bits.size();
        auto available = free_word(bits, word);
        if (available)
        {
            return static_cast<std::uint32_t>(word * 64 + std::countr_zero(available));
        }
    }
    return UINT32_MAX;
}

std::uint32_t paged_index::allocate(index_transaction& tx)
{
    require(used_ + tx.allocated.size() < pages_, errc::no_space, "index transaction cannot allocate COW pages");
    auto slot = next_free(bitmap_);
    require(slot != UINT32_MAX, errc::corrupt, "index allocation bitmap disagrees with count");
    tx.allocated.push_back(slot);
    mark(slot, true);
    cursor_ = slot;
    return slot;
}

paged_index::page_ref paged_index::edit(
    const page_ref& ref,
    std::uint8_t level,
    std::uint64_t prefix,
    std::span<const index_change> changes,
    index_transaction& tx
)
{
    index_node n;
    n.level = level;
    n.prefix = prefix;
    if (ref.present())
    {
        n = load(ref, level, prefix);
    }
    bool changed = false;
    if (!level)
    {
        for (const auto& c : changes)
        {
            auto slot = static_cast<unsigned>(c.key & 63);
            bool present = (n.mask >> slot) & 1;
            if (c.value)
            {
                if (!present || n.values[slot] != *c.value)
                {
                    n.values[slot] = *c.value;
                    n.mask |= 1ULL << slot;
                    changed = true;
                }
                if (!present)
                {
                    ++tx.entries;
                }
            }
            else if (present)
            {
                n.values[slot] = {};
                n.mask &= ~(1ULL << slot);
                --tx.entries;
                changed = true;
            }
        }
    }
    else
    {
        for (std::size_t begin = 0; begin < changes.size();)
        {
            auto slot = static_cast<unsigned>((changes[begin].key >> (level * 6)) & 63);
            auto end = begin + 1;
            while (end < changes.size() && ((changes[end].key >> (level * 6)) & 63) == slot)
            {
                ++end;
            }
            auto next =
                edit(n.children[slot], level - 1, (prefix << 6) | slot, changes.subspan(begin, end - begin), tx);
            if (next != n.children[slot])
            {
                n.children[slot] = next;
                changed = true;
                if (next.present())
                {
                    n.mask |= 1ULL << slot;
                }
                else
                {
                    n.mask &= ~(1ULL << slot);
                }
            }
            begin = end;
        }
    }
    if (!changed)
    {
        return ref;
    }
    if (ref.present())
    {
        tx.retired.push_back(ref);
    }
    if (!n.mask)
    {
        return {};
    }
    page_ref next{allocate(tx), checked_add(store_.sequence(), 1), 0};
    auto bytes = encode(n, next);
    next.checksum = crc32c(bytes);
    auto cache_node = cache_publications_ ? std::make_unique<index_node>(n) : nullptr;
    tx.pages.push_back({next, std::move(bytes), std::move(cache_node)});
    return next;
}

std::optional<paged_index::index_payload> paged_index::get(std::uint64_t key) const
{
    return lookup(key, nullptr);
}

std::optional<paged_index::index_pair> paged_index::get_pair(std::uint64_t first) const
{
    return read_pair(first, nullptr);
}

std::optional<paged_index::index_pair> paged_index::read_pair(std::uint64_t first, pair_scan* scan) const
{
    index_payload second{};
    auto value = lookup(first, &second, scan, scan ? scan->probe : nullptr);
    if (!value)
    {
        return {};
    }
    return index_pair{*value, second};
}

paged_index::pair_scan::shortcut* paged_index::scan_slot(pair_scan& scan, std::uint64_t prefix) const
{
    if (scan.sequential && prefix < scan.limit)
    {
        auto& last = *scan.sequential;
        if (last.prefix != prefix)
        {
            last = {prefix};
        }
        return &last.entry;
    }
    // Only shortcut a tree that fits the decoded index budget, including
    // its ancestors. Allocate on demand after the first small paths.
    if (prefix >= scan.limit || scan.limit > cache_limit_ || used_ + overlay_pages_ > cache_limit_)
    {
        return nullptr;
    }
    if (scan.warmup)
    {
        --scan.warmup;
        return nullptr;
    }
    constexpr auto width = pair_scan::per_block;
    try
    {
        if (scan.blocks.empty())
        {
            scan.blocks.resize((scan.limit + width - 1) / width);
        }
        auto& block = scan.blocks[prefix / width];
        if (!block)
        {
            block = std::make_unique<pair_scan::block>();
        }
        return &(*block)[prefix % width];
    }
    catch (const std::bad_alloc&)
    {
        scan.blocks.clear();
        scan.limit = 0;
        return nullptr;
    }
}

struct paged_index::open_scan
{
    struct leaf
    {
        std::uint64_t mask;
        std::array<index_payload, 64> values;
    };

    page_ref root;
    std::map<std::uint64_t, leaf> leaves;
};

std::optional<paged_index::index_payload> paged_index::lookup(
    std::uint64_t key,
    index_payload* next,
    pair_scan* scan,
    page_probe* probe
) const
{
    std::scoped_lock lock(mutex_);
    require(!poisoned_, errc::unavailable, "index needs reassembly after interrupted publication");
    require(key < key_limit_, errc::bounds, "index key out of range");
    if (next)
    {
        require(key + 1 < key_limit_, errc::bounds, "second index key out of range");
        require((key & 63) != 63, errc::invalid, "index pair crosses a leaf");
    }
    const auto extract = [&](const auto& leaf) -> std::optional<index_payload>
    {
        auto slot = static_cast<unsigned>(key & 63);
        if (!(leaf.mask & (1ULL << slot)))
        {
            return {};
        }
        if (next)
        {
            if (!(leaf.mask & (1ULL << (slot + 1))))
            {
                return {};
            }
            *next = leaf.values[slot + 1];
        }
        return leaf.values[slot];
    };
    // The caller excludes logical mutations for this walk. The index
    // lock covers each probe. A weak handle never pins a page or names
    // its physical slot after eviction or a CoW generation change.
    const auto wanted = key >> 6;
    // A scan authenticates complete paths from one durable root. Every
    // changed key (including deletions) has a leaf in the replay overlay.
    if (auto open = opening_.lock(); open && open->root == root_ && !overlay_.contains({0, wanted}))
    {
        if (const auto it = open->leaves.find(wanted); it != open->leaves.end())
        {
            ++hits_;
            return extract(it->second);
        }
    }
    auto* entry = scan ? scan_slot(*scan, wanted) : nullptr;
    if (entry)
    {
        if (auto page = entry->page.lock())
        {
            require(!page->level && page->prefix == wanted, errc::corrupt, "cached index path mismatch");
            hits_ += !entry->overlay;
            return extract(*page);
        }
    }
    // The overlay holds a node and all its ancestors, so a lookup that leaves it never returns to it.
    auto ref = root_;
    std::uint64_t prefix = 0;
    for (int level = height_;; --level)
    {
        const auto at = static_cast<std::uint8_t>(level);
        const index_node* n = nullptr;
        if (auto it = overlay_.find({at, prefix}); it != overlay_.end())
        {
            n = &it->second.node;
            if (!level && entry)
            {
                // No strong alias escapes this critical section. Retire
                // all aliases before any overlay node changes or leaves.
                try
                {
                    if (!overlay_lifetime_)
                    {
                        overlay_lifetime_ = std::make_shared<std::byte>();
                    }
                    entry->page = std::shared_ptr<const index_node>(overlay_lifetime_, n);
                    entry->overlay = true;
                }
                catch (const std::bad_alloc&)
                {
                    scan->limit = 0;
                }
            }
        }
        else if (ref.present())
        {
            // Copy only the selected child reference or payload before
            // the next iteration could evict this node.
            const auto& page = cached(ref, at, prefix, probe);
            n = page.get();
            if (!level && entry)
            {
                entry->overlay = false;
                entry->page = page;
            }
        }
        else
        {
            return {};
        }
        if (!level)
        {
            return extract(*n);
        }
        auto slot = static_cast<unsigned>((key >> (level * 6)) & 63);
        if (!(n->mask & (1ULL << slot)))
        {
            return {};
        }
        ref = n->children[slot];
        prefix = (prefix << 6) | slot;
    }
}

void paged_index::apply(std::span<const index_change> input, std::optional<byte_buffer> context)
{
    std::scoped_lock lock(mutex_);
    require(publication_ == index_publication::immediate, errc::invalid, "a deferred index publishes through capture");
    require(
        !poisoned_ && store_.writable() && membership_epoch_ == store_.membership_epoch(),
        errc::read_only,
        "index needs healthy HDD assembly"
    );
    require(
        (!input.empty() || context.has_value()) && input.size() <= max_changes,
        errc::bounds,
        "index transaction exceeds mutation budget"
    );
    auto next_context = context ? std::move(*context) : context_;
    require(next_context.size() <= max_context, errc::bounds, "index context exceeds budget");
    std::vector<index_change> changes(input.begin(), input.end());
    std::sort(changes.begin(), changes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    for (std::size_t i = 0; i < changes.size(); ++i)
    {
        require(
            changes[i].key < key_limit_ && (!i || changes[i - 1].key != changes[i].key),
            errc::invalid,
            "invalid or duplicate index key"
        );
    }
    index_transaction tx{entries_, {}, {}, {}};
    page_ref next;
    // Plan before any write. Even ENOSPC halfway through this recursion leaves
    // both authoritative pages and the root untouched and the writer usable.
    try
    {
        next = changes.empty() ? root_ : edit(root_, height_, 0, changes, tx);
        require(
            used_ + tx.pages.size() - tx.retired.size() <= pages_ - (height_ + 1U),
            errc::no_space,
            "index update would consume COW reserve"
        );
    }
    catch (...)
    {
        for (auto slot : tx.allocated)
        {
            mark(slot, false);
        }
        throw;
    }
    if (next == root_ && next_context == context_)
    {
        return;
    }
    try
    {
        std::vector<checkpoint_store::auxiliary_page> pages;
        pages.reserve(tx.pages.size());
        for (const auto& page : tx.pages)
        {
            pages.push_back({offset_ + static_cast<std::uint64_t>(page.ref.slot) * page_size, page.bytes});
        }
        store_.write_verified_pages(pages);
        publish(checkpoint(next, tx.entries, next_context));
        writes_ += tx.pages.size();
        root_ = next;
        context_ = std::move(next_context);
        entries_ = tx.entries;
        used_ = static_cast<std::uint32_t>(used_ + tx.pages.size() - tx.retired.size());
        for (const auto& old : tx.retired)
        {
            mark(old.slot, false);
            if (auto it = cache_index_.find(old); it != cache_index_.end())
            {
                cache_.erase(it->second);
                cache_index_.erase(it);
            }
        }
        // Only certified COW pages can enter the read cache. Reassembly still
        // starts from media, and strict scrubs always visit every HDD replica.
        for (const auto& page : tx.pages)
        {
            if (page.cache_node)
            {
                try
                {
                    remember(page.ref, *page.cache_node);
                }
                catch (const std::bad_alloc&)
                {
                    break;
                }
            }
        }
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

// Keep the unvisited siblings of each level in descending slot order.
// Expand at most 1,024 checked parents before descending. Even a wide
// tree needs at most 65,536 waiting children per depth. A resumable
// scrub consumes only its budget and stops on the first repairable page.
std::uint64_t paged_index::visit_pages(
    std::vector<page_visit>& pending,
    std::vector<std::uint64_t>& seen,
    std::size_t budget,
    scrub_report* report,
    page_visit* damaged,
    const page_check& audit
) const
{
    // A full scrub has no step limit. A maintenance cursor budgets
    // physical pages per member, including any gaps in a merged read.
    if (budget >= max_pages)
    {
        budget = SIZE_MAX;
    }
    std::uint64_t entries = 0;
    while (budget && !pending.empty())
    {
        const auto level = pending.back().level;
        const auto limit = level ? std::min<std::size_t>(budget, 1024) : budget;
        std::vector<std::uint32_t> slots;
        for (auto it = pending.rbegin(); it != pending.rend() && it->level == level && slots.size() < limit; ++it)
        {
            // read_replicas spans at most four times the requested
            // pages and never reads outside the first and last slot.
            if (!slots.empty() && slots.size() >= budget / 4 && it->ref.slot - slots.front() >= budget)
            {
                break;
            }
            slots.push_back(it->ref.slot);
        }
        budget -= std::min<std::size_t>(4 * slots.size(), slots.back() - slots.front() + 1);
        std::vector<page_visit> children;
        bool stop = false;
        store_.read_replicas(
            offset_,
            slots,
            [&](std::size_t, checkpoint_store::replicas copies)
            {
                const auto visit = pending.back();
                const auto& [ref, depth, prefix] = visit;
                const auto bit = 1ULL << (ref.slot % 64);
                auto& word = seen[ref.slot / 64];
                require(!(word & bit), errc::corrupt, "index page is referenced more than once");
                const auto before = report ? report->errors : 0;
                const auto lost = report ? report->unrepairable : 0;
                const auto node = audit ? audit(visit, copies) : read_node(ref, depth, prefix, true, report, copies);
                word |= bit;
                pending.pop_back();
                if (!depth)
                {
                    entries = checked_add(entries, std::popcount(node.mask));
                }
                else
                {
                    for (auto mask = node.mask; mask; mask &= mask - 1)
                    {
                        const auto child = static_cast<unsigned>(std::countr_zero(mask));
                        children.push_back(
                            {node.children[child], static_cast<std::uint8_t>(depth - 1), (prefix << 6) | child}
                        );
                    }
                }
                if (damaged && report && report->errors != before && report->unrepairable == lost)
                {
                    *damaged = visit;
                    stop = true;
                }
                return !stop;
            }
        );
        std::ranges::sort(children, std::greater{}, [](const page_visit& page) { return page.ref.slot; });
        pending.insert(pending.end(), children.begin(), children.end());
        if (stop)
        {
            break;
        }
    }
    return entries;
}

std::uint64_t paged_index::walk(bool strict, std::vector<std::uint64_t>& seen) const
{
    std::vector<page_visit> pending;
    if (root_.present())
    {
        pending.push_back({root_, height_, 0});
    }
    if (!strict)
    {
        return read_level(pending, seen, nullptr);
    }
    return visit_pages(pending, seen, SIZE_MAX);
}

std::shared_ptr<const paged_index::open_scan> paged_index::begin_scan(std::size_t limit)
{
    const std::scoped_lock lock(mutex_);
    if (poisoned_ || !root_.present() || used_ <= cache_limit_ || used_ > limit || used_ < 32)
    {
        return {};
    }
    if (auto scan = opening_.lock(); scan && scan->root == root_)
    {
        return scan;
    }
    try
    {
        auto scan = std::make_shared<open_scan>();
        scan->root = root_;
        std::vector<std::uint64_t> seen(bitmap_.size());
        std::array start{page_visit{root_, height_, 0}};
        read_level(start, seen, scan.get());
        opening_ = scan;
        return scan;
    }
    catch (const std::bad_alloc&)
    {
        // The normal path needs no scan storage.
        return {};
    }
}

// Only checked parents contribute to the next level. Bound even a full
// 64-way expansion to 65,536 references at a time. A wide level drains
// in sorted windows before collecting more children at that depth.
std::uint64_t paged_index::read_level(
    std::span<page_visit> level,
    std::vector<std::uint64_t>& seen,
    open_scan* scan
) const
{
    std::sort(level.begin(), level.end(), [](const auto& a, const auto& b) { return a.ref.slot < b.ref.slot; });
    std::uint64_t count = 0;
    while (!level.empty())
    {
        const auto n = level.front().level ? std::min<std::size_t>(level.size(), 1024) : level.size();
        const auto group = level.first(n);
        std::vector<std::uint32_t> slots;
        slots.reserve(n);
        for (const auto& page : group)
        {
            const auto slot = page.ref.slot;
            if (!seen.empty())
            {
                const auto bit = 1ULL << (slot % 64);
                auto& word = seen[slot / 64];
                require(!(word & bit), errc::corrupt, "index page is referenced more than once");
                word |= bit;
            }
            slots.push_back(slot);
        }
        std::vector<page_visit> children;
        auto accept = [&](const page_visit& page, const index_node& node)
        {
            if (!scan)
            {
                remember(page.ref, node);
                if (seen.empty())
                {
                    return; // Prefetch descends only along the requested paths.
                }
            }
            if (!node.level)
            {
                count = checked_add(count, std::popcount(node.mask));
                if (scan)
                {
                    scan->leaves.emplace(node.prefix, open_scan::leaf{node.mask, node.values});
                }
                return;
            }
            for (auto mask = node.mask; mask; mask &= mask - 1)
            {
                const auto child = static_cast<unsigned>(std::countr_zero(mask));
                children.push_back(
                    {node.children[child], static_cast<std::uint8_t>(node.level - 1), (node.prefix << 6) | child}
                );
            }
        };
        std::vector<std::size_t> failed;
        reads_ += store_.read_pages(
            offset_,
            slots,
            [&](std::size_t i, std::uint32_t, std::span<const std::uint8_t> bytes)
            {
                const auto& [ref, depth, prefix] = group[i];
                const auto node = try_or_none([&] { return decode(bytes, ref, depth, prefix); });
                if (node)
                {
                    accept(group[i], *node);
                }
                else
                {
                    failed.push_back(i);
                }
            }
        );
        // Retry only after every member has joined. In particular, a
        // device need not allow two simultaneous reads on one handle.
        for (auto i : failed)
        {
            const auto& page = group[i];
            try
            {
                accept(page, read_node(page.ref, page.level, page.prefix, false));
            }
            catch (const error& e)
            {
                // Speculation cannot reject an unused or shadowed page.
                // A needed path still has to verify on demand.
                if (!scan || e.code != errc::unavailable)
                {
                    throw;
                }
            }
        }
        if (!children.empty())
        {
            count = checked_add(count, read_level(children, seen, scan));
        }
        level = level.subspan(n);
    }
    return count;
}

// Re-read the entire path from the durable root, bypassing the cache.
// A foreground overlay already owns all its ancestors. Never replace
// those newer edits with the contents of their durable bases.
bool paged_index::stage_repair(const page_visit& damaged, scrub_report& copies)
{
    const std::scoped_lock lock(mutex_);
    require(publication_ == index_publication::deferred && !pending_, errc::invalid, "repair needs an idle index");
    std::map<node_key, overlay_node> path;
    auto ref = root_;
    std::uint64_t prefix = 0;
    for (auto level = height_;; --level)
    {
        auto node = read_node(ref, level, prefix, true, &copies);
        if (copies.unrepairable)
        {
            return false;
        }
        const node_key key{level, prefix};
        if (!overlay_.contains(key))
        {
            path.emplace(key, overlay_node{node, ref, {}});
        }
        if (level == damaged.level)
        {
            require(ref == damaged.ref, errc::corrupt, "scrub path changed");
            break;
        }
        const auto child = (damaged.prefix >> (6 * (level - damaged.level - 1))) & 63;
        ref = node.children[child];
        prefix = (prefix << 6) | child;
    }
    if (!copies.errors)
    {
        return false;
    }
    if (path.size() + overlay_pages_ > pages_ - used_ || path.size() + dirty_count() > dirty_limit_)
    {
        // The reserve holds one complete path on a clean tree. Flush
        // foreground changes first and requalify against the new root.
        require(dirty_count(), errc::no_space, "no index repair path reserve");
        copies = {};
        return true;
    }
    for (const auto& [key, entry] : path)
    {
        count_overlay(entry, true);
    }
    overlay_.merge(path);
    return true;
}

bool paged_index::scrub_pages(
    scrub_cursor& cursor,
    std::size_t max_pages_per_step,
    scrub_report* report,
    page_visit* damaged
) const
{
    std::scoped_lock lock(mutex_);
    require(max_pages_per_step > 0, errc::invalid, "empty index scrub budget");
    require(
        !poisoned_ && membership_epoch_ == store_.membership_epoch(),
        errc::unavailable,
        "index needs recovery before scrub"
    );
    if (cursor.owner_ != this || cursor.root_ != root_)
    {
        cursor = {};
        cursor.owner_ = this;
        cursor.root_ = root_;
        if (report)
        {
            cursor.report_ = *report;
        }
        cursor.seen_.resize(bitmap_.size());
        if (root_.present())
        {
            cursor.pending_.push_back({root_, height_, 0});
        }
    }
    page_visit found{};
    cursor.entries_ = checked_add(
        cursor.entries_,
        visit_pages(
            cursor.pending_,
            cursor.seen_,
            max_pages_per_step,
            report ? &cursor.report_ : nullptr,
            damaged ? &found : nullptr
        )
    );
    if (found.ref.present())
    {
        *damaged = found;
        return false;
    }
    if (!cursor.pending_.empty())
    {
        return false;
    }
    if (cursor.entries_ != entries_ || cursor.seen_ != bitmap_)
    {
        require(report, errc::corrupt, "index allocation/root summary mismatch");
        if (cursor.report_.unrepairable == report->unrepairable)
        {
            cursor.report_.add({damage_kind::index_page, UINT32_MAX, false, offset_});
        }
        cursor.report_.complete = false;
    }
    if (report)
    {
        *report = std::move(cursor.report_);
    }
    cursor = {};
    return true;
}

void paged_index::scrub() const
{
    std::scoped_lock lock(mutex_);
    require(!poisoned_, errc::unavailable, "index needs reassembly after interrupted publication");
    require(
        membership_epoch_ == store_.membership_epoch(),
        errc::unavailable,
        "index pages need qualified member reconstruction"
    );
    store_.scrub();
    std::vector<std::uint64_t> seen(bitmap_.size());
    require(walk(true, seen) == entries_ && seen == bitmap_, errc::corrupt, "index allocation/root summary mismatch");
}

bool paged_index::membership_ready() const
{
    std::scoped_lock lock(mutex_);
    return membership_epoch_ == store_.membership_epoch();
}

bool paged_index::repair_membership_step()
{
    std::unique_lock lock(mutex_);
    require(!poisoned_ && store_.writable(), errc::read_only, "index reconstruction needs healthy enrolled members");
    require(!dirty_count() && !pending_, errc::invalid, "index reconstruction needs a clean overlay");
    if (membership_epoch_ == store_.membership_epoch())
    {
        return true;
    }
    require(membership_epoch_ < store_.membership_epoch(), errc::corrupt, "index membership moved backwards");
    try
    {
        if (!repair_)
        {
            repair_.emplace();
            if (root_.present())
            {
                repair_->push_back({root_, height_, 0});
            }
        }
        if (!repair_->empty())
        {
            auto work = repair_->back();
            std::optional<std::pair<index_node, byte_buffer>> source;
            auto at = offset_ + static_cast<std::uint64_t>(work.ref.slot) * page_size;
            for (std::uint32_t m = 0; m < store_.config().members && !source; ++m)
            {
                source = try_or_none(
                    [&]
                    {
                        auto raw = store_.read_auxiliary(m, at, page_size);
                        auto decoded = decode(raw, work.ref, work.level, work.prefix);
                        return std::pair{decoded, std::move(raw)};
                    }
                );
            }
            const auto& [node, bytes] =
                require_value(source, errc::unavailable, "no surviving source for index reconstruction");
            for (std::uint32_t m = 0; m < store_.config().members; ++m)
            {
                const bool valid =
                    try_or_none([&] { return store_.read_auxiliary(m, at, page_size) == bytes; }).value_or(false);
                if (!valid)
                {
                    store_.write_auxiliary_member(m, at, bytes);
                }
                require(
                    store_.read_auxiliary(m, at, page_size) == bytes,
                    errc::io,
                    "rebuilt index page failed verification"
                );
            }
            repair_->pop_back();
            if (work.level)
            {
                for (unsigned i = 0; i < 64; ++i)
                {
                    if ((node.mask >> i) & 1)
                    {
                        repair_->push_back(
                            {node.children[i], static_cast<std::uint8_t>(work.level - 1), (work.prefix << 6) | i}
                        );
                    }
                }
            }
            // Separate page verification from the root publication quantum.
            return false;
        }
        auto previous = membership_epoch_;
        membership_epoch_ = store_.membership_epoch();
        // The publisher runs without this tree's lock: an embedded tree's publisher checkpoints the
        // array, which captures its other trees (L7 each, never nested; RFC 0023 6.1). The owner
        // excludes every other user of this tree meanwhile (the array's exclusive section, the pool's
        // lock), so nothing observes the tree between here and the end of the step.
        try
        {
            const auto root = checkpoint(root_, entries_, context_);
            lock.unlock();
            publish(root);
            lock.lock();
        }
        catch (...)
        {
            if (!lock.owns_lock())
            {
                lock.lock();
            }
            membership_epoch_ = previous;
            throw;
        }
        repair_.reset();
        return true;
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

bool paged_index::writable() const
{
    std::scoped_lock lock(mutex_);
    return !poisoned_ && store_.writable() && membership_epoch_ == store_.membership_epoch();
}

paged_index::statistics paged_index::stats() const
{
    std::scoped_lock lock(mutex_);
    return {
        publication_ == index_publication::deferred ? live_entries_ : entries_,
        reads_,
        writes_,
        hits_,
        cache_.size(),
        bitmap_.size() * sizeof(std::uint64_t),
        used_,
        pages_,
        height_
    };
}

// --- Deferred publication (RFC 0023 4.7.2) ---------------------------------------------------------

void paged_index::set_publication(index_publication mode, std::uint32_t dirty_page_limit)
{
    std::scoped_lock lock(mutex_);
    require(!dirty_count() && !pending_, errc::invalid, "index publication changes need a clean overlay");
    require(
        mode == index_publication::immediate || (!owned_store_ && publisher_),
        errc::invalid,
        "standalone indexes publish immediately"
    );
    const auto limit = dirty_page_limit ? dirty_page_limit : std::min(default_dirty_page_limit, pages_);
    require(
        limit >= 2U * (height_ + 1U) && limit <= pages_,
        errc::bounds,
        "index dirty page limit must hold two root paths and fit the arena"
    );
    publication_ = mode;
    dirty_limit_ = limit;
    live_entries_ = entries_;
    live_context_ = context_;
}

index_publication paged_index::publication() const
{
    std::scoped_lock lock(mutex_);
    return publication_;
}

// Overlay nodes, plus one for a context the durable root does not carry.
std::size_t paged_index::dirty_count() const
{
    const bool context = publication_ == index_publication::deferred && live_context_ != context_;
    return overlay_.size() + (context ? 1 : 0);
}

bool paged_index::fresh(const overlay_node& node) const
{
    return !pending_ || node.captured_by != pending_->id || node.changed;
}

std::size_t paged_index::dirty_pages() const
{
    std::scoped_lock lock(mutex_);
    return dirty_count();
}

// Preview and capture must agree about fragmentation. Look past isolated
// holes for longer free extents, never borrowing a page retired by this
// capture. Bound the extra search on large arenas. If free space is scarce,
// keep scanning until the request fits, just like first fit.
std::vector<std::uint32_t> paged_index::capture_slots(std::uint32_t count) const
{
    std::vector<std::uint32_t> slots;
    if (!count)
    {
        return slots;
    }

    struct extent
    {
        std::uint32_t start, length;
    };

    std::vector<extent> ranges;
    // Draining the longest free ranges too early starves a nearly full
    // arena in later fills. Keep first fit unless we have room above dense
    // leaf coverage, or a compact overwrite will reuse the same paths.
    const auto leaves = (key_limit_ - 1) / 64 + 1;
    const bool prefer =
        (count >= 2 && prefer_runs_) || (count >= 16 && (pages_ >= leaves + (leaves + 3) / 4 || compact_overlay()));
    const auto first = cursor_ / 64;
    std::size_t available = 0;
    const auto lookahead = prefer_runs_ ? 2048 : std::clamp<std::size_t>(count, 64, 2048);
    for (std::size_t n = 0; n < bitmap_.size(); ++n)
    {
        const auto word = (first + n) % bitmap_.size();
        auto bits = free_word(bitmap_, word);
        while (bits)
        {
            const auto bit = std::countr_zero(bits);
            const auto length = static_cast<std::uint32_t>(std::countr_one(bits >> bit));
            const auto start = static_cast<std::uint32_t>(word * 64 + bit);
            if (!ranges.empty() && ranges.back().start + ranges.back().length == start)
            {
                ranges.back().length += length;
            }
            else
            {
                ranges.push_back({start, length});
            }
            available += length;
            bits &= bits + (std::uint64_t{1} << bit);
        }
        if (available >= count
            && (!prefer || ranges.back().length >= count || n + 1 >= lookahead
                || (!prefer_runs_ && available >= 4ULL * count)))
        {
            break;
        }
    }
    if (prefer)
    {
        std::stable_sort(ranges.begin(), ranges.end(), [](auto a, auto b) { return a.length > b.length; });
    }
    slots.reserve(count);
    for (auto range : ranges)
    {
        for (std::uint32_t i = 0; i < range.length && slots.size() < count; ++i)
        {
            slots.push_back(range.start + i);
        }
        if (slots.size() == count)
        {
            break;
        }
    }
    // Match the publisher's physical order when counting adjacent pages.
    if (prefer)
    {
        std::ranges::sort(slots);
    }
    return slots;
}

bool paged_index::compact_overlay() const
{
    const auto end = overlay_.lower_bound({1, 0});
    return end != overlay_.begin()
           && std::prev(end)->first.second - overlay_.begin()->first.second
                  < std::min(dirty_limit_, (pages_ - used_) / 2) / 2;
}

bool paged_index::checkpoint_due(std::uint32_t run_target, std::uint32_t page_target) const
{
    std::scoped_lock lock(mutex_);
    const auto dirty = dirty_count();
    const auto watermark = std::min(dirty_limit_, (pages_ - used_) / 2);
    if (dirty && dirty >= watermark)
    {
        return true;
    }
    if (pending_ || publication_ != index_publication::deferred)
    {
        return false;
    }
    // A contiguous capture still has to write and verify every page.
    // Exclude empty nodes and context-only changes from this I/O target.
    if (page_target && overlay_pages_ >= page_target)
    {
        return true;
    }
    // The fragmentation trigger alone skips compact overwrites.
    if (!run_target || overlay_pages_ < run_target || compact_overlay())
    {
        return false;
    }
    std::uint32_t previous = UINT32_MAX;
    for (auto slot : capture_slots(overlay_pages_))
    {
        if ((previous == UINT32_MAX || slot != previous + 1) && --run_target == 0)
        {
            return true;
        }
        previous = slot;
    }
    return false;
}

void paged_index::count_overlay(const overlay_node& node, bool add)
{
    const std::uint32_t filled = node.node.mask ? 1 : 0;
    const std::uint32_t based = node.base.present() ? 1 : 0;
    overlay_pages_ = add ? overlay_pages_ + filled : overlay_pages_ - filled;
    overlay_bases_ = add ? overlay_bases_ + based : overlay_bases_ - based;
}

// Applies `changes` (sorted, one subtree) to the node at (level, prefix), copying it into the batch
// from the overlay, or from the durable page `ref`, or as an empty node. Returns whether it changed;
// a changed node marks its parent changed too, so the overlay always holds whole paths to the root.
bool paged_index::stage(
    stage_batch& batch,
    std::uint8_t level,
    std::uint64_t prefix,
    const page_ref& ref,
    std::span<const index_change> changes
) const
{
    const node_key key{level, prefix};
    auto it = batch.nodes.find(key);
    if (it == batch.nodes.end())
    {
        // A batch that visits more nodes than the dirty limit could never be admitted, even into an
        // empty overlay; this also bounds the staging memory.
        require(batch.nodes.size() < batch.limit, errc::bounds, "index batch exceeds the dirty page limit");
        if (auto o = overlay_.find(key); o != overlay_.end())
        {
            // Copy the overlay page directly into the transaction.
            it = batch.nodes.try_emplace(key, o->second).first;
        }
        else
        {
            if (ref.present() && batch.resident && !cache_index_.contains(ref))
            {
                batch.cold = true;
                return false;
            }
            it = batch.nodes.try_emplace(key).first;
            auto& staged = it->second;
            staged.entry.node.level = level;
            staged.entry.node.prefix = prefix;
            if (ref.present())
            {
                staged.entry.node = load(ref, level, prefix);
            }
            staged.entry.base = ref;
            staged.added = true;
            ++batch.added;
        }
    }
    auto& n = it->second.entry.node;
    bool changed = false;
    if (!level)
    {
        for (const auto& c : changes)
        {
            auto slot = static_cast<unsigned>(c.key & 63);
            bool present = (n.mask >> slot) & 1;
            if (c.value)
            {
                if (!present || n.values[slot] != *c.value)
                {
                    n.values[slot] = *c.value;
                    n.mask |= 1ULL << slot;
                    changed = true;
                }
                if (!present)
                {
                    ++batch.entries;
                }
            }
            else if (present)
            {
                n.values[slot] = {};
                n.mask &= ~(1ULL << slot);
                --batch.entries;
                changed = true;
            }
        }
    }
    else
    {
        for (std::size_t begin = 0; begin < changes.size();)
        {
            auto slot = static_cast<unsigned>((changes[begin].key >> (level * 6)) & 63);
            auto end = begin + 1;
            while (end < changes.size() && ((changes[end].key >> (level * 6)) & 63) == slot)
            {
                ++end;
            }
            const auto child = (prefix << 6) | slot;
            const auto child_ref = (n.mask >> slot) & 1 ? n.children[slot] : page_ref{};
            if (stage(
                    batch,
                    static_cast<std::uint8_t>(level - 1),
                    child,
                    child_ref,
                    changes.subspan(begin, end - begin)
                ))
            {
                changed = true;
                if (batch.nodes.at({static_cast<std::uint8_t>(level - 1), child}).entry.node.mask)
                {
                    n.mask |= 1ULL << slot;
                }
                else
                {
                    n.mask &= ~(1ULL << slot);
                }
            }
            begin = end;
        }
    }
    it->second.touched |= changed;
    return changed;
}

void paged_index::prefetch(std::span<const index_change> changes) const
{
    if (prefer_runs_ && changes.size() > 1)
    {
        const std::scoped_lock lock(mutex_);
        require(!poisoned_, errc::unavailable, "index needs reassembly after interrupted publication");
        if (overlay_.empty())
        {
            if (!root_.present() || used_ == cache_.size())
            {
                return;
            }
            // Descend one level at a time. Decode and authenticate all
            // missing children in bounded physical windows before using
            // their pointers. A key in a hole stops at its last ancestor.
            std::vector<std::uint64_t> keys;
            for (const auto& c : changes)
            {
                if (c.key < key_limit_)
                {
                    keys.push_back(c.key);
                }
            }
            std::sort(keys.begin(), keys.end());
            std::vector<page_visit> level{{root_, height_, 0}};
            while (!level.empty())
            {
                std::vector<page_visit> missing;
                for (const auto& p : level)
                {
                    if (!cache_index_.contains(p.ref))
                    {
                        missing.push_back(p);
                    }
                }
                if (!missing.empty())
                {
                    std::vector<std::uint64_t> no_walk;
                    read_level(missing, no_walk, nullptr);
                }
                if (!level.front().level)
                {
                    break;
                }
                std::vector<page_visit> next;
                for (const auto& [ref, depth, prefix] : level)
                {
                    const auto shift = 6U * depth;
                    const auto& node = cached(ref, depth, prefix);
                    auto it = std::lower_bound(keys.begin(), keys.end(), (prefix << 6) << shift);
                    while (it != keys.end() && (*it >> shift) >> 6 == prefix)
                    {
                        const auto child = *it >> shift;
                        if (const auto& link = node->children[child % 64]; link.present())
                        {
                            next.push_back({link, static_cast<std::uint8_t>(depth - 1), child});
                        }
                        do
                        {
                            ++it;
                        } while (it != keys.end() && (*it >> shift) == child);
                    }
                }
                level = std::move(next);
            }
            return;
        }
    }
    // A batch visits the path to each key, so a lookup of one key per leaf loads every node it needs.
    std::uint64_t leaf = UINT64_MAX;
    for (const auto& c : changes)
    {
        if (c.key < key_limit_ && c.key >> 6 != leaf)
        {
            leaf = c.key >> 6;
            (void)get(c.key);
        }
    }
}

bool paged_index::fits_clean_overlay(std::span<const index_change> input) const
{
    std::scoped_lock lock(mutex_);
    require(publication_ == index_publication::deferred, errc::invalid, "index is not deferred");
    require(!poisoned_, errc::unavailable, "index needs reassembly after interrupted publication");
    const bool installing = store_.install_.file == this;
    const auto limit = installing ? std::min(pages_, max_install_nodes) : dirty_limit_;
    if (input.size() > (installing ? max_install_changes : max_deferred_changes))
    {
        return false;
    }
    // A checkpoint publishes the live overlay including any pending
    // capture. Retired base pages can be reused only after that checkpoint.
    const std::uint64_t used = used_ + overlay_pages_ - overlay_bases_;
    const auto room = pages_ - used;
    const auto levels = height_ + 1U;
    const auto bound = input.size() * levels;
    if (bound <= limit && bound + levels <= room)
    {
        return true;
    }

    // A radix node covers 64 keys. Count shared paths before calling
    // stage() so an oversized visit is a normal refusal, not a bounds fault.
    // Only the tight arena fallback needs the payloads.
    std::size_t visited = input.empty() ? 0 : levels;
    {
        std::vector<std::uint64_t> keys;
        keys.reserve(input.size());
        for (const auto& change : input)
        {
            keys.push_back(change.key);
        }
        std::ranges::sort(keys);
        for (std::size_t i = 0; i < keys.size(); ++i)
        {
            require(
                keys[i] < key_limit_ && (!i || keys[i - 1] != keys[i]),
                errc::invalid,
                "invalid or duplicate index key"
            );
            if (i)
            {
                const auto differing = (keys[i - 1] ^ keys[i]) >> 6;
                visited += (std::bit_width(differing) + 5) / 6;
            }
        }
    }
    if (visited > limit)
    {
        return false;
    }
    if (visited + levels <= room)
    {
        return true;
    }

    // On a tight arena distinguish unchanged links from actual COW
    // pages. stage() works on local copies, leaving all roots untouched.
    std::vector<index_change> changes(input.begin(), input.end());
    std::ranges::sort(changes, {}, &index_change::key);
    stage_batch batch;
    batch.entries = live_entries_;
    batch.limit = limit;
    (void)stage(batch, height_, 0, root_, changes);
    std::size_t fresh = 0;
    std::size_t replaced = 0;
    for (const auto& [key, node] : batch.nodes)
    {
        if (node.touched)
        {
            fresh += node.entry.node.mask != 0;
            replaced += node.added ? node.entry.base.present() : overlay_.at(key).node.mask != 0;
        }
    }
    return fresh + replaced <= pages_ && fresh <= room && fresh + levels <= room + replaced;
}

// An occasional long-lived leaf can split a whole free run. Move it
// with an already changing parent a few captures before the cursor
// reaches it. Only copy verified, resident children. Their old slots
// remain occupied until the same checkpoint retires the old parent.
void paged_index::clear_ahead(stage_batch& batch) const
{
    const auto count = batch.nodes.size();
    auto left = std::min<std::size_t>(count / 32, batch.limit - count);
    if (!left || pages_ - used_ < 3 * count || used_ > pages_ / 3)
    {
        return;
    }
    auto visit = [&](std::uint32_t start, std::uint32_t end)
    {
        auto it = cache_index_.lower_bound({start, 0, 0});
        for (; left && it != cache_index_.end() && it->first.slot < end; ++it)
        {
            const auto& node = *it->second->node;
            if (node.level)
            {
                continue;
            }
            auto parent = batch.nodes.find({1, node.prefix >> 6});
            if (parent == batch.nodes.end() || !parent->second.touched
                || parent->second.entry.node.children[node.prefix & 63] != it->first)
            {
                continue;
            }
            auto [child, inserted] = batch.nodes.try_emplace(node_key{0, node.prefix});
            if (inserted)
            {
                child->second = {{node, it->first, {}}, true, true};
                ++batch.added;
                --left;
            }
        }
    };
    const auto end = cursor_ + 1 + static_cast<std::uint32_t>(3 * count);
    visit(cursor_ + 1, std::min(end, pages_));
    if (end > pages_)
    {
        visit(0, end - pages_);
    }
}

bool paged_index::apply_deferred(
    std::span<const index_change> input,
    std::optional<byte_buffer> context,
    deferred_source source
)
{
    std::scoped_lock lock(mutex_);
    require(publication_ == index_publication::deferred, errc::invalid, "index is not in deferred publication");
    require(!poisoned_, errc::unavailable, "index needs reassembly after interrupted publication");
    const bool installing = store_.install_.file == this && source != deferred_source::replay;
    require(
        (!input.empty() || context.has_value())
            && input.size() <= (installing ? max_install_changes : max_deferred_changes),
        errc::bounds,
        "index transaction exceeds mutation budget"
    );
    auto next_context = context ? std::move(*context) : live_context_;
    require(next_context.size() <= max_context, errc::bounds, "index context exceeds budget");
    std::vector<index_change> changes(input.begin(), input.end());
    std::sort(changes.begin(), changes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    for (std::size_t i = 0; i < changes.size(); ++i)
    {
        require(
            changes[i].key < key_limit_ && (!i || changes[i - 1].key != changes[i].key),
            errc::invalid,
            "invalid or duplicate index key"
        );
    }
    // Replay rebuilds what requests already admitted, in batches that need not match theirs: the
    // overlay can be the dirty limit plus the capture that was in flight (J7), so only the arena bounds
    // it, on a writable assembly as on a read-only one.
    const bool replay = source == deferred_source::replay;
    const auto request_limit = installing ? std::min(pages_, max_install_nodes) : dirty_limit_;
    const std::uint64_t limit = replay ? pages_ : request_limit;
    stage_batch batch;
    batch.entries = live_entries_;
    batch.limit = limit;
    batch.resident = source == deferred_source::resident;
    if (!changes.empty())
    {
        (void)stage(batch, height_, 0, root_, changes);
    }
    if (batch.cold)
    {
        return false;
    }
    if (prefer_runs_ && context && !replay && !pending_ && overlay_.empty())
    {
        clear_ahead(batch);
    }
    // Admission. The whole overlay (`filled` nodes with entries, `bases` with a durable page) is what
    // the next capture places if the capture in flight is abandoned; the fresh part (nodes changed
    // since that capture) is what remains once it is durable. J7: the fresh part stays within the
    // dirty limit, so replay never needs more than that limit plus the capture in flight.
    std::uint64_t filled = overlay_pages_;
    std::uint64_t bases = overlay_bases_;
    std::uint64_t fresh_nodes = pending_ ? fresh_nodes_ : overlay_.size();
    std::uint64_t fresh_pages = pending_ ? fresh_pages_ : overlay_pages_;
    std::uint64_t own_nodes = 0;
    std::uint64_t own_pages = 0;
    for (const auto& [key, staged] : batch.nodes)
    {
        if (!staged.touched)
        {
            continue;
        }
        const std::uint64_t page = staged.entry.node.mask ? 1 : 0;
        ++own_nodes;
        own_pages += page + (staged.entry.base.present() ? 1 : 0);
        if (staged.added)
        {
            ++fresh_nodes;
        }
        else
        {
            const auto& old = overlay_.at(key);
            filled -= old.node.mask ? 1 : 0;
            bases -= old.base.present() ? 1 : 0;
            if (fresh(old))
            {
                fresh_pages -= old.node.mask ? 1 : 0;
            }
            else
            {
                ++fresh_nodes;
            }
        }
        filled += page;
        fresh_pages += page;
        bases += staged.entry.base.present() ? 1 : 0;
    }
    if (!own_nodes && next_context == live_context_)
    {
        return true;
    }
    if (replay)
    {
        require(fresh_nodes <= pages_, errc::bounds, "replayed index overlay exceeds the arena");
    }
    else
    {
        // A batch whose own nodes exceed the limit, or whose new and replaced pages exceed the arena,
        // can never be admitted: that is a caller error, not a reason to checkpoint and retry.
        require(
            own_nodes <= limit && own_pages <= pages_,
            errc::bounds,
            "index batch exceeds the dirty page limit or the arena"
        );
        const std::uint64_t free_after = pages_ - (pending_ ? pending_->used_after : used_);
        require(
            fresh_nodes <= limit && fresh_pages <= free_after && filled <= pages_ - used_
                && used_ + filled <= pages_ - (height_ + 1U) + bases,
            errc::no_space,
            "index overlay would exceed its dirty page limit or COW reserve"
        );
    }
    overlay_lifetime_.reset();
    try
    {
        for (auto& [key, staged] : batch.nodes)
        {
            if (staged.touched)
            {
                staged.entry.changed = true;
                overlay_.insert_or_assign(key, staged.entry);
            }
        }
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
    overlay_pages_ = static_cast<std::uint32_t>(filled);
    overlay_bases_ = static_cast<std::uint32_t>(bases);
    fresh_nodes_ = static_cast<std::uint32_t>(fresh_nodes);
    fresh_pages_ = static_cast<std::uint32_t>(fresh_pages);
    live_entries_ = batch.entries;
    live_context_ = std::move(next_context);
    return true;
}

result<paged_index::index_capture> paged_index::capture(std::uint64_t next_sequence)
{
    std::scoped_lock lock(mutex_);
    if (publication_ != index_publication::deferred)
    {
        return fail(errc::invalid, "index capture needs deferred publication");
    }
    if (poisoned_)
    {
        return fail(errc::unavailable, "index needs reassembly after interrupted publication");
    }
    if (pending_)
    {
        if (store_.sequence() >= pending_->sequence)
        {
            // Its checkpoint committed without checkpoint_durable: the tree in RAM is stale (J6).
            poisoned_ = true;
            return fail(errc::unavailable, "index capture committed without acknowledgement");
        }
        return fail(errc::invalid, "an index capture is in flight");
    }
    if (next_sequence != store_.sequence() + 1)
    {
        return fail(errc::invalid, "index capture needs the next checkpoint sequence");
    }
    if (overlay_pages_ > pages_ - used_ || used_ + overlay_pages_ > pages_ - (height_ + 1U) + overlay_bases_)
    {
        return fail(errc::no_space, "index capture does not fit the free arena pages");
    }
    pending_capture next;
    next.id = ++captures_;
    next.sequence = next_sequence;
    next.entries = live_entries_;
    next.root = root_;
    next.context = live_context_;
    index_capture out;
    out.sequence = next_sequence;
    out.id = next.id;
    const auto slots = capture_slots(overlay_pages_);
    out.page_bytes.reserve(slots.size());
    next.allocated.reserve(slots.size());
    // Children first: (level, prefix) order visits every level before its parents'.
    for (auto& [key, e] : overlay_)
    {
        store_.install_.check();
        const auto [level, prefix] = key;
        if (level)
        {
            for (unsigned i = 0; i < 64; ++i)
            {
                if (!((e.node.mask >> i) & 1))
                {
                    e.node.children[i] = {};
                }
                else if (
                    auto child = overlay_.find({static_cast<std::uint8_t>(level - 1), (prefix << 6) | i});
                    child != overlay_.end()
                )
                {
                    // While a child is in the overlay, reads never use this ref, so a capture that
                    // fails leaves nothing stale behind.
                    e.node.children[i] = child->second.captured;
                }
                if (((e.node.mask >> i) & 1) && !e.node.children[i].present())
                {
                    poisoned_ = true;
                    return fail(errc::corrupt, "index overlay node lacks a child page");
                }
            }
        }
        e.captured = {};
        e.captured_by = next.id;
        e.changed = false;
        if (e.base.present())
        {
            next.retired.push_back(e.base);
            out.retire.push_back(e.base.slot);
        }
        if (e.node.mask)
        {
            if (next.allocated.size() >= slots.size())
            {
                poisoned_ = true;
                return fail(errc::corrupt, "index allocation bitmap disagrees with count");
            }
            const auto slot = slots[next.allocated.size()];
            cursor_ = slot;
            page_ref ref{slot, next_sequence, 0};
            auto bytes = encode(e.node, ref);
            ref.checksum = crc32c(bytes);
            e.captured = ref;
            next.allocated.push_back(slot);
            out.page_bytes.push_back(std::move(bytes));
        }
        if (level == height_)
        {
            next.root = e.captured;
        }
    }
    next.used_after = static_cast<std::uint32_t>(used_ + next.allocated.size() - next.retired.size());
    out.pages.reserve(out.page_bytes.size());
    for (std::size_t i = 0; i < out.page_bytes.size(); ++i)
    {
        out.pages.push_back({offset_ + static_cast<std::uint64_t>(next.allocated[i]) * page_size, out.page_bytes[i]});
    }
    out.root = checkpoint(next.root, next.entries, next.context);
    pending_ = std::move(next);
    fresh_nodes_ = 0;
    fresh_pages_ = 0;
    return out;
}

void paged_index::abandon_capture(std::uint64_t id)
{
    std::scoped_lock lock(mutex_);
    if (!pending_ || pending_->id != id)
    {
        throw error(errc::invalid, "index capture to abandon is not in flight");
    }
    if (store_.sequence() >= pending_->sequence)
    {
        poisoned_ = true;
        throw error(errc::invalid, "an abandoned index capture reached media");
    }
    // Its pages are unreachable; the overlay still holds every node, so the next capture places all.
    pending_.reset();
}

void paged_index::checkpoint_durable(const index_capture& captured)
{
    std::scoped_lock lock(mutex_);
    if (publication_ != index_publication::deferred || !pending_ || pending_->id != captured.id
        || pending_->sequence != captured.sequence || store_.sequence() != captured.sequence)
    {
        poisoned_ = true;
        throw error(errc::invalid, "index checkpoint is not the capture in flight");
    }
    auto done = std::move(*pending_);
    pending_.reset();
    for (auto slot : done.allocated)
    {
        mark(slot, true);
    }
    for (const auto& old : done.retired)
    {
        mark(old.slot, false);
        if (auto it = cache_index_.find(old); it != cache_index_.end())
        {
            cache_.erase(it->second);
            cache_index_.erase(it);
        }
    }
    used_ = done.used_after;
    writes_ += done.allocated.size();
    root_ = done.root;
    entries_ = done.entries;
    context_ = std::move(done.context);
    // Nodes changed after the capture stay dirty against the new durable tree; the rest leave the
    // overlay. A node that entered the overlay after the capture was clean in it, so its base holds.
    overlay_lifetime_.reset();
    for (auto it = overlay_.begin(); it != overlay_.end();)
    {
        auto& e = it->second;
        if (e.captured_by != done.id)
        {
            ++it;
            continue;
        }
        count_overlay(e, false);
        if (e.changed)
        {
            e.base = e.captured;
            count_overlay(e, true);
            ++it;
            continue;
        }
        if (e.captured.present())
        {
            try
            {
                remember(e.captured, e.node);
            }
            catch (const std::bad_alloc&)
            {
            }
        }
        it = overlay_.erase(it);
    }
}
} // namespace tau::shora
