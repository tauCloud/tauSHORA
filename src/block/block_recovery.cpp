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
    std::optional<std::uint32_t> replay_zone;
    std::vector<std::uint32_t> actual = used_;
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
        actual[zone] = static_cast<std::uint32_t>(count);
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
        require(actual[zone] >= used_[zone], errc::corrupt, "native log is shorter than its protected block summary");
        if (actual[zone] != used_[zone])
        {
            require(
                !replay_zone && actual[zone] - used_[zone] <= 32,
                errc::corrupt,
                "recovery exceeds one bounded native append"
            );
            replay_zone = zone;
            dirty = true;
        }
    }
    if (packed_ && replay_zone)
    {
        // Only a non-anchor group can commit its WP before the map root.
        // Unpublished payload has no certified header and is dead GC space.
        const auto zone = *replay_zone;
        require(
            pool_ && pool_->volumes().at(id_).extents.at(zone).group != 0,
            errc::corrupt,
            "packed anchor append and map watermark disagree"
        );
        used_[zone] = actual[zone];
        replay_zone.reset();
    }
    if (replay_zone)
    {
        auto zone = *replay_zone;
        auto first = used_[zone];
        auto count = actual[zone] - first;
        auto bytes = native_read(
            zones_[zone].start + static_cast<std::uint64_t>(first) * record_sectors_,
            count * record_sectors_
        );
        for (std::uint32_t i = 0; i < count; ++i)
        {
            auto record = decode_record(
                std::span(bytes).subspan(
                    static_cast<std::size_t>(i) * record_sectors_ * sector_,
                    static_cast<std::size_t>(record_sectors_) * sector_
                )
            );
            ++recovered_records_;
            require(
                sequence_ != std::numeric_limits<std::uint64_t>::max() && record.sequence == sequence_ + 1
                    && !recovery_overlay_.contains(record.lba),
                errc::corrupt,
                "noncontiguous or duplicate block replay suffix"
            );
            auto old = map_entry(record.lba);
            require(old.sequence <= watermark, errc::corrupt, "block map leads its recovery watermark");
            if (old.sequence)
            {
                require(
                    old.slot < used_[old.zone] && live_[old.zone],
                    errc::corrupt,
                    "replay predecessor exceeds committed log"
                );
                --live_[old.zone];
            }
            recovery_overlay_[record.lba] = {record.sequence, zone, first + i, record.discarded, crc32c(record.data)};
            ++live_[zone];
            sequence_ = record.sequence;
        }
        used_[zone] = actual[zone];
    }
    if (dirty && native_writable() && map_writable())
    {
        std::vector<paged_index::index_change> changes;
        changes.reserve(recovery_overlay_.size());
        for (const auto& [lba, entry] : recovery_overlay_)
        {
            changes.push_back({lba, map_value(entry)});
        }
        map_apply(changes, sequence_);
        recovery_overlay_.clear();
    }
}

block_recovery_stats block_volume::recovery_stats() const
{
    std::scoped_lock lock(mutex_);
    return {true, recovered_records_};
}
} // namespace tau::shora
