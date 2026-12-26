#include <tau/shora/cache/file_cache.hpp>
#include <tau/shora/cache/record_cache.hpp>
#include <tau/shora/device/file_device.hpp>

#include <algorithm>
#include <list>
#include <map>
#include <mutex>
#include <unordered_map>

namespace tau::shora
{
namespace
{
using file = file_cache::file;
using page_data = std::shared_ptr<const byte_buffer>;
constexpr auto page_size = file_cache::page_size;
constexpr auto batch_pages = 1_MiB / page_size;

std::uint64_t file_slot(std::uint64_t id, std::uint64_t number, std::uint64_t slots)
{
    return (id * 0x9e3779b97f4a7c15ULL + number) % slots;
}

std::string published_owner(std::uint64_t id, std::uint64_t lba, std::uint64_t generation)
{
    return "published/" + std::to_string(id) + "/" + std::to_string(lba) + "/" + std::to_string(generation);
}

struct selection
{
    std::uint64_t first, end;
};

selection select_pages(const file& source, std::uint64_t offset, std::optional<std::uint64_t> length)
{
    require(offset <= source.size, errc::bounds, "file offset past end");
    const auto bytes = length.value_or(source.size - offset);
    require(bytes <= source.size - offset, errc::bounds, "file range past end");
    const auto first = offset / page_size;
    return {first, bytes ? (offset + bytes - 1) / page_size + 1 : first};
}

byte_buffer load_run(const file& source, std::uint64_t first, std::size_t count)
{
    const auto offset = first * page_size;
    const auto bytes = static_cast<std::size_t>(std::min<std::uint64_t>(source.size - offset, count * page_size));
    require(static_cast<bool>(source.read_at), errc::invalid, "missing file reader");
    auto data = source.read_at(offset, bytes);
    require(data.size() == bytes, errc::io, "file reader returned a different length");
    return data;
}

void split_run(std::span<page_data> pages, byte_buffer data)
{
    if (pages.size() == 1 && data.capacity() <= page_size)
    {
        pages.front() = std::make_shared<const byte_buffer>(std::move(data));
        return;
    }
    std::size_t at = 0;
    for (auto& page : pages)
    {
        const auto part = std::span(data).subspan(at, std::min(page_size, data.size() - at));
        page = std::make_shared<const byte_buffer>(part.begin(), part.end());
        at += page_size;
    }
}

// Coalesce adjacent misses. A caller can provide a snapshot on a filesystem or translate the
// range to verified extents on a native volume. No loader runs under the cache's mutex.
void fill(const file& source, std::uint64_t first, std::span<page_data> pages)
{
    for (std::size_t i = 0; i < pages.size();)
    {
        if (pages[i])
        {
            ++i;
            continue;
        }
        auto end = i + 1;
        while (end < pages.size() && end - i < batch_pages && !pages[end])
        {
            ++end;
        }
        split_run(pages.subspan(i, end - i), load_run(source, first + i, end - i));
        i = end;
    }
}
} // namespace

struct file_cache::implementation
{
    struct address
    {
        std::uint64_t id, page;
    };

    using queue = std::list<address>;

    struct entry
    {
        page_data data; // empty for first-touch history
        queue::iterator position;
        bool pinned = false;
    };

    struct generation
    {
        std::uint64_t id, version, size;
        std::map<std::uint64_t, entry> pages;
        std::size_t users = 0;
        bool current = true;
    };

    std::mutex mutex;
    const std::size_t slots;
    const bool automatic;
    const std::shared_ptr<record_cache> tier;
    std::string attachment;
    std::map<std::uint64_t, std::shared_ptr<generation>> files;
    queue history, lru, pins;
    statistics counters;
    std::uint64_t eligible = 0, eligible_hits = 0;

    // Volatile, direct-mapped proof per external slot. Collisions only miss.
    struct proof
    {
        // A normal record names a file snapshot. A published record
        // names an immutable page of this attachment instead.
        std::uint64_t id, version_or_lba, size_or_generation, page;
        std::uint32_t crc;
        bool published = false;

        bool matches(const file& source) const
        {
            return !published && id == source.id && version_or_lba == source.version
                   && size_or_generation == source.size;
        }
    };

    std::unordered_map<std::uint64_t, proof> proofs;

    // Keep the last few addresses across interleaved readers. A run of
    // single-page calls in either direction can fill at most its first page.
    std::array<address, 16> recent{};
    std::size_t seen = 0;

    bool adjacent(std::uint64_t id, std::uint64_t page)
    {
        bool scan = false;
        for (std::size_t i = 0; i < std::min(seen, recent.size()); ++i)
        {
            const auto& before = recent[i];
            if (before.id == id && (before.page + 1 == page || page + 1 == before.page))
            {
                scan = true;
                break;
            }
        }
        recent[seen++ % recent.size()] = {id, page};
        return scan;
    }

    implementation(std::size_t bytes, bool admit, std::shared_ptr<record_cache> external)
        : slots(bytes / page_size)
        , automatic(admit)
        , tier(std::move(external))
        , attachment(tier ? random_uuid() : std::string{})
    {
    }

    queue& order(const entry& e)
    {
        if (!e.data)
        {
            return history;
        }
        return e.pinned ? pins : lru;
    }

    void drop(std::uint64_t id)
    {
        auto it = files.find(id);
        if (it == files.end())
        {
            return;
        }
        auto& g = *it->second;
        g.current = false;
        for (const auto& [number, e] : g.pages)
        {
            (void)number;
            order(e).erase(e.position);
        }
        g.pages.clear();
        files.erase(it);
    }

    // An in-flight read may finish against its original snapshot after invalidation. Its token
    // keeps the old generation alive but prevents it from repopulating the cache, even after clear.
    struct access
    {
        implementation& cache;
        std::shared_ptr<generation> token;

        access(implementation& owner, const file& source)
            : cache(owner)
        {
            const std::scoped_lock lock(cache.mutex);
            auto it = cache.files.find(source.id);
            if (it != cache.files.end())
            {
                const auto& g = *it->second;
                if (source.version < g.version)
                {
                    return; // an old snapshot reads through and cannot displace a newer pin
                }
                if (source.version == g.version)
                {
                    require(source.size == g.size, errc::invalid, "file size changed without a new version");
                    token = it->second;
                }
                else
                {
                    cache.drop(source.id);
                }
            }
            if (!token)
            {
                token = std::make_shared<generation>(generation{source.id, source.version, source.size, {}});
                cache.files.emplace(source.id, token);
            }
            ++token->users;
        }

        access(const access&) = delete;
        access& operator=(const access&) = delete;
        access(access&&) = delete;
        access& operator=(access&&) = delete;

        ~access()
        {
            const std::scoped_lock lock(cache.mutex);
            if (token && --token->users == 0 && token->current && token->pages.empty())
            {
                cache.files.erase(token->id);
            }
        }
    };

    void evict(queue& q)
    {
        const auto address = q.back();
        q.pop_back();
        auto& g = *files.at(address.id);
        g.pages.erase(address.page);
        if (g.pages.empty() && !g.users)
        {
            files.erase(address.id);
        }
    }

    enum class admission
    {
        demand,
        prefetch,
        pin
    };

    // One list node per tracked page. Splicing a page between queues keeps its iterator valid.
    void put(generation& g, std::uint64_t number, const page_data& data, admission mode)
    {
        auto it = g.pages.find(number);
        if (it == g.pages.end())
        {
            // Prepare both nodes before linking them. An allocation failure must leave the queues
            // and the directory in agreement.
            queue node{{g.id, number}};
            it = g.pages.emplace(number, entry{{}, node.begin()}).first;
            history.splice(history.begin(), node);
            if (mode == admission::demand)
            {
                if (history.size() > slots)
                {
                    evict(history);
                }
                return;
            }
        }
        auto& e = it->second;
        if (!e.data)
        {
            if (pins.size() == slots)
            {
                return;
            }
            if (pins.size() + lru.size() == slots)
            {
                evict(lru);
                ++counters.evictions;
            }
            lru.splice(lru.begin(), history, e.position);
            e.data = data;
            if (mode == admission::demand)
            {
                ++counters.promotions;
            }
        }
        if (!e.pinned)
        {
            const auto pin = mode == admission::pin;
            auto& target = pin ? pins : lru;
            target.splice(target.begin(), lru, e.position);
            e.pinned = pin;
        }
    }

    // A first touch adds a history entry only. Recheck under the mutex
    // after the loader runs: a concurrent reader or pin may now require
    // real page data. In that case the caller takes the normal split path.
    bool record_first_pass(const std::shared_ptr<generation>& token, std::uint64_t first, std::size_t count)
    {
        if (!automatic || !slots || !token)
        {
            return true;
        }
        const std::scoped_lock lock(mutex);
        if (!token->current)
        {
            return true;
        }
        const auto it = token->pages.lower_bound(first);
        if (it != token->pages.end() && it->first < first + count)
        {
            return false;
        }
        for (std::size_t i = 0; i < count; ++i)
        {
            put(*token, first + i, {}, admission::demand);
        }
        return true;
    }

    // Check both before I/O and before installing, since a different selection can be pinned while
    // the reader runs. Pins already inside the range only need one slot each.
    void check_room(const generation& g, selection range) const
    {
        std::size_t available = slots - pins.size();
        for (auto it = g.pages.lower_bound(range.first); it != g.pages.end() && it->first < range.end; ++it)
        {
            available += it->second.pinned;
        }
        require(range.end - range.first <= available, errc::no_space, "file selection exceeds unpinned cache space");
    }

    // Neither the checksum provider nor a storage device runs under mutex.
    // Default to second-touch admission. The opt-in verified file policy
    // can also learn an isolated small miss from the authoritative loader.
    void load(
        const file& source,
        const std::shared_ptr<generation>& token,
        std::uint64_t first,
        std::span<page_data> pages,
        bool manual,
        bool single = false
    )
    {
        if (!tier || (!source.page_checksum && !source.verified_reads) || !token)
        {
            fill(source, first, pages);
            return;
        }
        const auto state = tier->stats();
        const bool random = automatic && state.random_fills && !source.page_checksum;
        if (!state.enabled || (random && !manual && !single))
        {
            fill(source, first, pages);
            return;
        }
        const auto owner = "file/" + std::to_string(source.id) + "/" + std::to_string(source.version) + "/"
                           + std::to_string(source.size);
        std::string epoch;
        bool stream = false;
        const bool count = automatic && !manual && single && source.demand && !pages.front();
        std::vector<bool> admit(pages.size(), manual);
        {
            const std::scoped_lock lock(mutex);
            if (token->current)
            {
                epoch = attachment;
                // Count before looking up the volatile proof. A cold miss
                // has no record probe but still required a backing read.
                eligible += count;
                stream = random && !manual && adjacent(source.id, first);
                for (std::size_t i = 0; automatic && i < pages.size(); ++i)
                {
                    admit[i] = manual || token->pages.contains(first + i);
                }
            }
        }
        if (epoch.empty())
        {
            fill(source, first, pages);
            return;
        }
        const auto capacity = state.slots;
        auto slot = [&](std::uint64_t number) { return file_slot(source.id, number, capacity); };
        std::vector<record_cache::cache_key> promote;
        for (std::size_t i = 0; i < pages.size(); ++i)
        {
            if (pages[i])
            {
                continue;
            }
            const auto number = first + i;
            std::optional<std::uint32_t> expected;
            std::optional<proof> candidate;
            if (source.page_checksum)
            {
                expected = source.page_checksum(number);
            }
            else
            {
                const std::scoped_lock lock(mutex);
                auto it = proofs.find(slot(number));
                const bool same = attachment == epoch && it != proofs.end() && it->second.matches(source);
                if (same && it->second.page == number)
                {
                    expected = it->second.crc;
                }
                else if (
                    count && source.mapped && attachment == epoch && it != proofs.end() && it->second.published
                    && it->second.id == source.id && it->second.page == number
                )
                {
                    candidate = it->second;
                }
                if (random && !manual)
                {
                    // A cold page can occupy an empty or retired slot. A
                    // conflict within this snapshot requires another touch
                    // in RAM history. Replaying a permutation larger than
                    // the tier cannot evict its entire preceding pass.
                    admit[i] = !stream && (admit[i] || !same || expected);
                }
            }
            record_cache::cache_key key{owner, epoch, number, 1, expected.value_or(0)};
            if (candidate && source.mapped(number, candidate->version_or_lba, candidate->size_or_generation))
            {
                expected = candidate->crc;
                key.owner = published_owner(source.id, candidate->version_or_lba, candidate->size_or_generation);
                key.checksum = *expected;
                key.slot = slot(number);
            }
            if (random)
            {
                // One replacement decision for both the trusted proof and
                // its record. Independent hashes waste a second slot.
                key.slot = slot(number);
            }
            if (expected)
            {
                if (auto data = tier->get(key))
                {
                    data->resize(std::min<std::uint64_t>(page_size, source.size - number * page_size));
                    pages[i] = std::make_shared<const byte_buffer>(std::move(*data));
                    if (count)
                    {
                        const std::scoped_lock lock(mutex);
                        ++eligible_hits;
                    }
                    continue;
                }
            }
            if (admit[i])
            {
                // A repaired or new read fill uses ordinary snapshot identity.
                if (candidate)
                {
                    key.owner = owner;
                    key.slot = random ? slot(number) : UINT64_MAX;
                }
                promote.push_back(std::move(key));
            }
        }
        fill(source, first, pages);
        for (auto& key : promote)
        {
            const auto& page = *pages[key.lba - first];
            std::array<std::uint8_t, page_size> padded{};
            std::copy(page.begin(), page.end(), padded.begin());
            auto sum = crc32c(padded);
            if (!source.page_checksum)
            {
                const std::scoped_lock lock(mutex);
                if (!token->current || epoch != attachment)
                {
                    continue;
                }
                key.checksum = sum;
                proofs.insert_or_assign(slot(key.lba), proof{source.id, source.version, source.size, key.lba, sum});
            }
            require(sum == key.checksum, errc::corrupt, "snapshot checksum mismatch on promotion");
            tier->put(key, padded);
        }
    }

    void warm(const file& source, selection range, admission mode)
    {
        const access use(*this, source);
        require(static_cast<bool>(use.token), errc::invalid, "cannot cache an older file version");
        if (range.first == range.end)
        {
            return;
        }
        require(range.end - range.first <= slots, errc::no_space, "file selection exceeds cache capacity");
        auto& g = *use.token;
        std::vector<page_data> pages;
        {
            const std::scoped_lock lock(mutex);
            check_room(g, range);
            pages.resize(range.end - range.first);
            for (auto it = g.pages.lower_bound(range.first); it != g.pages.end() && it->first < range.end; ++it)
            {
                pages[it->first - range.first] = it->second.data;
            }
        }
        load(source, use.token, range.first, pages, true);
        const std::scoped_lock lock(mutex);
        require(g.current, errc::unavailable, "file invalidated during cache fill");
        check_room(g, range);
        // Protect existing pages in the selection from eviction by its own misses.
        for (auto it = g.pages.lower_bound(range.first); it != g.pages.end() && it->first < range.end; ++it)
        {
            const auto& e = it->second;
            if (e.data && !e.pinned)
            {
                lru.splice(lru.begin(), lru, e.position);
            }
        }
        for (std::size_t i = 0; i < pages.size(); ++i)
        {
            put(g, range.first + i, pages[i], mode);
        }
    }
};

file_cache::file_cache(std::size_t capacity_bytes, bool automatic, std::shared_ptr<record_cache> tier)
    : impl_(std::make_unique<implementation>(capacity_bytes, automatic, std::move(tier)))
{
}

file_cache::~file_cache() = default;

bool file_cache::may_hit(std::uint64_t id, std::uint64_t number) const
{
    auto& cache = *impl_;
    // Keep record/device locks outside the file cache lock. A matching
    // published-write proof is a candidate even across file versions.
    const auto slots = cache.tier ? cache.tier->stats().slots : 0;
    const std::scoped_lock lock(cache.mutex);
    if (const auto it = cache.files.find(id); it != cache.files.end())
    {
        const auto& pages = it->second->pages;
        if (const auto page = pages.find(number); page != pages.end() && page->second.data)
        {
            return true;
        }
    }
    if (!slots)
    {
        return false;
    }
    const auto proof = cache.proofs.find(file_slot(id, number, slots));
    return proof != cache.proofs.end() && proof->second.id == id && proof->second.page == number;
}

byte_buffer file_cache::read(const file& source, std::uint64_t offset, std::size_t length)
{
    const auto range = select_pages(source, offset, length);
    auto& cache = *impl_;
    const implementation::access use(cache, source);
    byte_buffer result;
    for (auto first = range.first; first < range.end;)
    {
        const auto count = std::min<std::uint64_t>(range.end - first, batch_pages);
        std::vector<page_data> pages(count);
        std::size_t hits = 0;
        {
            const std::scoped_lock lock(cache.mutex);
            if (use.token && use.token->current)
            {
                auto& map = use.token->pages;
                for (auto it = map.lower_bound(first); it != map.end() && it->first < first + count; ++it)
                {
                    const auto& e = it->second;
                    pages[it->first - first] = e.data;
                    hits += static_cast<bool>(e.data);
                    if (e.data && !e.pinned)
                    {
                        cache.lru.splice(cache.lru.begin(), cache.lru, e.position);
                    }
                }
            }
            cache.counters.hits += hits;
            cache.counters.misses += count - hits;
        }
        // A full, page-aligned cold batch can go straight to the caller.
        // Preserve the ordinary lookup path for manual and clean-tier hits.
        if (!hits && count > 1 && count * page_size == length && offset % page_size == 0
            && (!cache.tier || (cache.automatic && !source.page_checksum && cache.tier->stats().random_fills)))
        {
            auto data = load_run(source, first, count);
            if (cache.record_first_pass(use.token, first, count))
            {
                return data;
            }
            split_run(pages, std::move(data));
        }
        else
        {
            cache.load(source, use.token, first, pages, false, range.end - range.first == 1);
        }
        result.resize(length);
        for (std::size_t i = 0; i < count; ++i)
        {
            const auto start = (first + i) * page_size;
            const auto from = std::max(offset, start);
            const auto to = std::min(offset + length, start + pages[i]->size());
            const auto part = std::span(*pages[i]).subspan(from - start, to - from);
            std::copy(part.begin(), part.end(), result.data() + (from - offset));
        }
        if (hits != count && cache.automatic && cache.slots && use.token)
        {
            const std::scoped_lock lock(cache.mutex);
            if (use.token->current)
            {
                for (std::size_t i = 0; i < count; ++i)
                {
                    cache.put(*use.token, first + i, pages[i], implementation::admission::demand);
                }
            }
        }
        first += count;
    }
    return result;
}

void file_cache::prefetch(const file& source, std::uint64_t offset, std::optional<std::uint64_t> length)
{
    impl_->warm(source, select_pages(source, offset, length), implementation::admission::prefetch);
}

void file_cache::pin(const file& source, std::uint64_t offset, std::optional<std::uint64_t> length)
{
    impl_->warm(source, select_pages(source, offset, length), implementation::admission::pin);
}

void file_cache::unpin(const file& source, std::uint64_t offset, std::optional<std::uint64_t> length)
{
    const auto range = select_pages(source, offset, length);
    const implementation::access use(*impl_, source);
    if (!use.token)
    {
        return; // a delayed release of an older snapshot cannot affect a newer pin
    }
    const std::scoped_lock lock(impl_->mutex);
    auto& map = use.token->pages;
    for (auto it = map.lower_bound(range.first); it != map.end() && it->first < range.end; ++it)
    {
        auto& e = it->second;
        if (e.pinned)
        {
            impl_->lru.splice(impl_->lru.begin(), impl_->pins, e.position);
            e.pinned = false;
        }
    }
}

void file_cache::remember_write(
    std::uint64_t id,
    std::uint64_t number,
    std::uint64_t lba,
    std::uint64_t generation,
    std::span<const std::uint8_t> bytes
)
{
    const auto state = impl_->tier->stats();
    if (!state.enabled)
    {
        return;
    }
    const auto slot = file_slot(id, number, state.slots);
    record_cache::cache_key key{published_owner(id, lba, generation), {}, number, 1, crc32c(bytes), slot};
    {
        const std::scoped_lock lock(impl_->mutex);
        key.attachment = impl_->attachment;
        impl_->proofs.insert_or_assign(slot, implementation::proof{id, lba, generation, number, key.checksum, true});
    }
    // The immutable owner and trusted CRC also cover concurrent slot
    // replacement. A failed or torn copy can only turn a probe into a miss.
    impl_->tier->put(key, bytes);
}

void file_cache::retire(std::uint64_t id)
{
    const std::scoped_lock lock(impl_->mutex);
    impl_->drop(id);
}

void file_cache::invalidate(std::uint64_t id)
{
    const std::scoped_lock lock(impl_->mutex);
    if (impl_->tier)
    {
        impl_->attachment = random_uuid();
        impl_->proofs.clear();
        impl_->seen = 0;
    }
    impl_->drop(id);
}

void file_cache::clear()
{
    const std::scoped_lock lock(impl_->mutex);
    if (impl_->tier)
    {
        impl_->attachment = random_uuid();
        impl_->proofs.clear();
        impl_->seen = 0;
    }
    while (!impl_->files.empty())
    {
        impl_->drop(impl_->files.begin()->first);
    }
}

file_cache::tier_statistics file_cache::tier_stats() const
{
    if (!impl_->tier)
    {
        return {};
    }
    tier_statistics out;
    {
        const std::scoped_lock lock(impl_->mutex);
        out.eligible = impl_->eligible;
        out.eligible_hits = impl_->eligible_hits;
    }
    // Never nest file-cache and device locks. A mount serializes the
    // entire snapshot with its ordinary maintenance guard.
    const auto external = impl_->tier->stats();
    out.enabled = external.enabled;
    out.slots = external.slots;
    out.hits = external.hits;
    out.misses = external.misses;
    out.writes = external.writes;
    out.errors = external.errors;
    out.corrupt = external.corrupt;
    return out;
}

file_cache::statistics file_cache::stats() const
{
    const std::scoped_lock lock(impl_->mutex);
    auto result = impl_->counters;
    result.capacity_bytes = impl_->slots * page_size;
    result.pinned_bytes = impl_->pins.size() * page_size;
    result.resident_bytes = result.pinned_bytes + impl_->lru.size() * page_size;
    result.history_pages = impl_->history.size();
    return result;
}
} // namespace tau::shora
