#include <tau/shora/fs/dirty_set.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <iterator>
#include <tuple>

namespace tau::shora
{
namespace
{
using key = dirty_set::key;
using page = dirty_set::page;
using interval = dirty_set::interval;

std::uint64_t deadline(std::uint64_t start, std::uint64_t delay)
{
    return start + std::min(delay, UINT64_MAX - start);
}

interval rounded(key start, std::uint64_t length)
{
    constexpr auto mask = dirty_set::page_size - 1;
    require(start.ino && start.offset < INT64_MAX && length, errc::invalid, "invalid dirty pin range");
    if (length == UINT64_MAX)
    {
        return {start.ino, start.offset & ~mask, UINT64_MAX};
    }
    require(length <= INT64_MAX - start.offset, errc::bounds, "dirty pin past file limit");
    return {start.ino, start.offset & ~mask, (start.offset + length + mask) & ~mask};
}

struct summary
{
    std::uint64_t due = UINT64_MAX;
    std::uint32_t count = 0;
    std::uint32_t cold = 0;
    std::uint32_t twice = 0;

    bool operator==(const summary&) const = default;

    summary operator+(summary other) const
    {
        return {std::min(due, other.due), count + other.count, cold + other.cold, twice + other.twice};
    }
};
} // namespace

struct dirty_set::implementation
{
    // A slot stays put across AVL rotations. This lets us also walk the
    // oldest live prefix without storing a second tree or stale versions.
    using slot = std::uint32_t;

    struct node
    {
        page value{};
        summary total;
        std::array<slot, 2> child{};
        slot parent = 0;
        slot collision = 0;
        slot prev = 0;
        slot next = 0;
        int height = 0;
    };

    // Fixed chains share the AVL slots. No allocation after admission,
    // including when a replayed page is replaced for the first time.
    std::vector<slot> buckets;
    std::size_t live = 0;
    bool replay = false;

    slot& bucket(key id)
    {
        auto mixed = (id.ino * 0x9e3779b97f4a7c15ULL + id.offset / page_size) * 0xbf58476d1ce4e5b9ULL;
        return buckets[(mixed ^ (mixed >> 32)) & (buckets.size() - 1)];
    }

    policy options;
    std::size_t capacity;
    std::vector<node> nodes;
    slot root = 0;
    slot spare = 0;
    std::vector<interval> pins;
    std::size_t pinned_count = 0;
    std::uint64_t latest = 0;
    bool cleaning = false;

    implementation(std::size_t limit, const policy& p)
        : options(p)
        , capacity(limit)
    {
        require(limit && limit < UINT32_MAX, errc::invalid, "invalid dirty page limit");
        require(p.decay_ms && p.promote_rewrites, errc::invalid, "invalid rewrite decay or promotion");
        require(
            p.low_percent < p.high_percent && p.high_percent <= p.critical_percent && p.critical_percent <= 100,
            errc::invalid,
            "invalid write-back watermarks"
        );
        require(
            p.batch_pages && p.stripe_pages && p.ticket_pages && p.prefix_pages,
            errc::invalid,
            "empty write-back geometry"
        );
        buckets.resize(std::bit_ceil(limit));
        nodes.reserve(limit + 1);
        nodes.emplace_back(); // empty subtree and sentinel for the LSN list
    }

    summary single(const page& p) const
    {
        if (p.hot)
        {
            return {
                std::min(deadline(p.first_ms, options.max_age_ms), deadline(p.last_ms, options.idle_ms)),
                1,
                0,
                p.rewrites == 1
            };
        }
        return {deadline(p.first_ms, options.batch_ms), 1, 1};
    }

    page snapshot(slot i, std::uint64_t now) const
    {
        auto p = nodes[i].value;
        if (!p.rewrites)
        {
            return p;
        }
        // Anchor decay at first dirty so even a continuous stream ages.
        // A lookup or copy never moves the start of a decay interval.
        auto period = [&](std::uint64_t time) { return (time - std::min(time, p.first_ms)) / options.decay_ms; };
        auto periods = period(std::max(now, p.last_ms)) - period(p.last_ms);
        p.rewrites = periods < 32 ? p.rewrites >> periods : 0;
        return p;
    }

    slot lookup(key id)
    {
        auto i = bucket(id);
        while (i && nodes[i].value.id != id)
        {
            i = nodes[i].collision;
        }
        return i;
    }

    void changed(slot i)
    {
        while (i)
        {
            auto& n = nodes[i];
            auto total = nodes[n.child[0]].total + single(n.value) + nodes[n.child[1]].total;
            if (total == n.total)
            {
                break;
            }
            n.total = total;
            i = n.parent;
        }
    }

    void refresh(slot i)
    {
        auto& n = nodes[i];
        for (auto child : n.child)
        {
            if (child)
            {
                nodes[child].parent = i;
            }
        }
        const auto& left = nodes[n.child[0]];
        const auto& right = nodes[n.child[1]];
        n.total = left.total + single(n.value) + right.total;
        n.height = 1 + std::max(left.height, right.height);
    }

    using entry = std::pair<key, slot>;

    slot build(std::span<const entry> sorted)
    {
        if (sorted.empty())
        {
            return 0;
        }
        const auto mid = sorted.size() / 2;
        const auto i = sorted[mid].second;
        nodes[i].child = {build(sorted.first(mid)), build(sorted.subspan(mid + 1))};
        refresh(i);
        return i;
    }

    void finish()
    {
        if (replay)
        {
            std::vector<entry> order;
            order.reserve(live);
            for (auto i = nodes[0].next; i; i = nodes[i].next)
            {
                order.emplace_back(nodes[i].value.id, i);
            }
            replay = false;
            std::ranges::sort(order);
            root = build(order);
            nodes[root].parent = 0;
        }
    }

    slot rotate(slot i, unsigned side)
    {
        auto top = nodes[i].child[side];
        nodes[i].child[side] = nodes[top].child[1 - side];
        nodes[top].child[1 - side] = i;
        refresh(i);
        refresh(top);
        return top;
    }

    slot balance(slot i)
    {
        auto& children = nodes[i].child;
        auto difference = nodes[children[1]].height - nodes[children[0]].height;
        if (difference >= -1 && difference <= 1)
        {
            refresh(i);
            return i;
        }
        unsigned side = difference > 0;
        auto& heavy = children[side];
        const auto& grandchildren = nodes[heavy].child;
        if (nodes[grandchildren[side]].height < nodes[grandchildren[1 - side]].height)
        {
            heavy = rotate(heavy, 1 - side);
        }
        return rotate(i, side);
    }

    // Install, refresh or remove a slot. Move the successor's links on
    // deletion so its position in the log order is unchanged.
    slot edit(slot i, slot target, bool remove)
    {
        if (!i)
        {
            refresh(target);
            return target;
        }
        auto& children = nodes[i].child;
        if (i != target)
        {
            auto& branch = children[nodes[target].value.id > nodes[i].value.id];
            branch = edit(branch, target, remove);
        }
        else if (remove)
        {
            if (!children[0] || !children[1])
            {
                return children[0] ? children[0] : children[1];
            }
            auto successor = children[1];
            while (nodes[successor].child[0])
            {
                successor = nodes[successor].child[0];
            }
            nodes[successor].child = {children[0], edit(children[1], successor, true)};
            return balance(successor);
        }
        return balance(i);
    }

    void unlink(slot i)
    {
        const auto& n = nodes[i];
        nodes[n.prev].next = n.next;
        nodes[n.next].prev = n.prev;
    }

    void append(slot i, std::uint64_t lsn)
    {
        require(lsn && lsn >= latest && lsn > nodes[i].value.lsn, errc::invalid, "out of order dirty LSN");
        if (nodes[i].value.lsn)
        {
            unlink(i);
        }
        auto& n = nodes[i];
        n.prev = nodes[0].prev;
        n.next = 0;
        nodes[n.prev].next = i;
        nodes[0].prev = i;
        n.value.lsn = latest = lsn;
    }

    // A pin covering a large sparse file must not visit every dirty
    // page. Only the two boundary paths descend into partial subtrees.
    static constexpr key end{UINT64_MAX, UINT64_MAX};

    summary range(slot i, key first, key last) const
    {
        if (!i || (first == key{} && last == end))
        {
            return nodes[i].total;
        }
        const auto& n = nodes[i];
        if (n.value.id < first)
        {
            return range(n.child[1], first, last);
        }
        if (n.value.id >= last)
        {
            return range(n.child[0], first, last);
        }
        return range(n.child[0], first, end) + single(n.value) + range(n.child[1], {}, last);
    }

    summary unpinned(std::span<const interval> table) const
    {
        summary result;
        key from{};
        for (auto p : table)
        {
            result = result + range(root, from, {p.ino, p.begin});
            from = {p.ino, p.end};
        }
        return result + range(root, from, end);
    }

    void change(interval target, bool add)
    {
        // Build the canonical result before checking either limit. A
        // failed split or quota check leaves the old policy intact.
        std::vector<interval> next;
        next.reserve(pins.size() + 1);
        for (auto p : pins)
        {
            if (p.ino != target.ino || p.end < target.begin || target.end < p.begin)
            {
                next.push_back(p);
            }
            else if (add)
            {
                target.begin = std::min(target.begin, p.begin);
                target.end = std::max(target.end, p.end);
            }
            else
            {
                if (p.begin < target.begin)
                {
                    next.push_back({p.ino, p.begin, target.begin});
                }
                if (target.end < p.end)
                {
                    next.push_back({p.ino, target.end, p.end});
                }
            }
        }
        if (add)
        {
            next.insert(std::lower_bound(next.begin(), next.end(), target), target);
        }
        require(next.size() <= options.pin_intervals, errc::no_space, "dirty pin table full");
        auto covered = nodes[root].total.count - unpinned(next).count;
        require(covered <= options.pinned_pages, errc::no_space, "dirty pin quota exceeded");
        pins.swap(next);
        pinned_count = covered;
    }
};

dirty_set::dirty_set(std::size_t capacity)
    : dirty_set(capacity, {})
{
}

dirty_set::dirty_set(std::size_t capacity, const policy& options)
    : impl_(std::make_unique<implementation>(capacity, options))
{
}

dirty_set::~dirty_set() = default;

void dirty_set::begin_replay()
{
    require(!size() && impl_->pins.empty(), errc::invalid, "dirty replay needs an empty table");
    impl_->replay = true;
}

void dirty_set::finish_replay()
{
    impl_->finish();
}

std::size_t dirty_set::size() const
{
    return impl_->live;
}

std::uint32_t dirty_set::slot_for(key id) const
{
    return impl_->lookup(id);
}

std::size_t dirty_set::hot_pages() const
{
    impl_->finish();
    return size() - impl_->nodes[impl_->root].total.cold;
}

std::size_t dirty_set::pinned_pages() const
{
    return impl_->pinned_count;
}

std::pair<std::size_t, std::size_t> dirty_set::counts(std::uint64_t ino, std::uint64_t first, std::uint64_t end) const
{
    impl_->finish();
    const auto total = impl_->range(impl_->root, {ino, first}, {ino, end});
    return {total.count, total.count - total.cold};
}

std::optional<page> dirty_set::find(key id, std::uint64_t now_ms) const
{
    auto i = impl_->lookup(id);
    if (!i)
    {
        return {};
    }
    return impl_->snapshot(i, now_ms);
}

std::uint32_t dirty_set::write(
    key id,
    std::uint64_t lsn,
    std::uint64_t now_ms,
    std::optional<std::uint64_t> first_ms,
    std::uint32_t hint
)
{
    auto& s = *impl_;
    require(id.ino && id.offset < INT64_MAX && !(id.offset % page_size), errc::invalid, "invalid dirty page");
    require(lsn && lsn >= s.latest, errc::invalid, "out of order dirty write");
    auto i = hint && hint < s.nodes.size() && s.nodes[hint].value.id == id ? hint : s.lookup(id);
    const bool replacing = i != 0;
    page p{id, lsn, lsn, first_ms.value_or(now_ms), now_ms};
    if (i)
    {
        auto old = s.snapshot(i, now_ms);
        p.first_ms = old.first_ms;
        p.rewrites = old.rewrites;
        if (now_ms >= old.last_ms && now_ms - old.last_ms <= s.options.promote_ms && p.rewrites < UINT32_MAX)
        {
            ++p.rewrites;
        }
        // A low score delays promotion. Once promoted, retain the page
        // until an idle gap or the absolute write-back deadline.
        bool active = old.hot && now_ms >= old.last_ms && now_ms - old.last_ms < s.options.idle_ms;
        p.hot = s.options.retain_hot && (active || p.rewrites >= s.options.promote_rewrites);
    }
    else
    {
        require(size() < s.capacity, errc::no_space, "dirty page index full");
        bool covered = pinned(id);
        require(!covered || s.pinned_count < s.options.pinned_pages, errc::no_space, "dirty pin quota exceeded");
        if (s.spare)
        {
            i = s.spare;
            s.spare = s.nodes[i].next;
            s.nodes[i] = {};
        }
        else
        {
            i = static_cast<implementation::slot>(s.nodes.size());
            s.nodes.emplace_back();
        }
        auto& head = s.bucket(id);
        s.nodes[i].collision = head;
        head = i;
        ++s.live;
        s.pinned_count += covered;
    }
    s.append(i, lsn);
    auto& old = s.nodes[i].value;
    const bool changed = replacing && !s.replay && s.single(old) != s.single(p);
    old = p;
    if (!s.replay && !replacing)
    {
        s.root = s.edit(s.root, i, false);
        s.nodes[s.root].parent = 0;
    }
    else if (changed)
    {
        s.changed(i);
    }
    return i;
}

std::uint32_t dirty_set::restore(const page& value)
{
    auto& s = *impl_;
    require(value.user_lsn && value.user_lsn <= value.lsn && !s.lookup(value.id), errc::invalid, "bad dirty copy");
    const auto i = write(value.id, value.lsn, value.last_ms, value.first_ms);
    s.nodes[i].value = value;
    if (!s.replay)
    {
        s.changed(i);
    }
    return i;
}

bool dirty_set::carry(key id, std::uint64_t source_lsn, std::uint64_t copy_lsn)
{
    auto i = impl_->lookup(id);
    if (!i || impl_->nodes[i].value.lsn != source_lsn)
    {
        return false;
    }
    impl_->append(i, copy_lsn);
    return true;
}

bool dirty_set::erase(key id, std::uint64_t source_lsn)
{
    auto& s = *impl_;
    auto i = s.lookup(id);
    if (!i || s.nodes[i].value.lsn != source_lsn)
    {
        return false;
    }
    s.pinned_count -= pinned(id);
    s.unlink(i);
    auto* link = &s.bucket(id);
    while (*link != i)
    {
        link = &s.nodes[*link].collision;
    }
    *link = s.nodes[i].collision;
    --s.live;
    if (!s.replay)
    {
        s.root = s.edit(s.root, i, true);
        s.nodes[s.root].parent = 0;
    }
    s.nodes[i].value = {};
    s.nodes[i].next = s.spare;
    s.spare = i;
    return true;
}

void dirty_set::pin(key start, std::uint64_t length)
{
    impl_->finish();
    impl_->change(rounded(start, length), true);
}

void dirty_set::unpin(key start, std::uint64_t length)
{
    impl_->finish();
    impl_->change(rounded(start, length), false);
}

bool dirty_set::pinned(key id) const
{
    const auto& table = impl_->pins;
    auto it = std::upper_bound(table.begin(), table.end(), interval{id.ino, id.offset, UINT64_MAX});
    return it != table.begin() && std::prev(it)->ino == id.ino && std::prev(it)->end > id.offset;
}

std::span<const interval> dirty_set::pins() const
{
    return impl_->pins;
}

dirty_set::readiness dirty_set::service(const request& turn, std::size_t cold_pages)
{
    impl_->finish();
    auto& s = *impl_;
    const auto& p = s.options;
    const auto pressure = std::max(turn.ring_percent, turn.reserved_percent);
    require(pressure <= 100 && turn.tail_pages < p.stripe_pages, errc::invalid, "invalid write-back request");
    if (pressure <= p.low_percent)
    {
        s.cleaning = false;
    }
    const bool cleaning = pressure >= p.high_percent || s.cleaning;
    const bool force = turn.drain || turn.clock_uncertain || pressure >= p.critical_percent;
    // Look past this segment. A hot or pinned prefix can otherwise
    // prevent even an overdue page in the next segment from running.
    const auto ready = s.unpinned(s.pins);
    const auto fill = p.stripe_pages - turn.tail_pages;
    const auto target = std::max({fill, cold_pages, std::min(p.batch_pages, p.ticket_pages)});
    const auto eligible = ready.cold + (turn.wide ? ready.twice : 0);
    const bool batch = eligible >= target && std::min(p.ticket_pages, turn.max_pages) >= fill;
    const bool triggered = ready.count && (force || ready.due <= turn.now_ms || batch);
    return {ready.due, cleaning, force, turn.sweep || cleaning || triggered};
}

dirty_set::pack dirty_set::select(const request& turn)
{
    const auto [due_ms, cleaning, force, ready] = service(turn);
    if (!ready)
    {
        return {};
    }
    auto& s = *impl_;
    const auto& p = s.options;
    const auto fill = p.stripe_pages - turn.tail_pages;
    const auto limit = std::min(p.ticket_pages, turn.max_pages);
    pack result;
    result.cleaning = cleaning;
    result.through = turn.through;
    if (!turn.sort_writes)
    {
        result.write.reserve(std::min(limit, size()));
    }
    bool partial = force || result.cleaning || turn.wide;
    const auto hot_cut = due_ms <= turn.now_ms ? deadline(turn.now_ms, p.hot_batch_ms) : turn.now_ms;
    for (auto i = s.nodes[0].next; i && s.nodes[i].value.lsn <= turn.through; i = s.nodes[i].next)
    {
        // Never return a truncated carry list or split a transaction.
        require(result.write.size() + result.carry.size() < p.prefix_pages, errc::bounds, "dirty prefix too large");
        auto item = s.snapshot(i, turn.now_ms);
        const bool due = s.single(item).due <= (item.hot ? hot_cut : turn.now_ms);
        const bool recent = turn.now_ms < deadline(item.last_ms, p.promote_ms);
        const bool keep = !turn.wide || (item.rewrites >= 2 && recent);
        if (pinned(item.id) || (item.hot && keep && !due && !force))
        {
            result.carry.push_back(item);
        }
        else
        {
            partial |= due;
            result.write.push_back(item);
        }
    }

    auto& pages = result.write;
    auto count = std::min(pages.size(), limit);
    if (count >= fill && !turn.wide && (!turn.drain || turn.max_pages == SIZE_MAX))
    {
        count -= (count - fill) % p.stripe_pages;
    }
    else if (count < fill && !partial)
    {
        count = 0;
    }
    // Age breaks ties for admission, file order for physical placement.
    if (count < pages.size())
    {
        auto excess = pages.begin() + static_cast<std::ptrdiff_t>(count);
        std::nth_element(
            pages.begin(),
            excess,
            pages.end(),
            [](const page& a, const page& b)
            { return std::tie(a.hot, a.first_ms, a.lsn, a.id) < std::tie(b.hot, b.first_ms, b.lsn, b.id); }
        );
        result.carry.insert(result.carry.end(), excess, pages.end());
        pages.resize(count);
    }
    if (turn.sort_writes)
    {
        std::sort(
            pages.begin(),
            pages.end(),
            [](const page& a, const page& b) { return std::tie(a.hot, a.id) < std::tie(b.hot, b.id); }
        );
    }
    std::sort(
        result.carry.begin(),
        result.carry.end(),
        [](const page& a, const page& b) { return std::tie(a.lsn, a.id) < std::tie(b.lsn, b.id); }
    );
    s.cleaning = result.cleaning;
    return result;
}
} // namespace tau::shora
