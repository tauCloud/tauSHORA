#pragma once

#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/fs/log_profile.hpp>

#include <array>
#include <cstdint>

#include <sys/ioctl.h>

namespace tau::shora
{
// Fixed-width, pointer-free ioctl on an open regular file in a shoraFS
// mount. All byte ranges are relative to that file, never a host path.
struct fs_log_stats
{
    std::uint64_t dirty = 0, retained = 0, pinned = 0, occupied = 0, capacity = 0;
    std::uint64_t batches = 0, pages = 0, copies = 0, retries = 0, background = 0;
    log_profile profile{};
    log_credits credits{};
};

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
    std::uint32_t version = 3;
    operation action = operation::stats;
    std::uint64_t offset = 0, length = UINT64_MAX;
    std::uint64_t capacity = 0, resident = 0, pinned = 0, hits = 0, misses = 0, promotions = 0;
    std::uint64_t volume = 0, live = 0, written = 0, reserve = 0, resets = 0, relocated = 0, reclaimed = 0;
    std::uint64_t used = 0, kept_history = 0, reclaimable_history = 0;
    fs_log_stats log{};
};

static_assert(sizeof(fs_control) == 800);
inline constexpr unsigned fs_ioctl = _IOWR('S', 0xb4, fs_control);

// An output-only command separate from the cache controls. The
// regular file identifies a mount, never a per-inode statistics scope.
struct fs_tier_stats
{
    std::uint32_t version = 0, enabled = 0;
    std::uint64_t slots = 0, hits = 0, misses = 0, writes = 0, errors = 0, corrupt = 0;
    std::uint64_t eligible = 0, eligible_hits = 0;
};

static_assert(sizeof(fs_tier_stats) == 72);
inline constexpr unsigned fs_tier_ioctl = _IOR('S', 0xb5, fs_tier_stats);

// Optional on logged mounts. Keep the v3 cache controls unchanged.
struct fs_image_stats
{
    std::uint64_t ram = 0, log = 0, misses = 0, rejected = 0;
};

static_assert(sizeof(fs_image_stats) == 32);
inline constexpr unsigned fs_image_ioctl = _IOR('S', 0xb7, fs_image_stats);

static_assert(sizeof(fragment_stats) == 112);
inline constexpr unsigned fs_fragment_ioctl = _IOR('S', 0xb8, fragment_stats);

// Restricted ioctl on the mount root. Input data is the absolute path
// within the volume. Output is raw bytes for read or newline-delimited
// JSON. Fetch the remainder of a report with next and its returned token.
struct fs_history_control
{
    enum class operation : std::uint32_t
    {
        points,
        point,
        list,
        stat,
        read,
        missing,
        keep,
        keeps,
        release,
        next
    };
    operation action = operation::points;
    std::uint32_t kept = 0;
    std::uint64_t id = 0, offset = 0, length = 0, token = 0;
    std::uint32_t size = 0, failed = 0;
    std::array<char, 12288> data{};
};

static_assert(sizeof(fs_history_control) == 12336);
inline constexpr unsigned fs_history_ioctl = _IOWR('S', 0xb6, fs_history_control);
} // namespace tau::shora
