#pragma once

#include <algorithm>
#include <cstdint>

namespace tau::shora::cli
{
// One admission clock for all write queues. Units are nanoseconds
// and credits for distinct one-page overwrites, including framing.
class retirement_clock
{
    std::uint64_t frame_ns_ = 351000; // 2,850/s until the first measurement
    std::uint64_t start_ = 0, estimate_ = 0, next_ = 0;

public:
    void begin(std::uint64_t now, std::uint64_t frames)
    {
        start_ = now;
        estimate_ = frame_ns_ * frames;
    }

    void finish(std::uint64_t now, std::uint64_t frames)
    {
        if (frames)
        {
            const auto sample = std::clamp<std::uint64_t>((now - start_) / frames, 10000, 20000000);
            frame_ns_ = frames >= 512 ? sample : (3 * frame_ns_ + sample) / 4;
        }
        estimate_ = 0;
        next_ = now; // Turn completion wakes all outstanding reservations.
    }

    std::uint64_t reserve(std::uint64_t now, std::uint64_t room)
    {
        // Allow a quarter turn of error even after the predicted end.
        // Hold back a queue of 32 writers that may have passed this
        // check but have yet to spend their credits.
        const auto left = estimate_ - std::min(estimate_, now - start_) + estimate_ / 4;
        const auto target = left / frame_ns_ + 32;
        if (room >= 2 * target)
        {
            next_ = now;
            return 0;
        }
        // Ramp from zero cost to the measured cost over the last
        // turn of slack. Below that, spread the remaining credits
        // across the predicted wait for the first release.
        const auto spacing = room >= target ? frame_ns_ * (2 * target - room) / target
                                            : std::max(frame_ns_, left / (room > 32 ? room - 32 : 1));
        const auto due = std::max(now, next_);
        next_ = due + std::min<std::uint64_t>(spacing, 10000000);
        return due - now;
    }
};

// Sample only at scheduling boundaries. A single small HDD read can
// be a depth-one seek stream even when its measured bandwidth is tiny.
class drive_load
{
    std::uint64_t time_ = 0, bytes_ = 0, reads_ = 0, direct_ = 0;
    std::uint64_t busy_until_ = 0, stream_until_ = 0, seeks_until_ = 0;
    std::uint64_t traffic_ = 0, peak_room_ = 0;
    bool draining_ = false;
    std::uint64_t first_ = 0, changed_ = 0, visible_ = 0;

public:
    void sample(
        std::uint64_t now,
        std::uint64_t bytes,
        std::uint64_t reads,
        std::uint64_t inflight,
        std::uint64_t direct
    )
    {
        const auto elapsed = now - time_;
        const auto input = bytes - bytes_;
        const auto output = direct - std::min(direct, direct_);
        // A completed large read can fan out into small member
        // commands. With reads still outstanding, use their mean
        // size so a queue of independent seeks keeps its protection.
        const auto count = reads - reads_;
        constexpr auto small = 128ULL * 1024;
        if ((count && input <= small) || (inflight && (!count || input <= count * small)))
        {
            seeks_until_ = now + (now < seeks_until_ ? 160 : 64);
        }
        // A native barrier can take longer than the sample window.
        // Give resumed appends a fresh sample before starting another
        // checkpoint. Pressure and page deadlines still take precedence.
        if (output && now >= stream_until_ && !draining_)
        {
            first_ = 0;
        }
        if (input || output)
        {
            traffic_ += input + output;
            stream_until_ = now + 96;
        }
        // A single 1 MiB sample in an 8 ms tick looks like 125 MiB/s
        // even when the client issues one every 25 ms.
        if (elapsed >= 40)
        {
            const auto rate = traffic_ * 1000 / elapsed;
            if (rate >= (now < busy_until_ ? 80ULL : 128ULL) * 1024 * 1024)
            {
                busy_until_ = now + 64;
            }
            time_ = now;
            traffic_ = 0;
        }
        bytes_ = bytes;
        reads_ = reads;
        direct_ = direct;
    }

    // Millisecond clocks. Leave a short tail for a second touch while
    // a burst is still filling the next pack. Small rings cannot buffer
    // a group, so retain their original cold trigger.
    bool defer(
        std::uint64_t now,
        std::uint64_t visible,
        std::uint64_t cold,
        std::uint64_t room,
        std::uint64_t previous_ms,
        bool half_full = false
    )
    {
        if (!first_)
        {
            first_ = now;
        }
        if (visible != visible_)
        {
            visible_ = visible;
            changed_ = now;
        }
        peak_room_ = std::max(peak_room_, room);
        // Count actual overwrite credits, including a smaller index or
        // data arena. Refill past the trigger before yielding completely.
        draining_ = half_full || room <= peak_room_ / 2 || (draining_ && room < peak_room_ * 3 / 5);
        constexpr std::uint64_t group = 16384;
        if (room <= 2 * std::min(group, std::max<std::uint64_t>(64, cold)))
        {
            return false;
        }
        // A fast stream can keep busy_until_ ahead of us forever. The
        // first sample after replay can already be above half a ring.
        if (draining_ && !quiet(now) && now - first_ >= previous_ms * std::min(2 * room, peak_room_) / peak_room_)
        {
            return false;
        }
        if (now < seeks_until_)
        {
            return true;
        }
        // At startup there is no measured turn to cover the first
        // bandwidth sample. Give direct traffic one sampling interval.
        const auto grace = direct_ ? std::max<std::uint64_t>(40, previous_ms) : previous_ms;
        if (now < busy_until_ || (now < stream_until_ && now - first_ < grace))
        {
            return true;
        }
        return cold < group + 1024 && now - changed_ < 48 && now - first_ < 1000;
    }

    void started()
    {
        first_ = 0;
    }

    bool quiet(std::uint64_t now) const
    {
        return now >= std::max({busy_until_, stream_until_, seeks_until_});
    }
};
} // namespace tau::shora::cli
