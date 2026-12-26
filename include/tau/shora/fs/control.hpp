#pragma once

#include <cstdint>

#include <sys/ioctl.h>

namespace tau::shora
{
// Fixed-width, pointer-free ioctl on an open regular file in a shoraFS
// mount. All byte ranges are relative to that file, never a host path.
struct fs_control
{
    enum class operation : std::uint32_t
    {
        stats,
        prefetch,
        pin,
        unpin,
        drop,
        collect
    };
    std::uint32_t version = 1;
    operation action = operation::stats;
    std::uint64_t offset = 0, length = UINT64_MAX;
    std::uint64_t capacity = 0, resident = 0, pinned = 0, hits = 0, misses = 0, promotions = 0;
    std::uint64_t volume = 0, live = 0, written = 0, reserve = 0, resets = 0, relocated = 0, reclaimed = 0;
};

static_assert(sizeof(fs_control) == 128);
inline constexpr unsigned fs_ioctl = _IOWR('S', 0xb4, fs_control);

// An output-only command separate from the existing 128-byte ABI. The
// regular file identifies a mount, never a per-inode statistics scope.
struct fs_tier_stats
{
    std::uint32_t version = 0, enabled = 0;
    std::uint64_t slots = 0, hits = 0, misses = 0, writes = 0, errors = 0, corrupt = 0;
    std::uint64_t eligible = 0, eligible_hits = 0;
};

static_assert(sizeof(fs_tier_stats) == 72);
inline constexpr unsigned fs_tier_ioctl = _IOR('S', 0xb5, fs_tier_stats);
} // namespace tau::shora
