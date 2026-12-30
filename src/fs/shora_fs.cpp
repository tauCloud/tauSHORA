#include "names.hpp"
#include "staging.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>

namespace tau::shora
{
bool shora_fs::valid_name(const std::string& name)
{
    return !name.empty() && name.size() <= max_name && name != "." && name != ".."
           && name.find('/') == std::string::npos && name.find('\0') == std::string::npos;
}

std::optional<shora_fs::file> shora_fs::stat(std::uint64_t ino) const
{
    if (bounded_)
    {
        return bounded_stat(ino);
    }
    if (ino == root)
    {
        return root_info_;
    }
    auto it = nodes_.find(ino);
    if (it == nodes_.end())
    {
        return {};
    }
    return visible(it->second.info);
}

void shora_fs::directory(std::uint64_t ino) const
{
    if (bounded_)
    {
        const auto dir = stat(ino);
        require(dir && dir->directory, errc::invalid, "not a directory");
        return;
    }
    require(ino == root || (nodes_.contains(ino) && nodes_.at(ino).info.directory), errc::invalid, "not a directory");
}

std::size_t shora_fs::extent_count(std::uint64_t ino) const
{
    if (bounded_)
    {
        require_live();
        const auto item = require_value(cold_inode(*bounded_, ino), errc::invalid, "missing inode");
        std::size_t result = 0;
        walk_tree(item, [&](const extent&) { ++result; });
        return result;
    }
    const auto& item = nodes_.at(ino);
    auto count = item.extents().size();
    if (item.tree_root != none)
    {
        walk_tree(item, [&](const extent&) { ++count; });
    }
    return count;
}

std::vector<shora_fs::file> shora_fs::list(std::uint64_t parent) const
{
    require(!bounded_, errc::unsupported, "use paged directory access in bounded mode");
    directory(parent);
    std::vector<file> out;
    for (auto it = names_->lower_bound({parent, {}}); it.get() && it.get()->parent == parent; it.advance())
    {
        out.push_back(visible(*it.get()));
    }
    return out;
}

std::optional<shora_fs::file> shora_fs::lookup(const std::string& name, std::uint64_t parent) const
{
    if (bounded_)
    {
        return bounded_lookup(name, parent);
    }
    directory(parent);
    const auto* found = names_->find({parent, name});
    if (!found)
    {
        return {};
    }
    return visible(*found);
}

std::uint32_t shora_fs::first_run(const inode& item)
{
    return item.extents().empty() ? item.tree_root : item.extents().begin()->second.slot;
}

std::uint32_t shora_fs::next_slot(std::uint64_t ino) const
{
    auto it = nodes_.lower_bound(ino);
    return it == nodes_.begin() ? none : std::prev(it)->second.slot;
}

shora_fs::file shora_fs::add(
    const std::string& name,
    std::uint64_t parent,
    bool is_dir,
    std::optional<attributes> initial
)
{
    edit tx(*this);
    require(valid_name(name) && !lookup(name, parent), errc::invalid, "invalid or duplicate name");
    file f{tx.next, 0, name, parent, is_dir};
    if (format_version() >= 3)
    {
        const auto a = initial.value_or(f.attrs);
        f.attrs = initial_attributes(a.uid, a.gid, a.mode);
    }
    else
    {
        require(!initial, errc::unsupported, "persistent attributes require format 3");
    }
    tx.next = checked_add(tx.next, 1);
    inode item{f, tx.allocate(), {}, {}};
    tx.put_name(item);
    tx.put_inode(item, head_, none);
    tx.head = item.slot;
    // Prepare the inode and any leaf split before committing. Merging
    // the inode node preserves the file address even with inline names.
    decltype(nodes_) nodes;
    auto spare = names_->prepare(f);
    item.version = checked_add(transaction_, 1);
    const auto& indexed = nodes.emplace(f.ino, std::move(item)).first->second.info;
    preserve_directory(parent, name);
    publish_namespace(tx, parent);
    nodes_.merge(nodes);
    names_->insert(indexed, std::move(spare));
    return f;
}

shora_fs::file shora_fs::create(const std::string& name, std::uint64_t parent, std::optional<attributes> initial)
{
    return add(name, parent, false, initial);
}

shora_fs::file shora_fs::mkdir(const std::string& name, std::uint64_t parent, std::optional<attributes> initial)
{
    return add(name, parent, true, initial);
}

// The chain runs in descending inode order. Walk victims in ascending
// order and patch just the incoming link of each contiguous run.
void shora_fs::detach(edit& tx, std::span<const std::uint64_t> inodes, const inode* moving)
{
    std::uint32_t link = none;
    bool continuing = false;
    for (std::size_t i = 0; i < inodes.size(); ++i)
    {
        const auto ino = inodes[i];
        const auto it = nodes_.find(ino);
        require(it != nodes_.end(), errc::invalid, "missing inode");
        const auto& old = it->second;
        if (old.info.directory)
        {
            require(directory_empty(ino), errc::invalid, "directory not empty");
        }
        if (catalogue_)
        {
            tx.remember(old.info);
            tx.displace(old, 0, UINT64_MAX, false);
        }
        if (!continuing)
        {
            link = it == nodes_.begin() ? none : std::prev(it)->second.slot;
        }
        const auto before = std::next(it);
        continuing = before != nodes_.end() && i + 1 < inodes.size() && before->first == inodes[i + 1];
        if (before == nodes_.end())
        {
            tx.head = link;
        }
        else if (!continuing && (!moving || before->first != moving->info.ino))
        {
            tx.put_inode(before->second, link, first_run(before->second));
        }
        tx.released.push_back(old.slot);
        tx.release_name(old.names);
        if (old.tree_root != none)
        {
            release_tree(old, tx);
        }
        for (const auto& entry : old.extents())
        {
            tx.released.push_back(entry.second.slot);
        }
    }
}

void shora_fs::forget_inode(std::uint64_t ino)
{
    const auto& item = nodes_.at(ino);
    for (const auto& entry : item.extents())
    {
        account(entry.second, false);
    }
    discard_staged(ino);
    nodes_.erase(ino);
    if (cache_)
    {
        cache_->retire(ino);
    }
}

std::string shora_fs::orphan_name(std::uint64_t ino)
{
    std::array<char, 16> digits{};
    const auto result = std::to_chars(digits.data(), digits.data() + digits.size(), ino, 16);
    return {digits.data(), result.ptr};
}

bool shora_fs::valid_orphan(const file& f) const
{
    return version_ >= 3 && f.parent == unlinked && !f.directory && f.name == orphan_name(f.ino);
}

// The file keeps its inode record, data and attribute slot. Its new name
// always fits inline, so this needs no free metadata slot.
shora_fs::inode shora_fs::put_orphan(edit& tx, std::uint64_t ino) const
{
    const auto& item = nodes_.at(ino);
    inode out{item.info, item.slot, {}, {}};
    out.info.name = orphan_name(ino);
    out.info.parent = unlinked;
    out.info.attrs.ctime_ns = unix_ns();
    out.names.attrs = item.names.attrs;
    auto parts = item.names;
    parts.attrs = none;
    tx.release_name(parts);
    tx.put_inode(out, next_slot(ino), first_run(item));
    return out;
}

std::vector<std::uint64_t> shora_fs::orphans() const
{
    std::vector<std::uint64_t> out;
    if (bounded_)
    {
        auto previous = next_;
        for (auto slot = head_; slot != none;)
        {
            const auto item = decode_inode(slot, previous);
            if (item.info.parent == unlinked)
            {
                out.push_back(item.info.ino);
            }
        }
        return out;
    }
    for (auto it = names_->lower_bound({unlinked, {}}); it.get() && it.get()->parent == unlinked; it.advance())
    {
        out.push_back(it.get()->ino);
    }
    return out;
}

void shora_fs::reclaim(std::uint64_t ino)
{
    reclaim_batch(std::array{ino});
}

void shora_fs::reclaim_batch(std::span<const std::uint64_t> inodes)
{
    require(!inodes.empty(), errc::invalid, "empty reclaim batch");
    // All undos of one edit belong to one inode.
    require(!catalogue_ || inodes.size() == 1, errc::unsupported, "history reclaims one file per edit");
    drain_append();
    edit tx(*this);
    std::uint64_t previous = 0;
    for (const auto ino : inodes)
    {
        const auto it = nodes_.find(ino);
        require(
            ino > previous && it != nodes_.end() && it->second.info.parent == unlinked,
            errc::invalid,
            "expected ordered orphan inodes"
        );
        previous = ino;
    }
    detach(tx, inodes, nullptr);
    tx.publish();
    for (const auto ino : inodes)
    {
        names_->erase(nodes_.at(ino).info);
        forget_inode(ino);
    }
}

void shora_fs::remove(const std::string& name, std::uint64_t parent, bool is_dir, bool keep)
{
    preserve_directory(parent, name);
    drain_append();
    edit tx(*this);
    const auto f = require_value(lookup(name, parent), errc::invalid, "missing entry");
    require(f.directory == is_dir, errc::invalid, "wrong entry type");
    auto& item = nodes_.at(f.ino);
    const auto& entry = item.info;
    if (keep)
    {
        require(!is_dir && format_version() >= 3, errc::unsupported, "keeping an unlinked file requires format 3");
        auto orphan = put_orphan(tx, f.ino);
        auto spare = names_->prepare(orphan.info, true);
        publish_namespace(tx, parent);
        names_->erase(item.info);
        item.info = std::move(orphan.info);
        item.names = orphan.names;
        names_->insert(item.info, std::move(spare));
        return;
    }
    detach(tx, std::array{f.ino}, nullptr);
    publish_namespace(tx, parent);
    names_->erase(entry);
    forget_inode(f.ino);
}

void shora_fs::unlink(const std::string& name, std::uint64_t parent, bool keep)
{
    remove(name, parent, false, keep);
}

void shora_fs::rmdir(const std::string& name, std::uint64_t parent)
{
    remove(name, parent, true);
}

void shora_fs::rename(
    const std::string& from,
    const std::string& to,
    std::uint64_t parent,
    std::uint64_t dest,
    bool keep
)
{
    preserve_directory(parent, from);
    preserve_directory(dest, to);
    drain_append();
    edit tx(*this);
    require(valid_name(to), errc::invalid, "invalid target");
    const auto f = require_value(lookup(from, parent), errc::invalid, "missing source");
    if (parent == dest && from == to)
    {
        return;
    }
    const auto victim = lookup(to, dest);
    if (f.directory)
    {
        for (auto p = dest; p != root; p = nodes_.at(p).info.parent)
        {
            require(p != f.ino, errc::invalid, "cannot move a directory into itself");
        }
    }
    auto& item = nodes_.at(f.ino);
    // Rename can commit before staged data. Preserve the mode of the
    // published contents until that write drains.
    inode moved{item.info, item.slot, {}, {}};
    moved.info.name = to;
    moved.info.parent = dest;
    if (format_version() >= 3)
    {
        moved.info.attrs.ctime_ns = unix_ns();
    }
    auto link = next_slot(f.ino);
    auto spare = names_->prepare(moved.info, true);
    std::optional<inode> orphan;
    decltype(spare) orphan_spare;
    if (victim)
    {
        require(victim->directory == f.directory, errc::invalid, "incompatible rename");
    }
    if (victim && keep && !f.directory)
    {
        require(format_version() >= 3, errc::unsupported, "keeping a replaced file requires format 3");
        orphan = put_orphan(tx, victim->ino);
        orphan_spare = names_->prepare(orphan->info, true);
    }
    else if (victim)
    {
        if (link == nodes_.at(victim->ino).slot)
        {
            link = next_slot(victim->ino);
        }
        detach(tx, std::array{victim->ino}, &moved);
    }
    tx.release_name(item.names);
    tx.put_name(moved);
    tx.put_inode(moved, link, first_run(item));
    publish_namespace(tx, parent, dest);
    if (victim)
    {
        auto& old = nodes_.at(victim->ino);
        names_->erase(old.info);
        if (orphan)
        {
            old.info = std::move(orphan->info);
            old.names = orphan->names;
            names_->insert(old.info, std::move(orphan_spare));
        }
        else
        {
            forget_inode(victim->ino);
        }
    }
    // Reacquire the source after a possible leaf merge. Its file object
    // stays in place, but neither its old name nor its parent may be indexed.
    names_->erase(item.info);
    item.info = std::move(moved.info);
    item.names = moved.names;
    names_->insert(item.info, std::move(spare));
}

void shora_fs::exchange(std::uint64_t first, std::uint64_t second)
{
    edit tx(*this);
    require(nodes_.contains(first) && nodes_.contains(second), errc::invalid, "missing exchange entry");
    auto& a = nodes_.at(first);
    auto& b = nodes_.at(second);
    require(a.info.parent && b.info.parent, errc::invalid, "cannot exchange unnamed files");
    if (first == second)
    {
        return;
    }
    const auto check_parent = [&](const file& f, std::uint64_t parent)
    {
        if (f.directory)
        {
            for (auto p = parent; p != root; p = nodes_.at(p).info.parent)
            {
                require(p != f.ino, errc::invalid, "cannot move a directory into itself");
            }
        }
    };
    check_parent(a.info, b.info.parent);
    check_parent(b.info, a.info.parent);
    preserve_directory(a.info.parent, a.info.name);
    preserve_directory(b.info.parent, b.info.name);

    // Keep both inode numbers, extent roots and pending writes in place.
    // Recycle both sets of name slots before assigning either new name.
    inode left{a.info, a.slot, {}, {}};
    inode right{b.info, b.slot, {}, {}};
    std::swap(left.info.name, right.info.name);
    std::swap(left.info.parent, right.info.parent);
    if (version_ >= 3)
    {
        left.info.attrs.ctime_ns = right.info.attrs.ctime_ns = unix_ns();
    }
    auto spare_left = names_->prepare(left.info, true);
    auto spare_right = names_->prepare(right.info, true);
    tx.release_name(a.names);
    tx.release_name(b.names);
    tx.put_name(left);
    tx.put_name(right);
    tx.put_inode(left, next_slot(first), first_run(a));
    tx.put_inode(right, next_slot(second), first_run(b));
    publish_namespace(tx, a.info.parent, b.info.parent);
    names_->erase(a.info);
    names_->erase(b.info);
    a.info = std::move(left.info);
    b.info = std::move(right.info);
    a.names = left.names;
    b.names = right.names;
    names_->insert(a.info, std::move(spare_left));
    names_->insert(b.info, std::move(spare_right));
}

void shora_fs::sync()
{
    require_writable();
    using clock = std::chrono::steady_clock;
    const auto backlog = stage_ ? stage_->stats.dirty : 0;
    const auto blocking = counters_.blocking_gc;
    const auto start = clock::now();
    drain_append();
    if (stage_)
    {
        struct drain_scope
        {
            staging& stage;

            explicit drain_scope(staging& s)
                : stage(s)
            {
                // Only bypass scratch for a single pending page. Larger
                // drains can create several tails before the barrier.
                stage.syncing = stage.stats.dirty == page;
            }

            drain_scope(const drain_scope&) = delete;
            drain_scope& operator=(const drain_scope&) = delete;

            ~drain_scope()
            {
                stage.syncing = false;
            }
        } scope{*stage_};

        drain_staged();
    }
    const auto drained = clock::now();
    array_.flush();
    const auto done = clock::now();
    const std::uint64_t drain = std::chrono::duration_cast<std::chrono::nanoseconds>(drained - start).count();
    const std::uint64_t barrier = std::chrono::duration_cast<std::chrono::nanoseconds>(done - drained).count();
    // Back off after a costly drain. Only grow after a cheap drain that
    // exercised the watermark. Neither changes the hard slot capacity.
    if (backlog && !stage_->paced() && stage_->stats.capacity >= 1_MiB)
    {
        auto& s = stage_->stats;
        const auto ceiling = stage_->ceiling;
        if (drain > 50'000'000 && backlog >= s.threshold / 4)
        {
            s.threshold = std::max(ceiling / 4, s.threshold / 2);
        }
        else if (drain < 10'000'000 && backlog >= s.threshold / 2)
        {
            s.threshold = std::min(ceiling, s.threshold + s.threshold / 4);
        }
    }
    if (stage_)
    {
        stage_->drained_at_sync = stage_->stats.drained;
    }
    ++counters_.syncs;
    counters_.sync_blocking += counters_.blocking_gc - blocking;
    counters_.drain_ns += drain;
    counters_.barrier_ns += barrier;
    counters_.max_drain_ns = std::max(counters_.max_drain_ns, drain);
    counters_.max_barrier_ns = std::max(counters_.max_barrier_ns, barrier);
}
} // namespace tau::shora
