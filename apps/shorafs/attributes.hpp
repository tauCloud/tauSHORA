#pragma once
#include <tau/shora/fs/shora_fs.hpp>

#include <unistd.h>

#include <fuse_lowlevel.h>

namespace tau::shora
{
inline timespec stat_time(std::int64_t ns)
{
    constexpr std::int64_t second = 1'000'000'000;
    auto sec = ns / second;
    auto rem = ns % second;
    if (rem < 0)
    {
        --sec;
        rem += second;
    }
    return {sec, rem};
}

inline std::int64_t stat_ns(timespec t)
{
    constexpr std::int64_t second = 1'000'000'000;
    const auto first = stat_time(INT64_MIN);
    const auto last = stat_time(INT64_MAX);
    require(t.tv_nsec >= 0 && t.tv_nsec < second, errc::invalid, "invalid nanoseconds");
    require(
        (t.tv_sec > first.tv_sec || (t.tv_sec == first.tv_sec && t.tv_nsec >= first.tv_nsec))
            && (t.tv_sec < last.tv_sec || (t.tv_sec == last.tv_sec && t.tv_nsec <= last.tv_nsec)),
        errc::invalid,
        "time outside signed nanosecond range"
    );
    // The first representable second cannot itself be multiplied by 1e9.
    return t.tv_sec < 0 ? (t.tv_sec + 1) * second + (t.tv_nsec - second) : t.tv_sec * second + t.tv_nsec;
}

inline struct stat attributes(const shora_fs& fs, const shora_fs::file& f)
{
    struct stat out{};
    out.st_ino = f.ino;
    if (fs.format_version() == 3)
    {
        out.st_uid = f.attrs.uid;
        out.st_gid = f.attrs.gid;
        out.st_mode = (f.directory ? S_IFDIR : S_IFREG) | f.attrs.mode;
        out.st_atim = stat_time(f.attrs.atime_ns);
        out.st_mtim = stat_time(f.attrs.mtime_ns);
        out.st_ctim = stat_time(f.attrs.ctime_ns);
    }
    else
    {
        out.st_uid = getuid();
        out.st_gid = getgid();
        out.st_mode = f.directory ? S_IFDIR | 0700 : S_IFREG | 0600;
    }
    out.st_nlink = f.directory ? 2 : f.parent == shora_fs::unlinked ? 0 : 1;
    out.st_size = static_cast<off_t>(f.size);
    out.st_blksize = 4096;
    out.st_blocks = static_cast<blkcnt_t>(f.allocated / 512);
    return out;
}

inline std::optional<shora_fs::attributes> creation_attributes(
    const shora_fs& fs,
    const fuse_ctx& caller,
    fuse_ino_t parent,
    mode_t mode,
    bool directory
)
{
    if (fs.format_version() != 3)
    {
        return {};
    }
    // default_permissions handles traversal, group membership and access.
    // The kernel masks the mode before sending create unless DONT_MASK is set.
    auto dir = require_value(fs.stat(parent), errc::invalid, "missing parent");
    const bool inherit = dir.attrs.mode & S_ISGID;
    auto bits = mode & 07777U & ~caller.umask;
    if (directory && inherit)
    {
        bits |= S_ISGID;
    }
    return shora_fs::attributes{caller.uid, inherit ? dir.attrs.gid : caller.gid, bits};
}

inline shora_fs::attribute_change changed_attributes(const shora_fs::file& current, const struct stat& st, int flags)
{
    shora_fs::attribute_change update;
    if (flags & FUSE_SET_ATTR_SIZE)
    {
        update.size = st.st_size;
    }
    if (flags & FUSE_SET_ATTR_MODE)
    {
        update.mode = st.st_mode & 07777;
    }
    if (flags & FUSE_SET_ATTR_UID)
    {
        update.uid = st.st_uid;
    }
    if (flags & FUSE_SET_ATTR_GID)
    {
        update.gid = st.st_gid;
    }
    if (!current.directory && (flags & (FUSE_SET_ATTR_KILL_SUID | FUSE_SET_ATTR_KILL_SGID | FUSE_SET_ATTR_KILL_PRIV)))
    {
        update.mode = update.mode.value_or(current.attrs.mode) & ~06000U;
    }
    const auto now = shora_fs::unix_ns();
    if (flags & (FUSE_SET_ATTR_ATIME_NOW | FUSE_SET_ATTR_ATIME))
    {
        update.atime_ns = flags & FUSE_SET_ATTR_ATIME_NOW ? now : stat_ns(st.st_atim);
    }
    if (flags & (FUSE_SET_ATTR_MTIME_NOW | FUSE_SET_ATTR_MTIME))
    {
        update.mtime_ns = flags & FUSE_SET_ATTR_MTIME_NOW ? now : stat_ns(st.st_mtim);
    }
    return update;
}
} // namespace tau::shora
