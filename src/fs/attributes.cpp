#include <tau/shora/fs/shora_fs.hpp>

#include <bit>
#include <chrono>

namespace tau::shora
{
std::int64_t shora_fs::unix_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

namespace
{
bool valid_attributes(const shora_fs::attributes& a)
{
    return a.uid != UINT32_MAX && a.gid != UINT32_MAX && a.mode <= 07777;
}
} // namespace

shora_fs::attributes shora_fs::initial_attributes(std::uint32_t uid, std::uint32_t gid, std::uint32_t mode)
{
    const auto now = unix_ns();
    attributes a{uid, gid, mode, now, now, now};
    require(valid_attributes(a), errc::invalid, "invalid owner or permission bits");
    return a;
}

void shora_fs::encode_attributes(encoder& e, const file& f)
{
    const auto& a = f.attrs;
    require(valid_attributes(a), errc::invalid, "invalid owner or permission bits");
    e.u32(a.uid);
    e.u32(a.gid);
    e.u32(a.mode);
    e.u64(std::bit_cast<std::uint64_t>(a.atime_ns));
    e.u64(std::bit_cast<std::uint64_t>(a.mtime_ns));
    e.u64(std::bit_cast<std::uint64_t>(a.ctime_ns));
}

void shora_fs::decode_attributes(decoder& d, file& f)
{
    auto& a = f.attrs;
    a.uid = d.u32();
    a.gid = d.u32();
    a.mode = d.u32();
    a.atime_ns = std::bit_cast<std::int64_t>(d.u64());
    a.mtime_ns = std::bit_cast<std::int64_t>(d.u64());
    a.ctime_ns = std::bit_cast<std::int64_t>(d.u64());
    require(valid_attributes(a), errc::corrupt, "invalid owner or permission bits");
}

void shora_fs::stamp_content(file& info) const
{
    if (format_version() >= 3)
    {
        info.attrs.mtime_ns = info.attrs.ctime_ns = unix_ns();
        info.attrs.mode &= ~06000U;
    }
}

void shora_fs::put_attributes(edit& tx, std::uint64_t ino, const attributes& attrs)
{
    // Use the committed inode, never the visible length of a pending append.
    auto updated = ino == root ? root_info_ : nodes_.at(ino).info;
    updated.attrs = attrs;
    if (ino == root)
    {
        tx.put_root(updated);
    }
    else
    {
        tx.put_attributes(nodes_.at(ino), updated);
    }
}

void shora_fs::commit_attributes(std::uint64_t ino, const attributes& attrs)
{
    edit tx(*this);
    put_attributes(tx, ino, attrs);
    tx.publish();
    if (ino != root)
    {
        nodes_.at(ino).info.attrs = attrs;
    }
}

void shora_fs::set_attributes(std::uint64_t ino, const attribute_change& update)
{
    require_writable();
    require(format_version() >= 3, errc::unsupported, "persistent attributes require format 3");
    require(ino == root || nodes_.contains(ino), errc::invalid, "missing inode");
    const auto& info = ino == root ? root_info_ : nodes_.at(ino).info;
    if (update.size)
    {
        require(!info.directory, errc::invalid, "cannot resize directory");
        require(*update.size <= INT64_MAX, errc::bounds, "file offset overflow");
    }
    require(
        update.mode.value_or(0) <= 07777 && update.uid != UINT32_MAX && update.gid != UINT32_MAX,
        errc::invalid,
        "invalid owner or permission bits"
    );
    // A delayed write must not undo a later utimens or chmod.
    if (!info.directory)
    {
        if (append_ino_ == ino)
        {
            drain_append();
        }
        drain_staged(ino);
        if (update.size && *update.size != info.size)
        {
            // A combined FUSE setattr must publish the new size, tree root
            // and attributes in one edit, or preserve all the old fields.
            replace_tree(nodes_.at(ino), *update.size, UINT64_MAX, *update.size, {}, {}, &update);
            return;
        }
    }
    auto updated = info;
    apply_attributes(updated, update);
    commit_attributes(ino, updated.attrs);
}

void shora_fs::apply_attributes(file& info, const attribute_change& update)
{
    auto& a = info.attrs;
    a.uid = update.uid.value_or(a.uid);
    a.gid = update.gid.value_or(a.gid);
    a.mode = update.mode.value_or(a.mode);
    if (!info.directory && (update.uid || update.gid))
    {
        a.mode &= ~06000U;
    }
    a.atime_ns = update.atime_ns.value_or(a.atime_ns);
    a.mtime_ns = update.mtime_ns.value_or(a.mtime_ns);
    a.ctime_ns = unix_ns();
}

void shora_fs::touch_access(std::uint64_t ino)
{
    if (!writable_ || enrolling_ || job_failed_ || format_version() < 3 || (ino != root && !nodes_.contains(ino)))
    {
        return;
    }
    auto a = ino == root ? root_info_.attrs : nodes_.at(ino).info.attrs;
    const auto now = unix_ns();
    if (a.atime_ns <= a.mtime_ns || a.atime_ns <= a.ctime_ns || a.atime_ns <= now - 86'400'000'000'000LL)
    {
        a.atime_ns = now;
        commit_attributes(ino, a);
    }
}

void shora_fs::publish_namespace(edit& tx, std::uint64_t parent, std::uint64_t other)
{
    if (format_version() < 3)
    {
        tx.publish();
        return;
    }
    const auto now = unix_ns();
    const auto moved = other && other != parent;
    const auto prepare = [&](std::uint64_t ino)
    {
        const auto& info = ino == root ? root_info_ : nodes_.at(ino).info;
        if (tx.versions)
        {
            // The name changed even if the clock hasn't advanced.
            tx.remember(info);
        }
        auto a = info.attrs;
        a.ctime_ns = a.mtime_ns = now;
        put_attributes(tx, ino, a);
        return a;
    };
    const auto first = prepare(parent);
    const auto second = moved ? prepare(other) : attributes{};
    tx.publish();
    if (parent != root)
    {
        nodes_.at(parent).info.attrs = first;
    }
    if (moved && other != root)
    {
        nodes_.at(other).info.attrs = second;
    }
}
} // namespace tau::shora
