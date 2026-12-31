#pragma once

#include <tau/shora/fs/shora_fs.hpp>

#include <set>

namespace tau::shora
{
// The inode map owns each file. Pages borrow the file, never the string's
// backing storage. A write may replace that storage without changing a key.
class shora_fs::name_index
{
    static constexpr std::size_t capacity = 127;

    static key view(const file* f) noexcept
    {
        return {f->parent, f->name};
    }

    struct leaf
    {
        std::array<const file*, capacity> entries{};
        std::size_t size = 0;

        std::size_t lower(key wanted) const noexcept;
        void insert(std::size_t pos, const file* f) noexcept;

        key high() const noexcept
        {
            // Only the detached spare can be empty during preparation.
            return size ? view(entries[size - 1]) : key{};
        }
    };

    struct order
    {
        using is_transparent = void;

        bool operator()(const leaf& a, const leaf& b) const noexcept
        {
            return a.high() < b.high();
        }

        bool operator()(const leaf& a, key b) const noexcept
        {
            return a.high() < b;
        }

        bool operator()(key a, const leaf& b) const noexcept
        {
            return a < b.high();
        }
    };

    using table = std::set<leaf, order>;
    table pages_;
    table::const_iterator destination(key wanted) const noexcept;

public:
    // A cursor lasts until the next namespace edit. Directory handles
    // retain a stable file pointer and acquire a new cursor for each read.
    struct cursor
    {
        table::const_iterator page, end;
        std::size_t offset = 0;

        const file* get() const noexcept
        {
            return page == end ? nullptr : page->entries[offset];
        }

        void advance() noexcept;
    };

    cursor lower_bound(key wanted) const noexcept;
    const file* find(key wanted) const noexcept;
    bool load(const file& f);
    using spare = table::node_type;
    spare prepare(const file& f, bool moving = false) const;
    void insert(const file& f, table::node_type spare) noexcept;
    void erase(const file& f) noexcept;

    // Switch between a clean inode and its logged shadow. The key,
    // including the routing key at the end of the leaf, stays equal.
    void replace(const file& f) noexcept
    {
        auto pos = lower_bound(view(&f));
        auto node = pages_.extract(pos.page);
        node.value().entries[pos.offset] = &f;
        pages_.insert(std::move(node));
    }
};
} // namespace tau::shora
