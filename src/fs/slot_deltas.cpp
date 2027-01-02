#include <tau/shora/fs/shora_fs.hpp>

#include <algorithm>

namespace tau::shora
{
namespace
{
constexpr unsigned group = 17;

void valid(bool ok)
{
    require(ok, errc::corrupt, "invalid logged slot delta");
}
} // namespace

// A root is at most 512 directory pointers. Clone a directory and
// one 4 KiB chunk on their first mutation by this installation.
struct shora_fs::slot_table
{
    using chunk = std::array<paged_index::index_pair, 64>;
    using directory = std::array<std::shared_ptr<chunk>, 256>;
    std::vector<std::shared_ptr<directory>> roots;
    std::uint32_t length = 0;

    template <class T>
    static T& writable(std::shared_ptr<T>& ptr)
    {
        if (!ptr)
        {
            ptr = std::make_shared<T>();
        }
        else if (ptr.use_count() > 1)
        {
            ptr = std::make_shared<T>(*ptr);
        }
        return *ptr;
    }

    void put(std::uint32_t slot, const paged_index::index_pair& pair)
    {
        auto& dir = writable(roots[slot / 16384]);
        writable(dir[slot / 64 % 256])[slot % 64] = pair;
    }

    const paged_index::index_pair& get(std::uint32_t slot) const
    {
        valid(slot < length);
        return (*(*roots[slot / 16384])[slot / 64 % 256])[slot % 64];
    }
};

std::uint64_t shora_fs::stored_keys() const
{
    return 2ULL * (delta_slots_ ? std::uint64_t{delta_base_} + delta_slots_ : high_);
}

// Dense physical keys in both representations. Leave every current
// page live through a complete fold and still have a spare path.
bool shora_fs::delta_room(std::uint32_t extra) const
{
    const auto total = stored_keys() / 2 + extra;
    const auto logical = std::uint64_t{high_} + extra;
    if (logical > 1U << 23 || total > limit_
        || std::uint64_t{delta_slots_} + extra > (extra ? delta_limit_ : 12U << 20))
    {
        return false;
    }
    const auto stats = array_.index_stats(index_);
    const auto pages = [&](std::uint64_t slots)
    {
        std::uint64_t count = 0;
        auto keys = 2 * slots;
        for (unsigned level = 0; level <= stats.height; ++level)
        {
            keys = (keys + 63) / 64;
            count += keys;
        }
        return count;
    };
    return pages(total) + pages(logical) + stats.height + 1 <= stats.total_pages;
}

// Keep the original pairs for logical verification. Only the dense
// suffix crosses the native ticket boundary.
void shora_fs::edit::pack_deltas()
{
    valid(!encoded && !fs.fold_);
    encoded = true;
    const auto start = fs.stored_keys();
    const auto groups = (modified.size() + group - 2) / (group - 1);
    deltas.reserve(groups * group * 2);
    // A funded ordinary edit may need extra directory keys. Widen
    // only this checkpoint-only file ticket, never journal replay.
    auto& install = fs.array_.store_.install_;
    if (!install.file && groups * group * 2 > paged_index::max_deferred_changes)
    {
        valid(fs.array_.checkpoint_only_ && changes.size() <= paged_index::max_deferred_changes);
        install.file = fs.array_.index(fs.index_).tree.get();
        widened = true;
    }
    auto it = modified.begin();
    const auto append = [&](const auto& value) { deltas.push_back({start + deltas.size(), value}); };
    while (it != modified.end())
    {
        auto first = it;
        encoder ids;
        for (unsigned i = 1; i < group; ++i)
        {
            ids.u32(it == modified.end() ? none : (it++)->first);
        }
        for (unsigned half = 0; half < 2; ++half)
        {
            paged_index::index_payload block{};
            std::ranges::copy(std::span(ids.bytes).subspan(half * 32ULL, 32), block.begin());
            append(block);
        }
        for (unsigned i = 1; i < group; ++i)
        {
            if (first == it)
            {
                append(paged_index::index_payload{});
                append(paged_index::index_payload{});
            }
            else
            {
                const auto pos = (first++)->second;
                append(changes.at(pos).value);
                append(changes.at(pos + 1).value);
            }
        }
    }
}

// Removal needs no tombstone. Reachability determines ownership.
// Trim only the free suffix, including old free slots below this edit.
void shora_fs::edit::seal_deltas()
{
    previous_delta = fs.delta_slots_;
    if (!previous_delta)
    {
        fs.delta_base_ = fs.high_;
    }
    fs.delta_slots_ += static_cast<std::uint32_t>(deltas.size() / 2);
    if (!released.empty() && high && std::ranges::find(released, high - 1) != released.end())
    {
        std::ranges::sort(released);
        while (trimmed < high)
        {
            const auto slot = high - trimmed - 1;
            const bool was_free = slot < cursor && (fs.free_.words[slot / 64] & (1ULL << (slot % 64)));
            if (!was_free && !std::ranges::binary_search(released, slot))
            {
                break;
            }
            ++trimmed;
        }
    }
}

// Build only from the certified root. During installation the old
// table stays immutable in the borrowed reader until retirement.
void shora_fs::load_deltas(std::uint32_t start)
{
    valid(delta_slots_ && delta_slots_ % group == 0 && delta_base_ <= (1U << 23) && delta_room(0));
    auto next = delta_table_ ? std::make_shared<slot_table>(*delta_table_) : std::make_shared<slot_table>();
    const auto old = std::min(high_, delta_table_ ? next->length : delta_base_);
    valid(start <= delta_slots_ && (!start || delta_table_));
    next->length = high_;
    next->roots.resize((high_ + 16383) / 16384);
    std::vector<bool> filled(high_ - old);
    stripe_array::pair_scan scan{transaction_, (stored_keys() + 63) / 64};
    scan.sequential = stripe_array::pair_scan::last_leaf{};
    const auto stored = [&](std::uint32_t pos)
    {
        if (!(pos % 32768))
        {
            array_.store_.install_.check();
            std::vector<change> keys;
            for (auto i = pos; i < pos + 32768 && i * 2ULL < stored_keys(); i += 32)
            {
                keys.push_back({i * 2ULL, {}});
            }
            array_.index(index_).tree->prefetch(keys);
        }
        return require_value(array_.scan_index_pair(index_, 2ULL * pos, scan), errc::corrupt, "missing delta pair");
    };
    if (!delta_table_)
    {
        for (std::uint32_t i = 0; i < old; ++i)
        {
            next->put(i, stored(i));
        }
    }
    for (auto offset = start; offset < delta_slots_; offset += group)
    {
        const auto at = delta_base_ + offset;
        const auto ids = stored(at);
        bool padding = false;
        for (unsigned i = 0; i < group - 1; ++i)
        {
            decoder d{std::span(ids[i / 8]).subspan(4ULL * (i % 8))};
            const auto slot = d.u32();
            const auto pair = stored(at + i + 1);
            if (slot == none)
            {
                valid(i && pair == paged_index::index_pair{});
                padding = true;
                continue;
            }
            valid(!padding && slot < (1U << 23));
            if (slot >= high_)
            {
                continue; // Superseded by a smaller logical high water.
            }
            next->put(slot, pair);
            if (slot >= old)
            {
                filled[slot - old] = true;
            }
        }
    }
    valid(std::ranges::find(filled, false) == filled.end());
    delta_table_ = std::move(next);
}

paged_index::index_pair shora_fs::slot_pair(std::uint32_t slot, stripe_array::pair_scan* scan) const
{
    if (delta_table_)
    {
        return delta_table_->get(slot);
    }
    const auto key = std::uint64_t{slot} * 2;
    return require_value(
        scan ? array_.scan_index_pair(index_, key, *scan) : array_.index_get_pair(index_, key),
        errc::corrupt,
        "missing slot"
    );
}

void shora_fs::fold_deltas(bool sliced)
{
    if (!delta_slots_)
    {
        return;
    }
    valid(delta_table_ && delta_table_->length == high_ && log_points_ && version_ == 3);
    const auto saved = std::exchange(delta_slots_, 0);
    const auto flat = context(version_, next_, head_, high_, high_ - free_.size(), {});
    delta_slots_ = saved;
    const auto read = [this](std::uint32_t slot) { return delta_table_->get(slot); };
    if (!array_.fold_logged_index(index_, lease_, fold_, high_, read, flat, sliced))
    {
        return;
    }
    delta_base_ = delta_slots_ = 0;
    valid(array_.index_context(index_) == flat && array_.index_stats(index_).entries == stored_keys());
    ++transaction_;
    delta_table_.reset();
}
} // namespace tau::shora
