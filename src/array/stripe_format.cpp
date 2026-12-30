#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/array/translated_volume.hpp>
#include <tau/shora/device/member_phase.hpp>
#include <tau/shora/io/path_timing.hpp>
#include "stripe_internal.hpp"

#include <algorithm>
#include <bit>
#include <utility>

namespace tau::shora
{
byte_buffer stripe_array::encode() const
{
    encoder e;
    if (format_version_ == native_format_version_v9)
    {
        // One 37-byte row and one extent per logical zone, with room
        // for the fixed headers and ordinary volume/index directories.
        e.bytes.reserve(41ULL * zone_count_ + 4_KiB);
    }
    e.string("tauSHORA-native");
    e.u32(format_version_);
    e.u32(
        (compact_tails_ ? feature_compact_tails : 0U) | (rotate_ ? feature_rotate : 0U)
        | (sync_->repairs.certified << failing_shift)
    );
    e.u32(geometry_.block_size);
    e.u64(geometry_.zone_blocks);
    e.u64(geometry_.capacity_blocks);
    e.u32(geometry_.max_open);
    e.u32(geometry_.max_active);
    e.u32(physical_zones_);
    e.u32(unit_);
    e.u32(zone_count_);
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        const auto& z = zones_[i].current;
        // Open and close are volatile (2.2): an open zone is checkpointed closed, or empty, as the
        // journal records it (4.3).
        auto state = z.state;
        if (state == zone_state::implicit_open || state == zone_state::explicit_open)
        {
            state = valid_bytes(z) ? zone_state::closed : zone_state::empty;
        }
        e.u64(z.generation);
        e.u8(static_cast<std::uint8_t>(state));
        e.u32(z.band);
        e.u32(static_cast<std::uint32_t>(stripe_count(z)));
        e.u64(z.tail_version);
        e.u32(static_cast<std::uint32_t>(z.tail().size()));
        e.u32(crc32c(z.tail()));
        if (format_version_ == native_format_version_v9)
        {
            e.u32(z.tail_slot);
        }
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
    e.u32(static_cast<std::uint32_t>(indexes_.size()));
    for (const auto& [id, item] : indexes_)
    {
        e.string(id);
        e.string(item.owner);
        e.u64(item.offset);
        e.u32(item.pages);
        e.blob(item.root);
    }
    // Every checkpoint starts a journal epoch (4.1): its id is the store sequence this payload commits
    // at, and its rings are written under the current membership.
    e.string("tauSHORA-journal");
    e.u32(1);
    e.u64(journal_.region_offset);
    e.u64(journal_.region_bytes);
    e.u8(journal_.replicas);
    e.u64(checked_add(store_.sequence(), 1));
    e.u64(journal_.next_lsn);
    e.u64(store_.membership_epoch());
    e.u32(journal_.group_max_bytes);
    e.u32(journal_.dirty_page_limit);
    e.u32(journal_.logical_max_open);
    e.u32(journal_.logical_max_active);
    e.u32(journal_.reserved_spares);
    if (rebuild_)
    {
        auto suffix = encode_rebuild(*rebuild_);
        e.bytes.insert(e.bytes.end(), suffix.begin(), suffix.end());
    }
    // Bound repair checkpoints carry the same log dependency throughout.
    // Keep the cursor volatile so a cut never strands a native job behind
    // the fence. An offline retry verifies the entire array again.
    if (maintenance_ && !checkpoint_only_)
    {
        auto suffix = encode_maintenance();
        e.bytes.insert(e.bytes.end(), suffix.begin(), suffix.end());
    }
    if (format_version_ == native_format_version)
    {
        require(
            e.bytes.size() <= checkpoint_store::max_payload,
            errc::no_space,
            "native mapping/tail checkpoint is full"
        );
    }
    return std::move(e.bytes);
}

void stripe_array::decode()
{
    volumes_.clear();
    indexes_.clear();
    rebuild_.reset();
    rebuild_scan_.reset();
    maintenance_.reset();
    maintenance_report_ = {.complete = false, .findings = {}};
    maintenance_scan_.reset();
    decoder d{store_.payload()};
    require(d.string() == "tauSHORA-native", errc::unsupported, "not a native array checkpoint");
    auto version = d.u32();
    // v5-v7 have no journal; there is no upgrade path (RFC 0023 3.1).
    require(
        version < 5 || version > 7,
        errc::unsupported,
        "native checkpoint v5-v7 is no longer supported: recreate the array (D3)"
    );
    require(
        version == native_format_version || version == native_format_version_v9,
        errc::unsupported,
        "unsupported native checkpoint version"
    );
    format_version_ = version;
    std::span<const std::uint8_t> enrollment;
    if (version == native_format_version_v9)
    {
        recover_map(d);
        enrollment = d.bytes.subspan(d.pos);
        d = decoder{durable_map_.bytes};
        require(d.string() == "tauSHORA-native" && d.u32() == version, errc::corrupt, "wrong paged native image");
    }
    auto features = d.u32();
    auto& repairs = sync_->repairs;
    repairs.certified = features >> failing_shift;
    require(repairs.certified < (1U << store_.config().members), errc::corrupt, "invalid failing member mask");
    repairs.failing = repairs.certified;
    features &= (1U << failing_shift) - 1;
    require(
        (features & ~(feature_compact_tails | feature_rotate)) == 0,
        errc::unsupported,
        "unsupported native feature bits"
    );
    rotate_ = (features & feature_rotate) != 0;
    compact_tails_ = (features & feature_compact_tails) != 0;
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
    geometry_.validate();
    require(unit_, errc::corrupt, "zero native stripe unit");
    auto count = d.u32();
    require(count && count <= logical_zone_limit(), errc::corrupt, "invalid native logical zone count");
    if (version == native_format_version_v9)
    {
        require(physical_zones_ == durable_map_.physical_zones, errc::corrupt, "native map domain mismatch");
    }
    // Assembly builds a fresh table; requests then mutate it in place. The remap job starts over: the bands
    // below are adopted afresh, and its spare with them (S1-13).
    zone_count_ = 0;
    resize_zones(count);
    sync_->remap = {};
    {
        const std::scoped_lock lock(sync_->pending);
        sync_->dirty_zones.clear();
        sync_->patch_due = concurrency::time_point::max();
        sync_->remaps = 0;
        sync_->remap_boost = UINT32_MAX;
        ++sync_->remap_epoch;
    }
    sync_->changed.notify_all();
    for (std::uint32_t i = 0; i < count; ++i)
    {
        auto& z = zones_[i].current;
        z.generation = d.u64();
        z.state = static_cast<zone_state>(d.u8());
        z.band = d.u32();
        auto stripes = d.u32();
        require(
            stripes <= checked_mul(geometry_.capacity_blocks, geometry_.block_size) / unit_,
            errc::corrupt,
            "native stripe map too large"
        );
        z.sealed = stripes;
        z.tail_version = d.u64();
        auto length = d.u32();
        auto checksum = d.u32();
        require(length <= 512_KiB, errc::corrupt, "native tail exceeds record limit");
        require(length || checksum == crc32c(byte_buffer{}), errc::corrupt, "invalid empty tail checksum");
        // Replay reads the referenced record only if the journal does not replace it (4.6 step 5).
        zones_[i].referenced = {
            .generation = z.generation,
            .version = z.tail_version,
            .length = length,
            .checksum = checksum,
            .stripe = stripes
        };
        if (version == native_format_version_v9)
        {
            z.tail_slot = d.u32();
            zones_[i].referenced.slot = z.tail_slot;
        }
    }
    validate_tail_slots();
    auto volumes = d.u32();
    require(volumes <= count, errc::corrupt, "too many native volumes");
    for (std::uint32_t i = 0; i < volumes; ++i)
    {
        auto id = d.string();
        auto extents = d.u32();
        require(extents && extents <= count && !volumes_.contains(id), errc::corrupt, "invalid native volume extents");
        std::vector<std::uint32_t> indices;
        indices.reserve(extents);
        for (std::uint32_t j = 0; j < extents; ++j)
        {
            indices.push_back(d.u32());
        }
        volumes_.emplace(std::move(id), std::move(indices));
    }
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
    require(d.string() == "tauSHORA-journal", errc::corrupt, "native checkpoint lacks its journal descriptor");
    require(d.u32() == 1, errc::unsupported, "unsupported native journal descriptor version");
    journal_.region_offset = d.u64();
    journal_.region_bytes = d.u64();
    journal_.replicas = d.u8();
    journal_.epoch = d.u64();
    journal_.next_lsn = d.u64();
    journal_.membership = d.u64();
    journal_.group_max_bytes = d.u32();
    journal_.dirty_page_limit = d.u32();
    journal_.logical_max_open = d.u32();
    journal_.logical_max_active = d.u32();
    journal_.reserved_spares = d.u32();
    if (version == native_format_version_v9)
    {
        // Every native publication changes the journal epoch in the
        // image, so at least one page must belong to this exact epoch.
        const auto newest = std::ranges::max_element(durable_map_.directory, {}, &map_reference::generation);
        require(
            durable_map_.offset == map_region_offset() && durable_map_.membership == journal_.membership
                && newest->generation == journal_.epoch,
            errc::corrupt,
            "native page directory disagrees with journal"
        );
    }
    // The checkpoint that started the epoch committed at its id. A maintenance publication carries the
    // previous payload forward to a later sequence and membership (4.7.1, J5b).
    require(
        journal_.epoch && journal_.epoch <= store_.sequence() && journal_.membership <= store_.membership_epoch(),
        errc::corrupt,
        "native journal epoch is ahead of its checkpoint"
    );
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
        if (version == native_format_version && maintenance_ && d.pos != d.bytes.size())
        {
            rebuild_ = decode_rebuild(d);
            maintenance_.reset();
        }
    }
    d.end();
    if (!enrollment.empty())
    {
        // Store enrollment annotates its existing small root. It cannot
        // rewrite the body pages until a native checkpoint is possible.
        require(
            !rebuild_ && journal_.membership < store_.membership_epoch(),
            errc::corrupt,
            "unexpected native map suffix"
        );
        decoder suffix{enrollment};
        rebuild_ = decode_rebuild(suffix);
        suffix.end();
        maintenance_.reset();
    }
    require(indexes_.contains(checksum_index), errc::corrupt, "native checksum index is missing");
    if (!rebuild_ && store_.maintenance() && !store_.maintenance()->payload_suffix.empty())
    {
        decoder annotation{store_.maintenance()->payload_suffix};
        rebuild_ = decode_rebuild(annotation);
        annotation.end();
        maintenance_.reset();
    }
    maintenance_report_.complete &= maintenance_.has_value();
    validate();
    for (auto& [id, item] : indexes_)
    {
        item.tree =
            std::make_unique<paged_index>(store_, item.offset, item.root, index_publisher(id), index_cache_limit(id));
        item.tree->cache_publications_ = id == checksum_index && store_.config().layout == raid_layout::stripe;
        require(item.tree->stats().total_pages == item.pages, errc::corrupt, "native index arena size mismatch");
        if (id == checksum_index)
        {
            require(
                item.owner.empty() && item.tree->key_limit() == checksum_limit(),
                errc::corrupt,
                "native checksum index domain mismatch"
            );
        }
        item.committed_context = item.tree->context();
        item.root_header = item.root.size() - item.committed_context.size();
        item.live_root_bytes = item.root.size();
    }
    configure_overlay_limits();
    validate();
    // Both views of every band are the decoded table (B1); the logical caps count from it.
    bands_.reset(physical_zones_, journal_.reserved_spares);
    for (std::uint32_t i = 0; i < count; ++i)
    {
        zones_[i].checkpointed();
        zones_[i].tail_crc = crc32c(zones_[i].current.tail());
        if (zones_[i].current.band != no_band)
        {
            value_or_throw(bands_.adopt(zones_[i].current.band, i));
        }
    }
    count_zones();
}

stripe_checkpoint_budget stripe_array::checkpoint_budget() const
{
    const std::shared_lock state(sync_->state);
    const std::scoped_lock lock(sync_->pending);
    return checkpoint_budget_locked(zone_count_);
}

stripe_checkpoint_budget stripe_array::checkpoint_budget_locked(std::uint32_t zones) const
{
    // v8: 33 bytes per zone, at most one 128-byte volume name, its two lengths and one extent
    // per zone. The fixed 256 bytes cover both headers, directory counts and a maintenance job
    // (which may still be present when the store appends the replacement annotation).
    auto bytes = checked_add(256, checked_mul(zones, 200));
    if (maintenance_ && !checkpoint_only_ && maintenance_->kind == stripe_maintenance_kind::scrub)
    {
        bytes += 4_KiB; // Bounded findings carried with the durable zone frontier.
    }
    // The mandatory checksum tree has no user context. Split its existing 8 KiB allowance between
    // its small fixed root and the store's maximum rebuild suffix, even before format creates it.
    // This keeps the v8 capacity boundary and charges the suffix exactly once.
    const auto suffix = store_.config().parity() ? checkpoint_store::max_payload_suffix : 0;
    static_assert(checkpoint_store::max_payload_suffix < index_root_reserve);
    const auto checksums = indexes_.find(checksum_index);
    const auto root = checksums == indexes_.end() ? 0 : checksums->second.root.size();
    bytes = checked_add(
        bytes,
        std::string_view(checksum_index).size() + 32 + std::max(index_root_reserve - suffix, root) + suffix
    );
    for (const auto& [id, item] : indexes_)
    {
        if (id == checksum_index)
        {
            continue;
        }
        auto reserved = std::max(index_root_reserve, item.tree ? item.live_root_bytes : item.root.size());
        const auto [first, last] = sync_->reserved_roots.equal_range(id);
        for (auto it = first; it != last; ++it)
        {
            reserved = std::max(reserved, it->second);
        }
        bytes = checked_add(bytes, reserved + id.size() + item.owner.size() + 32);
    }
    if (format_version_ == native_format_version_v9)
    {
        const auto chunks = (bytes + map_chunk - 1) / map_chunk;
        return {
            .required_bytes = 55 + 16 * chunks + suffix,
            .replacement_bytes = suffix,
            .map_required_bytes = bytes,
            .map_limit_bytes = map_region_size(physical_zones_) / 8_KiB * map_chunk
        };
    }
    return {.required_bytes = bytes, .replacement_bytes = suffix};
}

void stripe_array::check_checkpoint_budget(std::uint32_t zones) const
{
    require(
        checkpoint_budget_locked(zones).fits(),
        errc::no_space,
        "native checkpoint lacks mapping, index or replacement space"
    );
}

void stripe_array::validate() const
{
    geometry_.validate();
    require(
        unit_ && unit_ % geometry_.block_size == 0 && stripe_bytes() <= 512_KiB
            && unit_ <= checked_mul(geometry_.capacity_blocks, geometry_.block_size),
        errc::invalid,
        "invalid native stripe unit"
    );
    require(
        physical_zones_ > zone_count_ && physical_zones_ <= 65536 && zone_count_ && zone_count_ <= logical_zone_limit(),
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
    {
        const std::scoped_lock lock(sync_->pending);
        check_checkpoint_budget(zone_count_);
    }
    require(indexes_.size() <= 64, errc::no_space, "native index directory is full");
    std::vector<std::pair<std::uint64_t, std::uint64_t>> arenas;
    auto tails_end = tail_region_size();
    for (const auto& [id, item] : indexes_)
    {
        bool system_index = id == checksum_index && item.owner.empty();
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
    if (indexes_.contains(checksum_index))
    {
        // Creation validates the geometry before it places the journal behind the checksum arena.
        validate_journal();
        arenas.emplace_back(journal_.region_offset, journal_.region_offset + journal_.region_bytes);
        if (format_version_ == native_format_version_v9)
        {
            const auto end = checked_add(map_region_offset(), map_region_size(physical_zones_));
            require(
                end <= store_.auxiliary_size(),
                errc::no_space,
                "native map exceeds conventional metadata capacity"
            );
            arenas.emplace_back(map_region_offset(), end);
        }
    }
    std::sort(arenas.begin(), arenas.end());
    for (std::size_t i = 1; i < arenas.size(); ++i)
    {
        require(arenas[i - 1].second <= arenas[i].first, errc::corrupt, "overlapping native index arenas");
    }
    // Both domains have a hard limit of 65,536. Keep full-map validation
    // linear without allocating a tree node per band on every checkpoint.
    std::vector<bool> bands(physical_zones_);
    std::uint32_t open = 0;
    std::uint32_t active = 0;
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        const auto& z = zones_[i].current;
        require(
            z.logical == i && stripe_count(z) <= maximum_stripes,
            errc::corrupt,
            "invalid native checksum namespace/count"
        );
        require(
            z.state <= zone_state::full && z.tail().size() < stripe_bytes()
                && z.tail().size() % geometry_.block_size == 0,
            errc::corrupt,
            "invalid native zone state/tail"
        );
        require(z.tail().empty() || z.tail_version, errc::corrupt, "native tail has no version");
        require(
            valid_bytes(z) <= checked_mul(capacity_blocks(), geometry_.block_size),
            errc::corrupt,
            "native zone exceeds capacity"
        );
        if (z.band != no_band)
        {
            require(z.band < physical_zones_ && !bands[z.band], errc::corrupt, "native band ownership conflict");
            bands[z.band] = true;
        }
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
            !job.targets.empty() && job.targets.size() <= store_.config().parity() && job.done.size() == zone_count_,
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
                && maintenance_->zone < zone_count_ && maintenance_->kind <= stripe_maintenance_kind::rebalance,
            errc::corrupt,
            "invalid native maintenance progress or membership"
        );
    }
    std::vector<bool> allocated(zone_count_);
    for (const auto& [id, extents] : volumes_)
    {
        require(!id.empty() && id.size() <= 128 && !extents.empty(), errc::corrupt, "invalid native volume");
        for (auto extent : extents)
        {
            require(extent < zone_count_ && !allocated[extent], errc::corrupt, "native volume ownership conflict");
            allocated[extent] = true;
        }
    }
}

// The v8 creation layout (3.2, 3.3): the checksum arena gets a deferred reserve of dirty_page_limit
// pages, and the journal region follows it at the next 1 MiB boundary.
void stripe_array::create_journal_layout()
{
    require(
        options_.dirty_page_limit && options_.group_max_bytes && options_.journal_bytes % journal_alignment == 0,
        errc::invalid,
        "invalid native journal options"
    );
    unsigned levels = 0;
    const auto tree = checksum_tree_pages(&levels);
    journal_.dirty_page_limit = static_cast<std::uint32_t>(std::min<std::uint64_t>(options_.dirty_page_limit, tree));
    if (format_version_ == native_format_version_v9)
    {
        journal_.dirty_page_limit = std::min(journal_.dirty_page_limit, v9_overlay_pages);
    }
    // paged_index::set_publication needs room for two root paths.
    require(
        journal_.dirty_page_limit >= 2 * (levels + 1),
        errc::invalid,
        "native dirty page limit cannot hold two checksum root paths"
    );
    const auto arena_end = checked_add(
        tail_region_size(),
        checked_mul(checked_add(tree, journal_.dirty_page_limit), paged_index::page_size)
    );
    const auto reserved = format_version_ == native_format_version_v9 ? map_region_size(physical_zones_) : 0;
    require(reserved <= store_.auxiliary_size(), errc::no_space, "insufficient conventional metadata for native map");
    const auto auxiliary = store_.auxiliary_size() - reserved;
    require(arena_end <= auxiliary, errc::no_space, "insufficient conventional metadata for the checksum arena");
    journal_.region_offset = checked_add(arena_end, journal_alignment - 1) / journal_alignment * journal_alignment;
    auto bytes = options_.journal_bytes;
    if (!bytes)
    {
        const auto quarter = (auxiliary - arena_end) / 4 / journal_alignment * journal_alignment;
        bytes = std::clamp(quarter, journal_min_bytes, journal_max_bytes);
    }
    require(
        journal_.region_offset <= auxiliary && bytes <= auxiliary - journal_.region_offset,
        errc::no_space,
        "insufficient conventional metadata for the native journal"
    );
    journal_.region_bytes = bytes;
    if (reserved)
    {
        store_.require_zero_auxiliary(map_region_offset(), reserved, "native map format needs zero arena bytes");
    }
    journal_.replicas = static_cast<std::uint8_t>(journal_replicas(store_.config()).replicas);
    journal_.next_lsn = 1;
    journal_.group_max_bytes = options_.group_max_bytes;
    // Scaled defaults (3.3): h(x) = min(3, x / 4) keeps headroom for remap, maintenance and rebuild.
    const auto limits = default_zone_limits(geometry_, physical_zones_, zone_count_);
    journal_.logical_max_open = limits.max_open;
    journal_.logical_max_active = limits.max_active;
    journal_.reserved_spares =
        format_version_ == native_format_version_v9 && physical_zones_ > 1024 ? 4 : limits.reserved_spares;
    journal_format::journal_descriptor descriptor{
        .region_bytes = bytes,
        .group_max_bytes = journal_.group_max_bytes,
        .replicas = journal_replicas(store_.config()),
    };
    require(journal_format::validate(descriptor).has_value(), errc::invalid, "invalid native journal group size");
    // A zone_delta never spans groups (4.2.1), so the largest one must fit an empty group.
    require(
        value_or_throw(journal_replay::max_zone_delta_bytes(replay_limits())) + journal_format::header_bytes
            <= journal_.group_max_bytes,
        errc::invalid,
        "the largest native zone delta does not fit a journal group"
    );
    // validate() checks the rest once the checksum arena exists.
}

void stripe_array::validate_journal() const
{
    const auto replicas = journal_replicas(store_.config());
    journal_format::journal_descriptor descriptor{
        .epoch = journal_.epoch,
        .next_lsn = journal_.next_lsn,
        .membership = journal_.membership,
        .region_bytes = journal_.region_bytes,
        .group_max_bytes = journal_.group_max_bytes,
        .replicas = replicas,
    };
    require(
        journal_.replicas == replicas.replicas && journal_format::validate(descriptor).has_value()
            && journal_.region_offset % journal_alignment == 0 && journal_.region_bytes % journal_alignment == 0
            && journal_.region_offset >= tail_region_size(),
        errc::corrupt,
        "invalid native journal descriptor"
    );
    require(
        journal_.region_bytes <= store_.auxiliary_size()
            && journal_.region_offset <= store_.auxiliary_size() - journal_.region_bytes,
        errc::no_space,
        "native journal exceeds conventional metadata capacity"
    );
    require(
        value_or_throw(journal_replay::max_zone_delta_bytes(replay_limits())) + journal_format::header_bytes
            <= journal_.group_max_bytes,
        errc::corrupt,
        "the largest native zone delta does not fit a journal group"
    );
    // The device caps bound the logical ones; today's active < max_active rule stays (3.3).
    require(
        journal_.logical_max_open && journal_.logical_max_active
            && (geometry_.max_open ? journal_.logical_max_open <= geometry_.max_open
                                   : journal_.logical_max_open <= unlimited_logical_cap)
            && (geometry_.max_active ? journal_.logical_max_active < geometry_.max_active
                                     : journal_.logical_max_active <= unlimited_logical_cap)
            && (format_version_ == native_format_version_v9 && physical_zones_ > 1024
                    ? journal_.reserved_spares == 4
                    : journal_.reserved_spares >= 1 && journal_.reserved_spares <= 2)
            && journal_.reserved_spares <= physical_zones_ - zone_count_,
        errc::corrupt,
        "invalid native logical zone limits"
    );
    const auto& checksums = indexes_.at(checksum_index);
    unsigned levels = 0;
    const auto tree = checksum_tree_pages(&levels);
    require(
        journal_.dirty_page_limit >= 2 * (levels + 1) && journal_.dirty_page_limit <= tree
            && (format_version_ != native_format_version_v9 || journal_.dirty_page_limit <= v9_overlay_pages)
            && checksums.pages == tree + journal_.dirty_page_limit,
        errc::corrupt,
        "native checksum arena lacks its deferred reserve"
    );
}

std::uint64_t stripe_array::metadata_end() const
{
    auto end = std::max(tail_region_size(), journal_.region_offset + journal_.region_bytes);
    if (format_version_ == native_format_version_v9)
    {
        end = std::max(end, checked_add(map_region_offset(), map_region_size(physical_zones_)));
    }
    for (const auto& [name, item] : indexes_)
    {
        (void)name;
        end = std::max(end, checked_add(item.offset, checked_mul(item.pages, paged_index::page_size)));
    }
    return end;
}

stripe_journal_layout stripe_array::journal_layout() const
{
    const std::shared_lock state(sync_->state);
    return journal_;
}

// The commit lock and L4 exclusive are held (or the object is not shared yet), across the checkpoint's
// I/O: no request completes meanwhile, and the index captures exist only inside this call, so none is
// pending when a request stages a change (S1-7e, S1-11).
void stripe_array::publish(std::span<const std::uint8_t> refresh, bool verify)
{
    const io::path_timing::scope timing(io::path_timing::phase::checkpoint);
    const concurrency::publication priority(*this);
    const auto started = std::chrono::steady_clock::now();
    require(can_write(), errc::read_only, "native array is read-only");
    validate();
    sync_->repairs.certified = sync_->repairs.failing.load();
    // The checkpoint captures the installed state: completions up to the cut, below any staged or
    // in-flight batch (4.4, 4.5 step 5).
    std::uint64_t round = 0;
    std::uint64_t cut = 0;
    {
        const std::scoped_lock lock(sync_->pending);
        cut = sync_->completed;
        round = ++sync_->rounds;
        sync_->changes = 0;
    }
    cut = covered_cut(cut);
    prepare_tail_slots();
    // 4.5 step 2 and T2: every tail changed since the durable checkpoint goes to the slot that
    // checkpoint does not reference, as a page of this one.
    std::vector<std::uint32_t> changed;
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        const auto& r = zones_[i];
        if (r.tail_changed && !r.current.tail().empty())
        {
            require(
                r.current.tail_version == checked_add(r.referenced.version, 1),
                errc::invalid,
                "a changed native tail must take the unreferenced slot"
            );
            changed.push_back(i);
        }
    }
    std::vector<byte_buffer> records(changed.size()); // the pages view these buffers
    std::vector<checkpoint_store::auxiliary_page> pages;
    for (std::size_t i = 0; i < changed.size(); ++i)
    {
        const auto& z = zones_[changed[i]].current;
        records[i] = encode_tail(changed[i], z.generation, z.tail_version, z.tail());
        pages.push_back({tail_offset(changed[i], z.tail_version, z.tail_slot), records[i]});
    }

    // The checkpoint publishes every index overlay (4.5 steps 1-4) except that of a tree publishing its
    // own root, which needs a clean overlay, or of one being created (its format checkpoint).
    struct captured_index
    {
        index_state* item;
        byte_buffer root; // restored if the checkpoint never reaches the store
        paged_index::index_capture capture;
    };

    std::vector<captured_index> captured;
    captured.reserve(indexes_.size());
    auto abandon = [&]
    {
        for (auto& c : captured)
        {
            c.item->root = std::move(c.root);
            c.item->tree->abandon_capture(c.capture.id);
        }
    };
    byte_buffer payload;
    map_capture map;
    try
    {
        for (auto& [id, item] : indexes_)
        {
            (void)id;
            if (!item.tree || item.tree.get() == publishing_ || item.tree->publication() != index_publication::deferred)
            {
                continue;
            }
            auto capture = value_or_throw(item.tree->capture(checked_add(store_.sequence(), 1)));
            pages.insert(pages.end(), capture.pages.begin(), capture.pages.end());
            auto old = std::move(item.root);
            item.root = capture.root;
            captured.push_back({&item, std::move(old), std::move(capture)});
        }
        // A checkpoint after replay starts its epoch past every LSN replay saw (4.6 step 3).
        journal_.next_lsn =
            journal_writer_ ? journal_writer_->next_lsn() : std::max(journal_.next_lsn, replayed_lsn_end_);
        payload = format_version_ == native_format_version_v9 ? capture_map(map, pages, refresh) : encode();
    }
    catch (...)
    {
        abandon();
        throw;
    }
    const auto captured_at = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point drained_at;
    try
    {
        // 4.5 step 3: data in a member's metadata flush domain is drained by the checkpoint's own
        // flush before its certificate; every other written data domain is flushed here first.
        data_barrier(true);
        drained_at = std::chrono::steady_clock::now();
        const bool check_root = verify || (maintenance_ && maintenance_->repair_kib_per_second);
        const auto commit = [&] { store_.commit_image(payload, nullptr, check_root); };
        if (pages.empty())
        {
            commit();
        }
        else
        {
            store_.publish_with_pages(pages, commit);
        }
        for (const auto& c : captured)
        {
            c.item->tree->checkpoint_durable(c.capture);
        }
        if (format_version_ == native_format_version_v9)
        {
            durable_map_ = std::move(map.image);
        }
    }
    catch (...)
    {
        poison();
        throw;
    }
    // The committed state is durable: so are its band owners and zone snapshots (4.4), and a new
    // journal epoch starts at its sequence with the rings empty (4.5 step 5).
    bands_.durable();
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        zones_[i].checkpointed(format_version_ == native_format_version_v9);
    }
    indexes_committed();
    {
        const std::scoped_lock lock(sync_->pending);
        auto& stats = sync_->stats;
        ++stats.full_checkpoints;
        const auto elapsed = std::chrono::steady_clock::now() - started;
        stats.last_checkpoint_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
        stats.checkpoint_ns += stats.last_checkpoint_ns;
        stats.max_checkpoint_ns = std::max(stats.max_checkpoint_ns, stats.last_checkpoint_ns);
        stats.last_commit = store_.last_commit_;
        stats.last_capture_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(captured_at - started).count();
        stats.last_barrier_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(drained_at - captured_at).count();
        stats.checkpoint_flush_ns += stats.last_barrier_ns + stats.last_commit.flush_ns;
        // Bracket the monotonic interval on fio's job_start wall clock.
        stats.last_publish_unix_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch())
                .count();
        stats.last_checkpoint_runs = store_.last_page_runs_;
        stats.max_checkpoint_runs = std::max(stats.max_checkpoint_runs, stats.last_checkpoint_runs);
        sync_->dirty_zones.clear();
        sync_->patch_due = concurrency::time_point::max();
        sync_->journal_bytes = 0;
        sync_->durable = std::max(sync_->durable, cut);
        sync_->rounds_durable = std::max(sync_->rounds_durable, round);
    }
    sync_->changed.notify_all();
    journal_.epoch = store_.sequence();
    journal_.membership = store_.membership_epoch();
    journal_writer_ = std::make_unique<journal>(journal_descriptor(), journal_.region_offset);
}
} // namespace tau::shora
