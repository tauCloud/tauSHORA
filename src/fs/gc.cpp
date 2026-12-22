#include <tau/shora/fs/shora_fs.hpp>

#include <algorithm>
#include <chrono>

namespace tau::shora
{
namespace
{
std::uint64_t used(const stripe_zone_report& zone)
{
    return zone.wp - zone.start;
}

std::uint64_t available(const stripe_zone_report& zone)
{
    return zone.capacity - used(zone);
}
} // namespace

std::vector<std::uint64_t> shora_fs::live_sectors() const
{
    std::vector<std::uint64_t> live(streams_.size());
    for (const auto& entry : nodes_)
    {
        for (const auto& part : entry.second.data)
        {
            const auto& run = part.second;
            live.at(run.lba / zone_length_) += run.physical() / array_.block_size();
        }
    }
    return live;
}

shora_fs::statistics shora_fs::stats() const
{
    auto result = counters_;
    auto zones = array_.report_volume(volume_);
    for (const auto& z : zones)
    {
        result.capacity += z.capacity * array_.block_size();
        result.written += used(z) * array_.block_size();
    }
    for (const auto& entry : nodes_)
    {
        result.live += entry.second.info.allocated;
    }
    if (zones.size() >= 4)
    {
        result.reserve = zones.front().capacity * array_.block_size();
    }
    return result;
}

std::vector<shora_fs::append> shora_fs::place(std::span<const std::uint8_t> bytes, stream kind)
{
    const auto limits = array_.journal_layout();
    const auto keep = streams_.size() >= 4 ? 1U : 0U;
    const auto active_limit = std::min(limits.logical_max_open, limits.logical_max_active);
    for (std::size_t attempt = 0; attempt <= streams_.size(); ++attempt)
    {
        auto zones = array_.report_volume(volume_);
        std::vector<std::size_t> same;
        std::vector<std::size_t> other;
        std::vector<std::size_t> empty;
        for (std::size_t i = 0; i < zones.size(); ++i)
        {
            if (!used(zones[i]))
            {
                empty.push_back(i);
            }
            else if (available(zones[i]))
            {
                (streams_[i] == kind || streams_[i] == stream::unknown ? same : other).push_back(i);
            }
        }
        // Leave a complete evacuation target. Under pressure let either
        // stream use the other's tail before refusing a foreground write.
        if (empty.size() >= keep)
        {
            empty.resize(empty.size() - keep);
            if (!keep || active_limit < 3 || other.size() > 1)
            {
                same.insert(same.end(), other.begin(), other.end());
                other.clear();
            }
            same.insert(same.end(), empty.begin(), empty.end());
            same.insert(same.end(), other.begin(), other.end());
            auto left = bytes;
            std::vector<append> plan;
            for (auto i : same)
            {
                auto& zone = zones[i];
                while (!left.empty() && available(zone))
                {
                    auto n = std::min<std::uint64_t>({left.size(), run_bytes, available(zone) * array_.block_size()});
                    plan.push_back({zone.wp, left.first(n)});
                    zone.wp += n / array_.block_size();
                    left = left.subspan(n);
                }
                if (left.empty())
                {
                    return plan;
                }
            }
        }
        if (!attempt)
        {
            ++counters_.pressure;
            auto space = stats();
            if (bytes.size() > space.capacity - space.reserve
                || space.live > space.capacity - space.reserve - bytes.size())
            {
                break;
            }
        }
        if (attempt == streams_.size() || !collect())
        {
            break;
        }
    }
    ++counters_.refused;
    throw error(errc::no_space, "insufficient append space after collection");
}

bool shora_fs::collect()
{
    require(writable_, errc::read_only, "read-only filesystem");
    const auto zones = array_.report_volume(volume_);
    const auto live = live_sectors();
    const auto n = zones.size();
    std::size_t victim = n;
    std::size_t dest = n;
    std::uint64_t gain = 0;
    // A partially evacuated zone is eligible again after replay. Its
    // remaining records always fit in the original destination's tail.
    for (std::size_t i = 0; i < n; ++i)
    {
        require(live[i] <= used(zones[i]), errc::corrupt, "live extent beyond write pointer");
        auto dead = used(zones[i]) - live[i];
        if (!dead)
        {
            continue;
        }
        if (!live[i])
        {
            victim = i;
            dest = n;
            gain = dead;
            break;
        }
        if (dead <= gain)
        {
            continue;
        }
        auto target = n;
        for (std::size_t j = 0; j < n; ++j)
        {
            if (j == i || available(zones[j]) < live[i])
            {
                continue;
            }
            if (target == n || available(zones[j]) < available(zones[target]))
            {
                target = j;
            }
        }
        if (target != n)
        {
            victim = i;
            dest = target;
            gain = dead;
        }
    }
    if (victim == n)
    {
        return false;
    }

    using timer = std::chrono::steady_clock;
    auto start = timer::now();

    struct reference
    {
        std::uint64_t owner;
        extent* run;
        std::uint32_t link;
    };

    std::vector<reference> moves;
    for (auto& [ino, item] : nodes_)
    {
        for (auto it = item.data.begin(); it != item.data.end(); ++it)
        {
            if (it->second.lba / zone_length_ != victim)
            {
                continue;
            }
            auto next = std::next(it);
            moves.push_back({ino, &it->second, next == item.data.end() ? none : next->second.slot});
        }
    }
    // Read the source in physical order. Pack small live extents from
    // different files into a single indexed append, keeping their slots.
    std::ranges::sort(moves, {}, [](const reference& r) { return r.run->lba; });
    if (!moves.empty())
    {
        auto pos = zones[dest].wp;
        for (std::size_t at = 0; at < moves.size();)
        {
            edit tx(*this);
            byte_buffer pack;
            std::vector<extent> replacements;
            auto start = at;
            while (at < moves.size() && pack.size() + moves[at].run->physical() <= run_bytes)
            {
                auto& ref = moves[at++];
                auto next = *ref.run;
                auto bytes = fetch(next);
                next.lba = pos + pack.size() / array_.block_size();
                next.generation = zones[dest].generation;
                pack.insert(pack.end(), bytes.begin(), bytes.end());
                tx.put_extent(ref.owner, next, ref.link);
                replacements.push_back(next);
            }
            const append piece{pos, pack};
            tx.publish(std::span(&piece, 1));
            for (std::size_t i = 0; i < replacements.size(); ++i)
            {
                *moves[start + i].run = replacements[i];
            }
            pos += pack.size() / array_.block_size();
            counters_.relocated += pack.size();
            ++counters_.packed_writes;
        }
        // Surviving records are colder than the latest overwritten pages.
        streams_[dest] = stream::cold;
    }
    // Covers unlinks and truncates even when the victim had no live data.
    // A failed barrier must never be followed by a reset.
    auto barrier = timer::now();
    sync();
    auto reset = timer::now();
    require(live_sectors()[victim] == 0, errc::corrupt, "collection left a live reference");
    array_.manage_volume(volume_, static_cast<std::uint32_t>(victim), zone_op::reset, lease_);
    auto done = timer::now();
    counters_.move_us += std::chrono::duration_cast<std::chrono::microseconds>(barrier - start).count();
    counters_.barrier_us += std::chrono::duration_cast<std::chrono::microseconds>(reset - barrier).count();
    counters_.reset_us += std::chrono::duration_cast<std::chrono::microseconds>(done - reset).count();
    streams_[victim] = stream::unknown;
    ++counters_.resets;
    counters_.reclaimed += gain * array_.block_size();
    return true;
}
} // namespace tau::shora
