#include <tau/shora/fs/shora_fs.hpp>

#include <algorithm>

namespace tau::shora
{
// A page initially borrows just its first set iterator. Balanced-tree
// insertion preserves every iterator, and erase invalidates only the
// erased one. A change between two first keys can affect the earlier
// page alone. Preserve that page *before* publishing the change. Its
// copied first key keeps the search order identical for future edits.
struct shora_fs::directory_view
{
    static constexpr std::size_t span = 64;
    using iterator = decltype(names_)::const_iterator;

    struct page
    {
        std::optional<iterator> first;
        std::vector<directory_entry> saved;

        std::string_view key() const
        {
            return first ? (*first)->get().name : saved.front().name;
        }

        void copy(std::span<directory_entry> out, std::size_t skip) const
        {
            if (!first)
            {
                std::ranges::copy(std::span(saved).subspan(skip), out.begin());
                return;
            }
            auto it = *first;
            std::advance(it, skip);
            for (auto& entry : out)
            {
                const auto& file = it->get();
                entry.ino = file.ino;
                entry.directory = file.directory;
                entry.name = file.name;
                ++it;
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

    void preserve(std::string_view name)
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
            // Build privately. Allocation failure leaves the iterator
            // and all prior cookies usable, even halfway through rename.
            const auto n = length(static_cast<std::size_t>(after - pages.begin()));
            std::vector<directory_entry> saved(n);
            target.copy(saved, 0);
            target.saved.swap(saved);
            target.first.reset();
        }
    }
};

bool shora_fs::directory_empty(std::uint64_t ino) const
{
    directory(ino);
    const auto first = names_.lower_bound(key{ino, {}});
    return first == names_.end() || first->get().parent != ino;
}

void shora_fs::open_directory(std::uint64_t ino, std::uint64_t handle)
{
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
        for (auto it = names_.lower_bound(key{ino, {}}); it != names_.end() && it->get().parent == ino; ++it)
        {
            if (view->count % directory_view::span == 0)
            {
                view->pages.push_back({it, {}});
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
    views_.erase({ino, handle});
}

void shora_fs::read_directory(
    std::uint64_t ino,
    std::uint64_t handle,
    std::uint64_t offset,
    std::vector<directory_entry>& out
) const
{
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
        view.pages[i].copy(std::span(out).subspan(prefix), skip);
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

void shora_fs::preserve_directory(std::uint64_t parent, const std::string& name)
{
    // Include older generations. Their untouched pages still borrow
    // anchors, even when a newer view exists for this directory.
    for (auto it = views_.lower_bound({parent, 0}); it != views_.end() && it->first.first == parent; ++it)
    {
        it->second->preserve(name);
    }
}
} // namespace tau::shora
