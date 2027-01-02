#include "scan_plan.hpp"
#include "stripe_internal.hpp"

namespace tau::shora
{
void stripe_array::scan_budget(std::size_t extra) const
{
    const std::scoped_lock lock(reads_->mutex);
    reads_->extra = extra;
    if (reads_->fragment_held > extra)
    {
        reads_->changed.notify_all();
    }
}

bool stripe_array::read_scan(
    const std::string& id,
    std::span<const scan_address> addresses,
    page_probe& probe,
    const std::atomic<bool>& cancelled,
    const std::function<bool(const scan_visit&)>& visit
) const
{
    struct shard
    {
        read_state::key key;
        std::uint32_t primary, crc;
        std::uint64_t at, logical;
    };

    auto& reads = *reads_;
    const auto pairs = store_.config().data_members();
    const auto width = stripe_bytes();
    const auto band_bytes = checked_mul(geometry_.zone_blocks, geometry_.block_size);
    const auto usable = [&]
    {
        return !maintenance_ && !rebuild_ && reads.limit >= unit_
               && std::ranges::all_of(devices_, [](const auto& d) { return d != nullptr; });
    };
    std::vector<shard> shards;
    shards.reserve(addresses.size());
    // Save only complete keys, physical positions and checksums. A cold
    // page can replace the reader. Retry just the unconsumed address.
    auto rest = addresses;
    const auto map = [&](const stripe_array& source)
    {
        const std::shared_lock state(source.sync_->state);
        source.require_live();
        if (!usable())
        {
            return false;
        }
        const auto& zones = source.volume(id);
        std::uint64_t logical = UINT64_MAX;
        zone_mapping zone;
        for (unsigned n = 0; n < 8 && !rest.empty(); ++n, rest = rest.subspan(1))
        {
            const auto [lba, generation] = rest.front();
            if (lba / zone_blocks() != logical)
            {
                logical = lba / zone_blocks();
                if (logical >= zones.size())
                {
                    return false;
                }
                zone = source.snapshot(zones[logical]);
            }
            const auto pos = (lba % zone_blocks()) * geometry_.block_size;
            const auto stripe = pos / width;
            if (generation != zone.generation || stripe >= stripe_count(zone))
            {
                continue;
            }
            const auto d = static_cast<std::uint32_t>((pos % width) / unit_);
            const auto m = physical_slot(stripe, d);
            const auto sums = source.stripe_checksums(zone, stripe, &probe);
            if (sums[m] == sums[m + pairs])
            {
                const read_state::key key{zone.logical, zone.band, d, generation, stripe};
                shards.push_back({key, m, sums[m], zone.band * band_bytes + stripe * unit_, logical});
            }
        }
        return true;
    };
    unsigned misses = 0;
    while (!rest.empty())
    {
        try
        {
            if (cancelled || !visit(map))
            {
                return false;
            }
        }
        catch (const page_probe::miss&)
        {
            if (cancelled || ++misses > 1024)
            {
                return false;
            }
            probe.pending->fetch();
        }
    }

    // Help retire the previous window before checking shared edges.
    // No sequencer or pins while freeing buffers. Normal traffic
    // never has to make space for a speculative insert.
    {
        std::unique_lock lock(reads.mutex);
        while (reads.fragment_held > reads.extra && !cancelled)
        {
            reads.retire_fragments(lock);
        }
    }
    // Retain shared edges in their original partition.
    std::erase_if(
        shards,
        [&](const shard& s)
        {
            const std::scoped_lock lock(reads.mutex);
            const auto it = reads.index.find(s.key);
            if (it == reads.index.end() || it->second->crc != s.crc)
            {
                return false;
            }
            it->second->point = true;
            auto& list = it->second->policy == read_state::admission::fragment ? reads.fragments : reads.lru;
            list.splice(list.begin(), list, it->second);
            return true;
        }
    );
    std::ranges::sort(shards, {}, [](const shard& s) { return std::pair{s.primary, s.at}; });
    const auto lanes = detail::scan_plan(shards, pairs, unit_, band_bytes);
    {
        const std::scoped_lock lock(reads.mutex);
        if (!reads.logged_fills)
        {
            reads.logged_fills = std::make_unique<io::engine>(io::backend::threads);
        }
        auto& first = reads.issuers.front();
        if (!first.thread.joinable())
        {
            first.thread = std::thread([&reads, &first] { reads.issue(first); });
        }
        ++reads.fragment_windows;
        reads.fragment_peak_bytes = std::max<std::uint64_t>(reads.fragment_peak_bytes, addresses.size() * unit_);
    }
    auto& engine = *reads.logged_fills;
    for (std::size_t i = 0; !cancelled; ++i)
    {
        std::size_t bytes = 0;
        for (const auto& lane : lanes)
        {
            if (i < lane.size())
            {
                bytes += lane[i].count * unit_;
            }
        }
        if (!bytes)
        {
            return true;
        }
        // A piece never crosses a physical band. Sealed stripes are
        // immutable within a generation. Revalidate each piece against
        // the live volume before pinning, at most one pin per member.
        // No pin is held when returning to the sequencer.
        std::array<band_pin, 10> pins;
        const auto pin = [&](const stripe_array& source)
        {
            const std::shared_lock state(source.sync_->state);
            source.require_live();
            if (!usable())
            {
                return false;
            }
            const auto& zones = source.volume(id);
            for (std::size_t m = 0; m < devices_.size(); ++m)
            {
                if (i >= lanes[m].size())
                {
                    continue;
                }
                const auto [first, n] = lanes[m][i];
                const auto& s = shards[first];
                if (s.logical >= zones.size() || zones[s.logical] != s.key.zone)
                {
                    return false;
                }
                const auto zone = source.snapshot(s.key.zone);
                if (zone.generation != s.key.generation || zone.band != s.key.band
                    || s.key.stripe + n > stripe_count(zone))
                {
                    return false;
                }
                pins[m] = band_pin(bands_, zone.band);
            }
            return true;
        };
        if (!visit(pin))
        {
            return false;
        }
        if (!reads.charge(bytes))
        {
            return false;
        }

        struct wave
        {
            read_state& state;
            std::size_t charge;
            std::array<io::buffer, 10> buffers{};
            std::array<bool, 10> active{};

            ~wave()
            {
                for (std::size_t m = 0; m < active.size(); ++m)
                {
                    if (active[m])
                    {
                        --state.member_reads[m];
                    }
                }
                state.inflight -= charge;
            }
        } batch{reads, bytes};

        io::batch commands(engine);
        for (std::size_t m = 0; m < devices_.size(); ++m)
        {
            if (i < lanes[m].size())
            {
                const auto [first, n] = lanes[m][i];
                const auto at = shards[first].at;
                auto& buf = batch.buffers[m];
                buf = reads.buffers.acquire(n * unit_);
                commands.add_read(engine.queue_for(devices_[m]), at, buf.span());
                batch.active[m] = true;
                ++reads.member_reads[m];
                reads.last_end[m] = at + n * unit_;
            }
        }
        reads.member_requests += commands.size();
        reads.member_bytes += bytes;
        commands.run_each();
        std::size_t result = 0;
        for (std::size_t m = 0; m < devices_.size(); ++m)
        {
            if (batch.active[m] && commands.result(result++))
            {
                const auto [first, n] = lanes[m][i];
                auto& buf = batch.buffers[m];
                for (std::size_t j = 0; j < n; ++j)
                {
                    const auto& s = shards[first + j];
                    const auto part = buf.span().subspan(j * unit_, unit_);
                    if (crc32c(part) == s.crc)
                    {
                        reads.insert(s.key, s.crc, part, read_state::admission::fragment, true);
                        ++reads.prefetched;
                    }
                }
                reads.buffers.release(std::move(buf));
            }
        }
    }
    return false;
}
} // namespace tau::shora
