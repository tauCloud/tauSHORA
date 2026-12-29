#include "names.hpp"

#include <algorithm>
#include <cassert>

namespace tau::shora
{
std::size_t shora_fs::name_index::leaf::lower(key wanted) const noexcept
{
    const auto* first = entries.data();
    return std::ranges::lower_bound(first, first + size, wanted, {}, view) - first;
}

void shora_fs::name_index::leaf::insert(std::size_t pos, const file* f) noexcept
{
    assert(pos <= size && size < capacity);
    auto* first = entries.data();
    std::move_backward(first + pos, first + size, first + size + 1);
    entries[pos] = f;
    ++size;
}

void shora_fs::name_index::cursor::advance() noexcept
{
    if (++offset == page->size)
    {
        ++page;
        offset = 0;
    }
}

shora_fs::name_index::cursor shora_fs::name_index::lower_bound(key wanted) const noexcept
{
    auto page = pages_.lower_bound(wanted);
    return {page, pages_.end(), page == pages_.end() ? 0 : page->lower(wanted)};
}

const shora_fs::file* shora_fs::name_index::find(key wanted) const noexcept
{
    const auto* f = lower_bound(wanted).get();
    return f && view(f) == wanted ? f : nullptr;
}

bool shora_fs::name_index::load(const file& f)
{
    if (find(view(&f)))
    {
        return false;
    }
    insert(f, prepare(f));
    return true;
}

auto shora_fs::name_index::destination(key wanted) const noexcept -> table::const_iterator
{
    auto page = pages_.lower_bound(wanted);
    return page == pages_.end() && !pages_.empty() ? std::prev(page) : page;
}

// Reserve the only possible split before publishing. Removing a source
// or a victim can change the destination leaf, so always reserve on rename.
auto shora_fs::name_index::prepare(const file& f, bool moving) const -> table::node_type
{
    if (!moving && !pages_.empty() && destination(view(&f))->size < capacity)
    {
        return {};
    }
    table staging;
    return staging.extract(staging.emplace().first);
}

void shora_fs::name_index::insert(const file& f, table::node_type spare) noexcept
{
    const auto wanted = view(&f);
    auto it = destination(wanted);
    if (it == pages_.end())
    {
        spare.value().insert(0, &f);
        pages_.insert(std::move(spare));
        return;
    }
    auto pos = it->lower(wanted);
    // A leaf's final entry is the routing key. Change it only while
    // detached, including when appending beyond the old largest name.
    auto node = pages_.extract(it);
    auto& left = node.value();
    if (left.size < capacity)
    {
        left.insert(pos, &f);
    }
    else
    {
        auto& right = spare.value();
        constexpr auto half = (capacity + 1) / 2;
        const auto split = pos < half ? half - 1 : half;
        right.size = capacity - split;
        std::copy_n(left.entries.begin() + split, right.size, right.entries.begin());
        left.size = split;
        if (pos < half)
        {
            left.insert(pos, &f);
        }
        else
        {
            right.insert(pos - half, &f);
        }
        pages_.insert(std::move(spare));
    }
    pages_.insert(std::move(node));
}

void shora_fs::name_index::erase(const file& f) noexcept
{
    auto pos = lower_bound(view(&f));
    assert(pos.get() == &f);
    auto node = pages_.extract(pos.page);
    auto& page = node.value();
    auto* first = page.entries.data();
    std::move(first + pos.offset + 1, first + page.size, first + pos.offset);
    if (!--page.size)
    {
        return;
    }
    // Coalesce sparse neighbours with headroom for future insertions.
    // A directory snapshot never retains a cursor into these pages.
    if (page.size <= capacity / 2 && !pages_.empty())
    {
        auto next = pages_.lower_bound(page.high());
        auto fits = [&](const leaf& other) { return page.size + other.size <= capacity * 3 / 4; };
        if (next != pages_.end() && fits(*next))
        {
            std::copy_n(next->entries.begin(), next->size, first + page.size);
            page.size += next->size;
            pages_.erase(next);
        }
        else if (next != pages_.begin() && fits(*std::prev(next)))
        {
            auto prev = std::prev(next);
            std::move_backward(first, first + page.size, first + page.size + prev->size);
            std::copy_n(prev->entries.begin(), prev->size, first);
            page.size += prev->size;
            pages_.erase(prev);
        }
    }
    pages_.insert(std::move(node));
}
} // namespace tau::shora
