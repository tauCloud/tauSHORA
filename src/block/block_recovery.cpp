#include <tau/shora/block/block_volume.hpp>
#include <tau/shora/pool/pool.hpp>
#include <algorithm>
#include <limits>

namespace tau::shora {
Bytes BlockVolume::recovery_checkpoint(std::uint64_t sequence,const std::vector<std::uint32_t>& used,
                                       const std::vector<std::uint32_t>& live) const {
    require(zones_.size()<=1024 && used.size()==zones_.size() && live.size()==zones_.size(),Errc::bounds,"invalid recovery summary geometry");
    Encoder e; e.string("tauSHORA-block-recovery"); e.u32(1); e.string(id_); e.u64(blocks_); e.u64(sequence);
    e.u32(sector_); e.u32(record_sectors_); e.u32(slots_); e.u32(static_cast<std::uint32_t>(zones_.size()));
    std::uint64_t total=0;
    for (std::size_t i=0;i<zones_.size();++i) {
        require(live[i]<=used[i] && used[i]<=slots_ && (i || (!used[i] && !live[i])),Errc::corrupt,"invalid checkpoint segment counts");
        total+=live[i]; e.u64(zones_[i].generation); e.u32(used[i]); e.u32(live[i]);
    }
    require(total<=blocks_ && e.bytes.size()<=PagedIndex::max_context,Errc::bounds,"recovery summary exceeds its bound");
    return e.bytes;
}
void BlockVolume::recover_checkpointed(std::span<const std::uint8_t> context) {
    Decoder d{context};
    require(d.string()=="tauSHORA-block-recovery" && d.u32()==1 && d.string()==id_ && d.u64()==blocks_,Errc::corrupt,"invalid block recovery summary identity");
    const auto watermark=d.u64(); sequence_=watermark;
    require(d.u32()==sector_ && d.u32()==record_sectors_ && d.u32()==slots_ && d.u32()==zones_.size(),Errc::corrupt,"invalid block recovery summary geometry");
    std::vector<std::uint64_t> generations; std::uint64_t total=0;
    for (std::size_t zone=0;zone<zones_.size();++zone) {
        generations.push_back(d.u64()); used_[zone]=d.u32(); live_[zone]=d.u32();
        require(live_[zone]<=used_[zone] && used_[zone]<=slots_,Errc::corrupt,"invalid block recovery segment counts");
        total+=live_[zone];
    }
    d.end();
    auto stats=pool_?pool_->index_stats(id_):array_->index_stats("block/"+id_);
    require(!used_[0] && !live_[0] && generations[0]==zones_[0].generation && total<=blocks_ && total==stats.entries,
            Errc::corrupt,"block summary disagrees with header or map population");
    bool dirty=false; std::optional<std::uint32_t> replay_zone;
    std::vector<std::uint32_t> actual=used_;
    for (std::uint32_t zone=1;zone<zones_.size();++zone) {
        const auto& report=zones_[zone]; auto written=report.wp-report.start;
        require(report.state==ZoneState::full || written%record_sectors_==0,Errc::corrupt,"incomplete checkpointed block record");
        auto count=report.state==ZoneState::full?std::uint64_t(slots_):written/record_sectors_;
        require(count<=slots_,Errc::corrupt,"checkpointed segment exceeds geometry"); actual[zone]=static_cast<std::uint32_t>(count);
        if (report.generation!=generations[zone]) {
            // A zero-live GC victim can reset after the last map publication.
            // Before another acknowledged append its new generation is included
            // in that append's root. Thus only one unrecorded reset is possible.
            require(generations[zone]!=std::numeric_limits<std::uint64_t>::max() && report.generation==generations[zone]+1 &&
                    !live_[zone] && used_[zone],Errc::corrupt,"unaccounted live segment generation change");
            used_[zone]=0; dirty=true;
        }
        require(actual[zone]>=used_[zone],Errc::corrupt,"native log is shorter than its protected block summary");
        if (actual[zone]!=used_[zone]) {
            require(!replay_zone && actual[zone]-used_[zone]<=32,Errc::corrupt,"recovery exceeds one bounded native append");
            replay_zone=zone; dirty=true;
        }
    }
    if (packed_ && replay_zone) {
        // Only a non-anchor group can commit its WP before the map root.
        // Unpublished payload has no certified header and is dead GC space.
        const auto zone = *replay_zone;
        require(pool_ && pool_->volumes().at(id_).extents.at(zone).group != 0, Errc::corrupt,
                "packed anchor append and map watermark disagree");
        used_[zone] = actual[zone];
        replay_zone.reset();
    }
    if (replay_zone) {
        auto zone=*replay_zone,first=used_[zone],count=actual[zone]-first;
        auto bytes=native_read(zones_[zone].start+std::uint64_t(first)*record_sectors_,count*record_sectors_);
        for (std::uint32_t i=0;i<count;++i) {
            auto record=decode_record(std::span(bytes).subspan(std::size_t(i)*record_sectors_*sector_,record_sectors_*sector_));
            ++recovered_records_;
            require(sequence_!=std::numeric_limits<std::uint64_t>::max() && record.sequence==sequence_+1 && !recovery_overlay_.contains(record.lba),
                    Errc::corrupt,"noncontiguous or duplicate block replay suffix");
            auto old=map_entry(record.lba);
            require(old.sequence<=watermark,Errc::corrupt,"block map leads its recovery watermark");
            if (old.sequence) {
                require(old.slot<used_[old.zone] && live_[old.zone],Errc::corrupt,"replay predecessor exceeds committed log");
                --live_[old.zone];
            }
            recovery_overlay_[record.lba]={record.sequence,zone,first+i,record.discarded,crc32c(record.data)};
            ++live_[zone]; sequence_=record.sequence;
        }
        used_[zone]=actual[zone];
    }
    if (dirty && native_writable() && map_writable()) {
        std::vector<PagedIndex::Change> changes;
        for (const auto& [lba,entry]:recovery_overlay_) changes.push_back({lba,map_value(entry)});
        map_apply(changes,sequence_); recovery_overlay_.clear();
    }
}
BlockRecoveryStats BlockVolume::recovery_stats() const {
    std::lock_guard lock(mutex_); return {checkpointed_,recovered_records_};
}
}
