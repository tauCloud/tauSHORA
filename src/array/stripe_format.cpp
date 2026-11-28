#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/array/translated_volume.hpp>
#include <tau/shora/device/member_phase.hpp>
#include "stripe_internal.hpp"

#include <algorithm>
#include <bit>
#include <set>

namespace tau::shora
{
byte_buffer stripe_array::encode(const std::vector<zone_mapping>& zones) const
{
    encoder e;
    e.string("tauSHORA-native");
    e.u32(rotate_ ? 7 : compact_tails_ ? 6 : paged_checksums_ ? 5 : indexes_.empty() ? 3 : 4);
    e.u32(geometry_.block_size);
    e.u64(geometry_.zone_blocks);
    e.u64(geometry_.capacity_blocks);
    e.u32(geometry_.max_open);
    e.u32(geometry_.max_active);
    e.u32(physical_zones_);
    e.u32(unit_);
    e.u32(static_cast<std::uint32_t>(zones.size()));
    for (const auto& z : zones)
    {
        e.u64(z.generation);
        e.u8(static_cast<std::uint8_t>(z.state));
        e.u32(z.band);
        e.u32(static_cast<std::uint32_t>(stripe_count(z)));
        if (!paged_checksums_)
        {
            for (const auto& sums : z.checksums)
            {
                for (auto sum : sums)
                {
                    e.u32(sum);
                }
            }
        }
        e.u64(z.tail_version);
        e.u32(static_cast<std::uint32_t>(z.tail.size()));
        e.u32(crc32c(z.tail));
    }
    e.u32(static_cast<std::uint32_t>(volumes_.size()));
    for (const auto& [id, extents] : volumes_)
    {
        e.string(id);
        e.u32(static_cast<std::uint32_t>(extents.size()));
        for (auto extent : extents)
        {
            e.u32(extent);
        }
    }
    if (!indexes_.empty())
    {
        e.u32(static_cast<std::uint32_t>(indexes_.size()));
        for (const auto& [id, item] : indexes_)
        {
            e.string(id);
            e.string(item.owner);
            e.u64(item.offset);
            e.u32(item.pages);
            e.blob(item.root);
        }
    }
    if (rebuild_)
    {
        auto suffix = encode_rebuild(*rebuild_);
        e.bytes.insert(e.bytes.end(), suffix.begin(), suffix.end());
    }
    if (maintenance_)
    {
        auto suffix = encode_maintenance();
        e.bytes.insert(e.bytes.end(), suffix.begin(), suffix.end());
    }
    require(e.bytes.size() <= checkpoint_store::max_payload, errc::no_space, "native mapping/tail checkpoint is full");
    return e.bytes;
}

void stripe_array::decode()
{
    zones_.clear();
    volumes_.clear();
    indexes_.clear();
    rebuild_.reset();
    rebuild_scan_.reset();
    maintenance_.reset();
    maintenance_scan_.reset();
    decoder d{store_.payload()};
    require(d.string() == "tauSHORA-native", errc::unsupported, "not a native array checkpoint");
    auto version = d.u32();
    require(version >= 3 && version <= 7, errc::unsupported, "unsupported native checkpoint version");
    paged_checksums_ = version >= 5;
    rotate_ = version == 7;
    require(
        !rotate_ || store_.config().layout == raid_layout::raid5,
        errc::corrupt,
        "rotating placement on non-RAID5 array"
    );
    geometry_.block_size = d.u32();
    geometry_.zone_blocks = d.u64();
    geometry_.capacity_blocks = d.u64();
    geometry_.max_open = d.u32();
    geometry_.max_active = d.u32();
    physical_zones_ = d.u32();
    unit_ = d.u32();
    compact_tails_ = version == 6 || (rotate_ && physical_zones_ > 1024);
    geometry_.validate();
    require(unit_, errc::corrupt, "zero native stripe unit");
    auto count = d.u32();
    require(count && count <= 1024, errc::corrupt, "invalid native logical zone count");
    zones_.resize(count);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> tails;
    for (auto& z : zones_)
    {
        z.logical = static_cast<std::uint32_t>(&z - zones_.data());
        z.generation = d.u64();
        z.state = static_cast<zone_state>(d.u8());
        z.band = d.u32();
        auto stripes = d.u32();
        require(
            stripes <= checked_mul(geometry_.capacity_blocks, geometry_.block_size) / unit_
                && (paged_checksums_ || stripes <= checkpoint_store::max_payload / 4 / store_.config().members),
            errc::corrupt,
            "native stripe map too large"
        );
        z.sealed = stripes;
        for (std::uint32_t i = 0; !paged_checksums_ && i < stripes; ++i)
        {
            std::vector<std::uint32_t> sums;
            for (std::uint32_t m = 0; m < store_.config().members; ++m)
            {
                sums.push_back(d.u32());
            }
            z.checksums.push_back(std::move(sums));
        }
        z.tail_version = d.u64();
        auto length = d.u32(), checksum = d.u32();
        require(length <= 512 * 1024, errc::corrupt, "native tail exceeds record limit");
        tails.emplace_back(length, checksum);
    }
    auto volumes = d.u32();
    require(volumes <= count, errc::corrupt, "too many native volumes");
    for (std::uint32_t i = 0; i < volumes; ++i)
    {
        auto id = d.string();
        auto extents = d.u32();
        require(extents && extents <= count && !volumes_.contains(id), errc::corrupt, "invalid native volume extents");
        std::vector<std::uint32_t> indices;
        for (std::uint32_t j = 0; j < extents; ++j)
        {
            indices.push_back(d.u32());
        }
        volumes_.emplace(std::move(id), std::move(indices));
    }
    if (version >= 4)
    {
        auto indices = d.u32();
        require(indices && indices <= 64, errc::corrupt, "invalid native index count");
        for (std::uint32_t i = 0; i < indices; ++i)
        {
            auto id = d.string();
            index_state item;
            item.owner = d.string();
            item.offset = d.u64();
            item.pages = d.u32();
            item.root = d.blob();
            require(indexes_.emplace(id, std::move(item)).second, errc::corrupt, "duplicate native index");
        }
    }
    if (d.pos != d.bytes.size())
    {
        auto peek = d;
        if (peek.string() == "tauSHORA-native-maintenance")
        {
            decode_maintenance(d);
        }
        else
        {
            rebuild_ = decode_rebuild(d);
        }
        // Member replacement may supersede a maintenance suffix in the old
        // payload. The protected enrollment appends its rebuild annotation;
        // the next native publication emits only the surviving rebuild job.
        if (maintenance_ && d.pos != d.bytes.size())
        {
            rebuild_ = decode_rebuild(d);
            maintenance_.reset();
        }
    }
    d.end();
    require(!paged_checksums_ || indexes_.contains(checksum_index), errc::corrupt, "native checksum index is missing");
    if (!rebuild_ && store_.maintenance() && !store_.maintenance()->payload_suffix.empty())
    {
        decoder annotation{store_.maintenance()->payload_suffix};
        rebuild_ = decode_rebuild(annotation);
        annotation.end();
        maintenance_.reset();
    }
    validate(zones_);
    for (std::uint32_t i = 0; i < zones_.size(); ++i)
    {
        auto [length, checksum] = tails[i];
        if (length)
        {
            zones_[i].tail = recover_tail(i, zones_[i], length, checksum);
        }
        else
        {
            require(checksum == crc32c(byte_buffer{}), errc::corrupt, "invalid empty tail checksum");
        }
    }
    for (auto& [id, item] : indexes_)
    {
        item.tree = std::make_unique<paged_index>(store_, item.offset, item.root, index_publisher(id));
        item.tree->cache_publications_ = id == checksum_index && store_.config().layout == raid_layout::stripe;
        require(item.tree->stats().total_pages == item.pages, errc::corrupt, "native index arena size mismatch");
        if (paged_checksums_ && id == checksum_index)
        {
            require(
                item.owner.empty() && item.tree->key_limit() == checksum_limit(),
                errc::corrupt,
                "native checksum index domain mismatch"
            );
        }
    }
    validate(zones_);
}

void stripe_array::validate(const std::vector<zone_mapping>& zones) const
{
    geometry_.validate();
    require(
        !paged_checksums_ || store_.config().members <= paged_index::index_payload{}.size() / sizeof(std::uint32_t),
        errc::unsupported,
        "member checksums do not fit the native paged format"
    );
    require(
        unit_ && unit_ % geometry_.block_size == 0 && stripe_bytes() <= 512 * 1024
            && unit_ <= checked_mul(geometry_.capacity_blocks, geometry_.block_size),
        errc::invalid,
        "invalid native stripe unit"
    );
    require(
        physical_zones_ > zones.size() && physical_zones_ <= 65536 && !zones.empty() && zones.size() <= 1024,
        errc::invalid,
        "native array needs bounded zone count and a spare band"
    );
    require(
        geometry_.max_active == 0 || geometry_.max_active >= 2,
        errc::resource,
        "native array needs an active-zone reserve"
    );
    require(
        tail_region_size() <= store_.auxiliary_size(),
        errc::no_space,
        "insufficient reserved HDD partial-stripe log space"
    );
    auto maximum_stripes = checked_mul(geometry_.capacity_blocks, geometry_.block_size) / unit_;
    auto full_map =
        paged_checksums_ ? 0 : checked_mul(checked_mul(maximum_stripes, store_.config().members * 4), zones.size());
    std::uint64_t index_reserve = 0;
    for (const auto& [id, item] : indexes_)
    {
        index_reserve = checked_add(
            index_reserve,
            std::max<std::size_t>(8192, item.root.size()) + id.size() + item.owner.size() + 32
        );
    }
    require(
        checked_add(index_reserve, checked_add(full_map, checked_add(checked_mul(zones.size(), 200), 256)))
            <= checkpoint_store::max_payload,
        errc::no_space,
        "mapping checkpoint cannot cover advertised native capacity"
    );
    require(indexes_.size() <= 64, errc::no_space, "native index directory is full");
    std::vector<std::pair<std::uint64_t, std::uint64_t>> arenas;
    auto tails_end = tail_region_size();
    for (const auto& [id, item] : indexes_)
    {
        bool system_index = paged_checksums_ && id == checksum_index && item.owner.empty();
        require(
            !id.empty() && id.size() <= 256 && (system_index || volumes_.contains(item.owner))
                && item.offset >= tails_end && item.offset % paged_index::page_size == 0 && item.pages
                && item.pages <= paged_index::max_pages && !item.root.empty()
                && item.root.size() <= paged_index::max_context + 4096,
            errc::corrupt,
            "invalid native index descriptor"
        );
        auto end = checked_add(item.offset, checked_mul(item.pages, paged_index::page_size));
        require(end <= store_.auxiliary_size(), errc::no_space, "native index exceeds conventional metadata capacity");
        arenas.emplace_back(item.offset, end);
    }
    std::sort(arenas.begin(), arenas.end());
    for (std::size_t i = 1; i < arenas.size(); ++i)
    {
        require(arenas[i - 1].second <= arenas[i].first, errc::corrupt, "overlapping native index arenas");
    }
    std::set<std::uint32_t> bands;
    std::uint32_t open = 0, active = 0;
    for (const auto& z : zones)
    {
        require(
            z.logical == static_cast<std::size_t>(&z - zones.data()) && stripe_count(z) <= maximum_stripes
                && (!paged_checksums_ || z.checksums.empty()),
            errc::corrupt,
            "invalid native checksum namespace/count"
        );
        require(
            z.state <= zone_state::full && z.tail.size() < stripe_bytes() && z.tail.size() % geometry_.block_size == 0,
            errc::corrupt,
            "invalid native zone state/tail"
        );
        require(z.tail.empty() || z.tail_version, errc::corrupt, "native tail has no version");
        require(
            valid_bytes(z) <= checked_mul(capacity_blocks(), geometry_.block_size),
            errc::corrupt,
            "native zone exceeds capacity"
        );
        require(
            z.band == no_band || (z.band < physical_zones_ && bands.insert(z.band).second),
            errc::corrupt,
            "native band ownership conflict"
        );
        require(!stripe_count(z) || z.band != no_band, errc::corrupt, "sealed native stripes lack a physical band");
        require(
            z.state != zone_state::empty || valid_bytes(z) == 0,
            errc::corrupt,
            "empty native zone contains valid bytes"
        );
        require(
            valid_bytes(z) < checked_mul(capacity_blocks(), geometry_.block_size) || z.state == zone_state::full,
            errc::corrupt,
            "capacity-filled native zone is not full"
        );
        for (const auto& sums : z.checksums)
        {
            require(sums.size() == store_.config().members, errc::corrupt, "native checksum width mismatch");
        }
        open += z.state == zone_state::implicit_open || z.state == zone_state::explicit_open;
        active += z.state != zone_state::empty && z.state != zone_state::full;
    }
    require(!geometry_.max_open || open <= geometry_.max_open, errc::resource, "native open zone limit");
    require(
        !geometry_.max_active || active < geometry_.max_active,
        errc::resource,
        "native active zone reserve exhausted"
    );
    if (rebuild_)
    {
        const auto& job = *rebuild_;
        auto proposed = store_.proposed_members();
        auto expected_epoch =
            proposed == store_.members() ? store_.membership_epoch() : checked_add(store_.membership_epoch(), 1);
        require(job.epoch == expected_epoch, errc::corrupt, "native rebuild membership epoch mismatch");
        require(
            !job.targets.empty() && job.targets.size() <= store_.config().parity() && job.done.size() == zones.size(),
            errc::corrupt,
            "invalid native rebuild roster/map"
        );
        for (const auto& [slot, id] : job.targets)
        {
            require(
                slot < proposed.size() && proposed[slot] == id,
                errc::corrupt,
                "native rebuild target identity mismatch"
            );
        }
        for (auto done : job.done)
        {
            require(done <= 1, errc::corrupt, "invalid rebuild completion bitmap");
        }
        require(
            !geometry_.max_active || active + 1 < geometry_.max_active,
            errc::resource,
            "native rebuild needs a second active-zone reserve"
        );
    }
    if (maintenance_)
    {
        require(
            !rebuild_ && !store_.maintenance() && maintenance_->epoch == store_.membership_epoch()
                && maintenance_->zone < zones.size() && maintenance_->kind <= stripe_maintenance_kind::rebalance,
            errc::corrupt,
            "invalid native maintenance progress or membership"
        );
    }
    std::set<std::uint32_t> allocated;
    for (const auto& [id, extents] : volumes_)
    {
        require(!id.empty() && id.size() <= 128 && !extents.empty(), errc::corrupt, "invalid native volume");
        for (auto extent : extents)
        {
            require(
                extent < zones.size() && allocated.insert(extent).second,
                errc::corrupt,
                "native volume ownership conflict"
            );
        }
    }
}

void stripe_array::publish(std::vector<zone_mapping> zones, const checkpoint_store::dependent_writes* data)
{
    require(can_write(), errc::read_only, "native array is read-only");
    validate(zones);
    auto payload = encode(zones);
    try
    {
        store_.commit(payload, data);
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
    zones_ = std::move(zones);
}
} // namespace tau::shora
