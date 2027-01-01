#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>

namespace tau::shora
{
// The control reply contains totals only. A worker keeps one private
// sample across guard drops and publishes it under the request mutex.
struct log_interval
{
    std::uint64_t count = 0, ns = 0;

    void add(std::uint64_t elapsed)
    {
        ++count;
        ns += elapsed;
    }
};

struct log_credit
{
    std::uint64_t minimum = UINT64_MAX, peak_percent = 0;

    unsigned observe(std::uint64_t used, std::uint64_t capacity)
    {
        minimum = std::min(minimum, capacity - std::min(used, capacity));
        const auto percent = capacity ? 100 * used / capacity : 0;
        peak_percent = std::max(peak_percent, percent);
        return static_cast<unsigned>(percent);
    }
};

struct log_credits
{
    log_credit ring_bytes, frames, append_pages, slots;
};

enum class log_stage
{
    select,
    commit_before,
    freeze,
    replay,
    pack,
    tree,
    seal,
    append,
    index_build,
    invalidate,
    index_write,
    flush,
    index_compare,
    certificate,
    paths,
    pack_check,
    refresh,
    retire,
    commit_after,
    floor,
    cleanup,
    maintenance,
    fold,
    count
};

using log_stages = std::array<log_interval, static_cast<std::size_t>(log_stage::count)>;

struct log_turn
{
    log_stages stages{};
    std::uint64_t since = 0;
    log_stage current = log_stage::select;

    void next(log_stage stage)
    {
        if (since)
        {
            const auto now = std::chrono::steady_clock::now().time_since_epoch();
            end(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
            current = stage;
        }
    }

    void end(std::uint64_t now)
    {
        stages[static_cast<std::size_t>(current)].add(now - since);
        since = now;
    }
};

struct log_profile
{
    log_interval turns, gap, pacing, refused;
    std::uint64_t cpu_ns = 0;
    // Upper bounds in installed pages, including commit-only turns.
    static constexpr std::array<std::uint64_t, 7> limits{0, 64, 1024, 2560, 4096, 8192, 16384};
    std::array<std::uint64_t, limits.size() + 1> sizes{};
    log_stages stages{};

    void add(const log_turn& turn, std::uint64_t wall, std::uint64_t cpu, std::uint64_t pages)
    {
        turns.add(wall);
        cpu_ns += cpu;
        ++sizes[std::lower_bound(limits.begin(), limits.end(), pages) - limits.begin()];
        for (std::size_t i = 0; i < stages.size(); ++i)
        {
            stages[i].ns += turn.stages[i].ns;
            stages[i].count += turn.stages[i].count;
        }
    }
};
} // namespace tau::shora
