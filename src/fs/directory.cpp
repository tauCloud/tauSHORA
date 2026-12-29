#include "names.hpp"

#include <algorithm>

namespace tau::shora
{
// A page borrows only its first file. Insertion, splitting or merging
// a leaf never moves a file. A change between two first keys can affect
// the earlier page alone. Save it before publishing the change. Its
// copied first key keeps the original order for future edits.
struct shora_fs::directory_view
{
    static constexpr std::size_t span = 64;

    struct page
    {
        const file* first;
        std::vector<directory_entry> saved;

        std::string_view key() const
        {
            return first ? first->name : saved.front().name;
        }

        void copy(const name_index& index, std::span<directory_entry> out, std::size_t skip) const
        {
            if (!first)
            {
                std::ranges::copy(std::span(saved).subspan(skip), out.begin());
                return;
            }
            auto it = index.lower_bound({first->parent, first->name});
            for (std::size_t i = 0; i < skip; ++i)
            {
                it.advance();
            }
            for (auto& entry : out)
            {
                const auto& file = *it.get();
                entry.ino = file.ino;
                entry.directory = file.directory;
                entry.name = file.name;
                it.advance();
            }
        }
    };

    std::uint64_t parent = root;
    std::size_t count = 0;
    bool current = true;
    std::vector<page> pages;

    std::size_t length(std::size_t i) const
    {
        return std::min(span, count - i * span);
    }

    void preserve(const name_index& index, std::string_view name)
    {
        current = false;
        auto after = std::ranges::upper_bound(pages, name, {}, &page::key);
        if (after == pages.begin())
        {
            return; // even an insertion here precedes the first anchor
        }
        auto& target = *--after;
        if (target.first)
        {
            // Build privately. Allocation failure leaves the anchor
            // and all prior cookies usable, even halfway through rename.
            const auto n = length(static_cast<std::size_t>(after - pages.begin()));
            std::vector<directory_entry> saved(n);
            target.copy(index, saved, 0);
            target.saved.swap(saved);
            target.first = nullptr;
        }
    }
};

bool shora_fs::directory_empty(std::uint64_t ino) const
{
    directory(ino);
    if (bounded_)
    {
        auto previous = next_;
        for (auto slot = head_; slot != none;)
        {
            if (decode_inode(slot, previous).info.parent == ino)
            {
                return false;
            }
        }
        return true;
    }
    const auto* first = names_->lower_bound({ino, {}}).get();
    return !first || first->parent != ino;
}

void shora_fs::open_directory(std::uint64_t ino, std::uint64_t handle)
{
    if (bounded_)
    {
        const auto dir = require_value(stat(ino), errc::invalid, "missing directory");
        require(dir.directory, errc::invalid, "not a directory");
        read_index::position cursor;
        cursor.parent = dir.parent;
        require(
            bounded_->handles.emplace(std::pair{ino, handle}, cursor).second,
            errc::invalid,
            "duplicate directory handle"
        );
        return;
    }
    directory(ino);
    const auto parent = ino == root ? root : nodes_.at(ino).info.parent;
    std::shared_ptr<directory_view> view;
    for (auto it = views_.lower_bound({ino, 0}); it != views_.end() && it->first.first == ino; ++it)
    {
        if (it->second->current && it->second->parent == parent)
        {
            view = it->second;
            break;
        }
    }
    if (!view)
    {
        view = std::make_shared<directory_view>();
        view->parent = parent;
        for (auto it = names_->lower_bound({ino, {}}); it.get() && it.get()->parent == ino; it.advance())
        {
            if (view->count % directory_view::span == 0)
            {
                view->pages.push_back({it.get(), {}});
            }
            ++view->count;
        }
    }
    require(
        views_.emplace(std::pair{ino, handle}, std::move(view)).second,
        errc::invalid,
        "duplicate directory handle"
    );
}

void shora_fs::close_directory(std::uint64_t ino, std::uint64_t handle) noexcept
{
    if (bounded_)
    {
        bounded_->handles.erase({ino, handle});
        if (bounded_->handles.empty())
        {
            bounded_->last = {};
        }
        return;
    }
    views_.erase({ino, handle});
}

void shora_fs::read_directory(
    std::uint64_t ino,
    std::uint64_t handle,
    std::uint64_t offset,
    std::vector<directory_entry>& out
) const
{
    if (bounded_)
    {
        bounded_directory(ino, handle, offset, out);
        return;
    }
    const auto it = views_.find({ino, handle});
    require(it != views_.end(), errc::invalid, "unknown directory handle");
    const auto& view = *it->second;
    if (offset >= view.count + 2)
    {
        out.clear();
        return;
    }
    // Reuse the caller's name storage while filling a single reply.
    const auto prefix = offset < 2 ? 2 - offset : 0;
    const auto child = offset < 2 ? 0 : offset - 2;
    if (child < view.count)
    {
        const auto i = child / directory_view::span;
        const auto skip = child % directory_view::span;
        out.resize(prefix + view.length(i) - skip);
        view.pages[i].copy(*names_, std::span(out).subspan(prefix), skip);
    }
    else
    {
        out.resize(prefix);
    }
    if (!offset)
    {
        out[0] = {ino, true, "."};
    }
    if (prefix)
    {
        out[prefix - 1] = {view.parent, true, ".."};
    }
}

// Cookies are directory-local ordinals, not physical slots. A forward
// iterator follows the checked inode chain once. A backward seek outside
// its saved page starts again at the immutable head.
shora_fs::read_index::directory_page shora_fs::directory_page(
    std::uint64_t ino,
    const read_index::position& saved,
    std::uint64_t start
) const
{
    read_index::directory_page page;
    page.ino = ino;
    auto& current = page.cursor;
    page.entries.reserve(current.slots.size());
    auto append = [&](file& info) { page.entries.push_back({info.ino, info.directory, std::move(info.name)}); };
    if (start == saved.start)
    {
        // A different handle evicted this page after a short reply. Read
        // only saved children, even for a sparsely populated directory.
        current = saved;
        auto previous = next_;
        for (std::size_t i = 0; i < current.count; ++i)
        {
            auto slot = current.slots[i];
            auto item = decode_inode(slot, previous);
            require(item.info.parent == ino, errc::corrupt, "changed directory entry");
            append(item.info);
        }
        return page;
    }
    current.parent = saved.parent;
    current.start = start;
    current.next = head_;
    current.previous = next_;
    std::uint64_t rank = 0;
    if (start > saved.start)
    {
        current.next = saved.next;
        current.previous = saved.previous;
        rank = saved.start + saved.count;
    }
    while (current.next != none && current.count < current.slots.size())
    {
        const auto slot = current.next;
        auto item = decode_inode(current.next, current.previous);
        if (item.info.parent == ino)
        {
            if (rank >= start)
            {
                current.slots[current.count++] = slot;
                append(item.info);
            }
            ++rank;
        }
    }
    return page;
}

void shora_fs::bounded_directory(
    std::uint64_t ino,
    std::uint64_t handle,
    std::uint64_t offset,
    std::vector<directory_entry>& out
) const
{
    require_live();
    auto it = bounded_->handles.find({ino, handle});
    require(it != bounded_->handles.end(), errc::invalid, "unknown directory handle");
    if (offset >= bounded_->count + 2)
    {
        out.clear();
        return;
    }
    auto& saved = it->second;
    const auto prefix = offset < 2 ? 2 - offset : 0;
    const auto child = offset < 2 ? 0 : offset - 2;
    const auto skip = child % saved.slots.size();
    const auto start = child - skip;
    auto& last = bounded_->last;
    if (last.ino != ino || last.cursor.start != start)
    {
        // Do not publish a partial scan after a failed read or allocation.
        last = directory_page(ino, saved, start);
    }
    saved = last.cursor;
    const auto entries = std::span(last.entries).subspan(std::min(skip, last.entries.size()));
    out.resize(prefix + entries.size());
    std::ranges::copy(entries, std::span(out).subspan(prefix).begin());
    if (!offset)
    {
        out[0] = {ino, true, "."};
    }
    if (prefix)
    {
        out[prefix - 1] = {saved.parent, true, ".."};
    }
}

void shora_fs::preserve_directory(std::uint64_t parent, const std::string& name)
{
    // Include older generations. Their untouched pages still borrow
    // anchors, even when a newer view exists for this directory.
    for (auto it = views_.lower_bound({parent, 0}); it != views_.end() && it->first.first == parent; ++it)
    {
        it->second->preserve(*names_, name);
    }
}
} // namespace tau::shora
