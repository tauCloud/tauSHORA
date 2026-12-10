#include <tau/shora/block/block_volume.hpp>
#include <tau/shora/pool/pool.hpp>

#include <algorithm>
#include <limits>

namespace tau::shora
{
byte_buffer block_volume::recovery_checkpoint(
    std::uint64_t sequence,
    const std::vector<std::uint32_t>& used,
    const std::vector<std::uint32_t>& live
) const
{
    require(
        zones_.size() <= 1024 && used.size() == zones_.size() && live.size() == zones_.size(),
        errc::bounds,
        "invalid recovery summary geometry"
    );
    encoder e;
    e.string("tauSHORA-block-recovery");
    e.u32(1);
    e.string(id_);
    e.u64(blocks_);
    e.u64(sequence);
    e.u32(sector_);
    e.u32(record_sectors_);
    e.u32(slots_);
    e.u32(static_cast<std::uint32_t>(zones_.size()));
    std::uint64_t total = 0;
    for (std::size_t i = 0; i < zones_.size(); ++i)
    {
        require(
            live[i] <= used[i] && used[i] <= slots_ && (i || (!used[i] && !live[i])),
            errc::corrupt,
            "invalid checkpoint segment counts"
        );
        total += live[i];
        e.u64(zones_[i].generation);
        e.u32(used[i]);
        e.u32(live[i]);
    }
    require(
        total <= blocks_ && e.bytes.size() <= paged_index::max_context,
        errc::bounds,
        "recovery summary exceeds its bound"
    );
    return e.bytes;
}

void block_volume::recover_checkpointed(std::span<const std::uint8_t> context)
{
    decoder d{context};
    require(
        d.string() == "tauSHORA-block-recovery" && d.u32() == 1 && d.string() == id_ && d.u64() == blocks_,
        errc::corrupt,
        "invalid block recovery summary identity"
    );
    const auto watermark = d.u64();
    sequence_ = watermark;
    require(
        d.u32() == sector_ && d.u32() == record_sectors_ && d.u32() == slots_ && d.u32() == zones_.size(),
        errc::corrupt,
        "invalid block recovery summary geometry"
    );
    std::vector<std::uint64_t> generations;
    std::uint64_t total = 0;
    for (std::size_t zone = 0; zone < zones_.size(); ++zone)
    {
        generations.push_back(d.u64());
        used_[zone] = d.u32();
        live_[zone] = d.u32();
        require(
            live_[zone] <= used_[zone] && used_[zone] <= slots_,
            errc::corrupt,
            "invalid block recovery segment counts"
        );
        total += live_[zone];
    }
    d.end();
    auto stats = pool_ ? pool_->index_stats(id_) : array_->index_stats("block/" + id_);
    require(
        !used_[0] && !live_[0] && generations[0] == zones_[0].generation && total <= blocks_ && total == stats.entries,
        errc::corrupt,
        "block summary disagrees with header or map population"
    );
    bool dirty = false;
    for (std::uint32_t zone = 1; zone < zones_.size(); ++zone)
    {
        const auto& report = zones_[zone];
        auto written = report.wp - report.start;
        require(
            report.state == zone_state::full || written % record_sectors_ == 0,
            errc::corrupt,
            "incomplete checkpointed block record"
        );
        auto count = report.state == zone_state::full ? static_cast<std::uint64_t>(slots_) : written / record_sectors_;
        require(count <= slots_, errc::corrupt, "checkpointed segment exceeds geometry");
        if (report.generation != generations[zone])
        {
            // A zero-live GC victim can reset after the last map publication.
            // Before another acknowledged append its new generation is included
            // in that append's root. Thus only one unrecorded reset is possible.
            require(
                generations[zone] != std::numeric_limits<std::uint64_t>::max()
                    && report.generation == generations[zone] + 1 && !live_[zone] && used_[zone],
                errc::corrupt,
                "unaccounted live segment generation change"
            );
            used_[zone] = 0;
            dirty = true;
        }
        require(count >= used_[zone], errc::corrupt, "native log is shorter than its protected block summary");
        if (count != used_[zone])
        {
            // Records the durable map never published are dead space, whatever group holds the zone
            // now (a pool move may have carried it to group 0). On one array, and in group 0, a record
            // and its map change share one transaction (J3), so only a pool data group can commit
            // records ahead of the map: it writes them with FUA, and their map change in group 0 waits
            // for a pool FLUSH (RFC 0023 5.4). No completed FLUSH covered them, so 2.3 allows the old
            // values. Dead space is never read; GC reclaims it.
            dead_records_ += count - used_[zone];
            used_[zone] = static_cast<std::uint32_t>(count);
            dirty = true;
        }
    }
    if (dirty && native_writable() && map_writable())
    {
        map_apply({}, sequence_);
    }
}

block_recovery_stats block_volume::recovery_stats() const
{
    std::scoped_lock lock(mutex_);
    return {true, 0, dead_records_};
}
} // namespace tau::shora
