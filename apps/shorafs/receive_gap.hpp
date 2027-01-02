#pragma once

#include <algorithm>
#include <chrono>

namespace tau::shora::cli
{
// Learn only from waits for the next small packet. One long interval
// disarms polling, including the timeout after the last request.
class receive_gap
{
    using ns = std::chrono::nanoseconds;
    static constexpr ns maximum{50'000};
    ns average_{};
    unsigned short_ = 0;

public:
    void observe(ns gap)
    {
        if (gap > maximum)
        {
            *this = {};
            return;
        }
        average_ = short_ ? (3 * average_ + gap) / 4 : gap;
        short_ = std::min(3U, short_ + 1);
    }

    ns budget() const
    {
        return short_ == 3 ? std::min(maximum, 2 * average_ + ns{2000}) : ns{};
    }
};
} // namespace tau::shora::cli
