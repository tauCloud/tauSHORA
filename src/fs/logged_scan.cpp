#include "logged_state.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>

namespace tau::shora
{
namespace
{
const bool trace_scans = std::getenv("SHORA_SCAN_TRACE") != nullptr;
using timer = std::chrono::steady_clock;
constexpr std::size_t scan_bytes = 512_MiB;
constexpr std::size_t max_addresses = scan_bytes / page;

std::uint64_t thread_ns()
{
#if defined(CLOCK_THREAD_CPUTIME_ID)
    timespec time{};
    if (!clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time))
    {
        return time.tv_sec * 1'000'000'000ULL + time.tv_nsec;
    }
#endif
    return 0;
}

// Sample once per fill, outside the request guard. The cache and
// in-flight limits still apply if the host has no memory estimate.
std::size_t available()
{
#if defined(__linux__)
    std::ifstream info("/proc/meminfo");
    std::string name;
    std::size_t kib = 0;
    while (info >> name >> kib)
    {
        if (name == "MemAvailable:")
        {
            return std::bit_floor(std::min<std::size_t>(scan_bytes, kib * 1_KiB / 8));
        }
        info.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
    }
#endif
    return scan_bytes;
}
} // namespace

// Time only work inside the sequencer, including probes that unwind
// on a cold page. Allocate and report outside the sequencer.
struct logged_session::state::scan_job
{
    std::once_flag once;
    std::atomic<bool> cancelled{};
    using timing = std::pair<std::uint64_t, std::uint64_t>; // elapsed, thread CPU
    std::vector<timing> holds;
    timing probe{};

    struct sample
    {
        scan_job& job;
        timer::time_point start = trace_scans ? timer::now() : timer::time_point{};
        std::uint64_t cpu = trace_scans ? thread_ns() : 0;

        explicit sample(scan_job& owner)
            : job(owner)
        {
        }

        sample(const sample&) = delete;
        sample& operator=(const sample&) = delete;

        ~sample()
        {
            if (trace_scans && job.holds.size() < job.holds.capacity())
            {
                job.holds.emplace_back(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(timer::now() - start).count(),
                    thread_ns() - cpu
                );
            }
        }
    };

    void report(std::uint64_t length, bool success)
    {
        if (!trace_scans || holds.empty())
        {
            return;
        }
        const auto rank = holds.size() - 1 - holds.size() / 1000;
        std::ranges::sort(holds);
        const auto [longest, cpu] = holds.back();
        const auto p999 = holds[rank].first;
        std::ranges::sort(holds, {}, &timing::second);
        std::fprintf(
            stderr,
            "scan bytes=%zu holds=%zu p999_ns=%zu max_ns=%zu cpu_at_max_ns=%zu p999_cpu_ns=%zu max_cpu_ns=%zu "
            "cancelled=%d "
            "complete=%d\n",
            length,
            holds.size(),
            p999,
            longest,
            cpu,
            holds[rank].second,
            holds.back().second,
            static_cast<int>(cancelled.load()),
            static_cast<int>(success)
        );
    }
};

void logged_session::state::trim_scans()
{
    std::size_t bytes = 0;
    for (auto& stream : scans)
    {
        if (stream.job.expired() && (scans_paused || scan_tick - stream.used >= 1024))
        {
            stream = {};
        }
        bytes += stream.bytes;
    }
    array->scan_budget(std::min(bytes, scan_limit));
}

void logged_session::pause_scans(bool pause)
{
    auto& s = *state_;
    s.scans_paused = pause;
    if (pause)
    {
        for (auto& stream : s.scans)
        {
            if (auto job = stream.job.lock())
            {
                job->cancelled = true;
            }
        }
        s.trim_scans();
    }
}

// Track file offsets, including separate readers on one no-open inode.
// The arrival order of a queue of direct reads can have several holes.
std::function<void()> logged_session::state::scan_hint(std::uint64_t ino, std::uint64_t offset, std::size_t length)
{
    const auto cpu = trace_scans ? thread_ns() : 0;
    const auto started = trace_scans ? timer::now() : timer::time_point{};
    if (scans_paused || submitting || length > direct_limit || length % page || offset % page
        || array->store_.config().layout != raid_layout::raid10 || array->unit_ < page || array->unit_ > member_transfer
        || array->options_.stripe_cache_bytes < array->unit_ || !array->options_.readahead_window)
    {
        return {};
    }
    if (++scan_tick % 1024 == 0)
    {
        trim_scans();
    }
    auto* it = std::ranges::find_if(
        scans,
        [&](const auto& s)
        {
            return s.ino == ino && s.step == length && offset <= s.high + 16 * length
                   && s.high < offset + (s.bytes ? 32 : 16) * length && offset % length == s.high % length;
        }
    );
    if (it == scans.end())
    {
        it = std::ranges::min_element(scans, {}, [](const auto& s) { return s.job.expired() ? s.used : UINT64_MAX; });
        if (!it->job.expired())
        {
            return {};
        }
        *it = {ino, offset, length, scan_tick, 1};
        it->next_probe = offset + 2 * length;
        trim_scans();
        return {};
    }
    auto& s = *it;
    s.used = scan_tick;
    if (offset > s.high)
    {
        s.recent <<= (offset - s.high) / length;
        s.high = offset;
    }
    s.recent |= 1U << ((s.high - offset) / length);
    const auto join = [this, &s](const std::shared_ptr<scan_job>& job)
    {
        return [this, &s, job]
        {
            std::call_once(
                job->once,
                [&]
                {
                    const bool success = fill_scan(s, *job);
                    const auto length = s.end - s.first;
                    {
                        const std::scoped_lock guard(*request_mutex);
                        const scan_job::sample elapsed{*job};
                        s.job.reset();
                        if (!success || job->cancelled)
                        {
                            s.bytes = s.window = 0;
                            s.next_probe = s.high + 4_MiB;
                            trim_scans();
                        }
                    }
                    job->report(length, success);
                }
            );
        };
    };
    if (auto job = s.job.lock())
    {
        return offset >= s.first && offset < s.end ? join(job) : std::function<void()>{};
    }
    if ((s.bytes && offset < s.end) || offset < s.next_probe
        || (std::popcount(s.recent & 255U) < 4 && std::popcount(s.recent) < 12))
    {
        return {};
    }
    inode clean{};
    const auto& node = view(ino, clean);
    const auto bound = std::min(node.base_end, node.info.size);
    if (node.info.directory || offset >= bound || bound - offset < 4_MiB)
    {
        return {};
    }
    // Fast rejection costs one extent path, even if the sample
    // contains hundreds of runs. Count discontinuities in slices below.
    s.next_probe = s.high + 8_MiB;
    const auto& fs = physical(node);
    stripe_array::page_probe probe{loading};
    bool clean_run = false;
    try
    {
        fs.visit_range(
            fs.nodes_.at(ino),
            offset,
            offset + page,
            [&](const auto& run) { clean_run = run.end() >= offset + 1_MiB; },
            &probe
        );
    }
    catch (const stripe_array::page_probe::miss&)
    {
        // Resolve the cold path outside the guard.
        clean_run = false;
    }
    if (clean_run)
    {
        if (s.bytes)
        {
            s.bytes = s.window = 0;
            trim_scans();
        }
        return {};
    }
    const auto other =
        std::ranges::any_of(scans, [&](const auto& t) { return &t != &s && (t.bytes || !t.job.expired()); });
    const auto share = other ? scan_bytes / 2 : scan_bytes;
    // Allow for half-live shards and the rounding at both ends of
    // each pack. Stop doubling when the previous fill used half a share.
    const auto target = s.bytes > share / 2 ? s.window : std::max<std::size_t>(64_MiB, 2 * s.window);
    // A writer active across the last window competes for the same
    // drives. Limit wasted lookahead and the interval between replies.
    // Allow isolated log edits (including timestamp updates).
    const bool writing = s.bytes && space.visible - s.visible >= 8 && heat->size();
    s.visible = space.visible;
    s.window = writing ? 64_MiB : std::min(share / 2, target);
    s.first = s.bytes ? std::min(s.end, offset) : offset;
    s.end = std::min(bound, s.first + s.window);
    auto job = std::make_shared<scan_job>();
    s.job = job;
    if (trace_scans)
    {
        job->probe = {
            std::chrono::duration_cast<std::chrono::nanoseconds>(timer::now() - started).count(),
            thread_ns() - cpu
        };
    }
    return join(job);
}

// Only offsets and generations survive a guard handoff. As with a point
// hint, rewalk a cold path after fetching the missing page out of lock.
bool logged_session::state::fill_scan(scan_stream& stream, scan_job& job)
try
{
    using probe = stripe_array::page_probe;
    if (trace_scans)
    {
        // One wave per address in the worst case, plus mapping,
        // checksum and retry slices. No trace growth under the guard.
        job.holds.reserve(2 * max_addresses);
        job.holds.push_back(job.probe);
    }
    const auto budget = available();
    {
        const std::scoped_lock guard(*request_mutex);
        const scan_job::sample elapsed{job};
        scan_limit = budget;
        trim_scans();
        if (budget < 128_MiB || job.cancelled)
        {
            return false;
        }
        stream.window = std::min(stream.window, budget / 2);
        stream.end = std::min(stream.end, stream.first + stream.window);
    }
    probe pages{loading};
    std::vector<stripe_array::scan_address> addresses;
    addresses.reserve(max_addresses);
    const auto block = array->block_size();
    const auto unit = array->unit_ / block;
    unsigned misses = 0;
    unsigned breaks = 0;
    std::uint64_t next = UINT64_MAX;
    for (auto pos = stream.first; pos < stream.end && !job.cancelled;)
    {
        const auto before = addresses.size();
        const auto stop = std::min(stream.end, pos + 32_KiB);
        const auto prior = next;
        const auto count = breaks;
        try
        {
            const std::scoped_lock guard(*request_mutex);
            const scan_job::sample elapsed{job};
            if (submitting || job.cancelled)
            {
                return false;
            }
            inode clean{};
            const auto& node = view(stream.ino, clean);
            if (node.base_end < stream.end || node.info.size < stream.end)
            {
                return false;
            }
            const auto& fs = physical(node);
            const auto& item = fs.nodes_.at(stream.ino);
            fs.visit_range(
                item,
                pos,
                stop,
                [&](const auto& run)
                {
                    // Count a run and its proof edges only on the first
                    // slice it overlaps. Never retain a tree cursor.
                    if (pos != stream.first && run.offset < pos)
                    {
                        return;
                    }
                    const auto first = std::max(run.offset, pos);
                    const auto last = std::min(run.end(), stream.end);
                    const auto image = node.lower_image(first);
                    bool hole = false;
                    const auto edge = node.next_boundary(first, hole);
                    if ((hole && edge >= last)
                        || (image != node.pages.end() && image->first <= first
                            && image->first + image->second.length >= last))
                    {
                        return;
                    }
                    breaks += next != run.lba;
                    next = run.lba + run.physical() / block;
                    // Sliced mappings can still verify the original edges.
                    const auto start = run.proof_lba(fs.sectors_);
                    const auto through = start + run.proof_bytes() / block;
                    for (auto lba = start - start % unit; lba < through; lba += unit)
                    {
                        require(addresses.size() < max_addresses, errc::resource, "scan mapping limit");
                        addresses.emplace_back(lba, run.generation);
                    }
                },
                &pages
            );
            if (stop >= stream.first + 1_MiB && breaks < 8)
            {
                return false;
            }
            pos = stop;
        }
        catch (const probe::miss&)
        {
            addresses.resize(before);
            next = prior;
            breaks = count;
            if (++misses > 1024)
            {
                return false;
            }
            pages.pending->fetch();
        }
    }
    if (job.cancelled)
    {
        return false;
    }
    std::ranges::sort(addresses);
    addresses.erase(std::unique(addresses.begin(), addresses.end()), addresses.end());
    const auto bytes = addresses.size() * array->unit_;
    if (!bytes || bytes > budget)
    {
        return false;
    }
    // Re-resolve on each slice and before every group of commands.
    // The installer can replace the temporary reader at any handoff.
    const auto visit = [&](const stripe_array::scan_visit& fn)
    {
        const std::scoped_lock guard(*request_mutex);
        const scan_job::sample elapsed{job};
        if (submitting || job.cancelled || bytes > scan_limit)
        {
            return false;
        }
        inode clean{};
        const auto& node = view(stream.ino, clean);
        if (node.base_end < stream.end || node.info.size < stream.end)
        {
            return false;
        }
        if (stream.bytes != bytes)
        {
            stream.bytes = bytes;
            trim_scans();
        }
        return fn(physical(node).array_);
    };
    return array->read_scan(config.volume, addresses, pages, job.cancelled, visit);
}
catch (const std::system_error&)
{
    return false;
}
catch (const error&)
{
    return false;
}
catch (const std::bad_alloc&)
{
    return false;
}
} // namespace tau::shora
