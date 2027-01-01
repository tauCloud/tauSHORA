// Queueing sensitivity, not a device simulator. Use full-turn rates
// from the member model and vary how much incoming traffic they see.
#include "../apps/shorafs/log_policy.hpp"

#include <array>
#include <deque>
#include <iostream>
#include <vector>

namespace
{
using namespace tau::shora::cli;
using ns = std::uint64_t;
constexpr ns second = 1000000000;
constexpr ns ms = second / 1000;
constexpr ns group = 16384;
constexpr ns capacity = 510ULL * 1819; // 4 GiB, 512 B, fully funded arena

struct model
{
    ns retirement = 0;
    bool legacy = false;
    retirement_clock clock{};
    drive_load load{};
    ns now = 1, due = UINT64_MAX, active = 0, backlog = 0, accepted = 0, stalls = 0;
    ns old_next = 0, cost = 4000000, started = 0;
    std::array<std::vector<ns>, 3> latency{};

    void advance(ns end)
    {
        while (due <= end)
        {
            now = due;
            if (active)
            {
                clock.finish(now, active);
                const auto sample = std::clamp<ns>((now - started) / active, 10000, 20000000);
                cost = active >= 512 ? sample : (3 * cost + sample) / 4;
                backlog -= active;
                active = 0;
            }
            if (backlog < 64)
            {
                due = UINT64_MAX;
            }
            else if (!legacy && load.defer(now / ms + 1, accepted, backlog, capacity - backlog, 0))
            {
                due += 8 * ms;
            }
            else
            {
                load.started();
                started = now;
                const auto budget = std::min(group, backlog);
                clock.begin(now, budget);
                active = std::min(budget, 4096 + capacity - backlog);
                // RFC 0052 fixed positioning and barrier charge. Scale
                // the transfer term to the specified full-turn rate.
                due += 180 * ms + (group * second / retirement - 180 * ms) * active / group;
            }
        }
        now = end;
    }

    ns delay()
    {
        if (!legacy)
        {
            return std::min(clock.reserve(now, capacity - backlog), due - now);
        }
        const auto percent = backlog * 100 / capacity;
        if (percent <= 50)
        {
            return 0;
        }
        const auto excess = std::min<ns>(35, percent - 50);
        const auto wait = std::max(old_next, now) - now;
        old_next = now + wait + std::min<ns>(10 * ms, cost * excess * excess * excess / (35ULL * 35 * 35));
        return wait;
    }

    // Fixed offered interval, up to 32 outstanding. No catch-up traffic.
    // Charge only the gate and any actual wait for unlocked credits.
    ns burst(ns rate, ns seconds)
    {
        const auto before = accepted;
        const auto end = now + seconds * second;
        const auto full = rate > retirement ? now + capacity * second / (rate - retirement) : UINT64_MAX;
        ns offer = now;
        ns remainder = 0;
        std::deque<std::pair<ns, ns>> queue;
        while (offer < end || !queue.empty())
        {
            if (offer < end && queue.size() < 32 && (queue.empty() || offer < queue.front().first))
            {
                advance(std::max(now, offer));
                const auto ready = now + delay();
                queue.emplace_back(std::max(ready, queue.empty() ? now : queue.back().first), now);
                remainder += second;
                offer = now + remainder / rate;
                remainder %= rate;
                continue;
            }
            const auto [ready, arrival] = queue.front();
            queue.pop_front();
            advance(std::max(now, ready));
            if (backlog == capacity)
            {
                ++stalls;
                advance(due);
            }
            if (++backlog == 64)
            {
                due = now;
            }
            ++accepted;
            const unsigned bin = arrival + second < full ? 0 : arrival - std::min(arrival, second) <= full ? 1 : 2;
            latency[bin].push_back(now - arrival);
            offer = std::max(offer, now);
        }
        advance(std::max(now, end));
        return accepted - before;
    }

    void run(ns rate, ns seconds)
    {
        const auto first = burst(rate, seconds);
        const auto peak = backlog;
        std::cout << (legacy ? "old" : "new") << ',' << retirement << ',' << rate << ',' << seconds << ',' << first
                  << ',' << peak;
        for (auto& times : latency)
        {
            std::ranges::sort(times);
            for (const auto percentile : {50U, 95U, 99U, 100U})
            {
                std::cout << ',' << (times.empty() ? 0 : times[(times.size() - 1) * percentile / 100] / 1000);
            }
            times.clear();
        }
        advance(now + 30 * second);
        std::cout << ',' << backlog << ',' << burst(rate, seconds) << ',' << stalls << '\n';
    }
};
} // namespace

int main()
{
    std::cout << "policy,service,rate,seconds,first,backlog,b50,b95,b99,bmax,at50,at95,at99,atmax,"
                 "after50,after95,after99,aftermax,idle,second,refused\n";
    for (const auto speed : {2850U, 12000U, 30000U})
    {
        for (const auto old : {true, false})
        {
            for (const auto rate : {10000U, 30000U, 100000U})
            {
                for (const auto duration : {10U, 30U, 60U})
                {
                    model{.retirement = speed, .legacy = old}.run(rate, duration);
                }
            }
            model{.retirement = speed, .legacy = old}.run(100000, 300);
        }
    }
}
