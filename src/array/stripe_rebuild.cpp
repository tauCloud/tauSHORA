#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/array/translated_volume.hpp>
#include <tau/shora/device/member_phase.hpp>
#include "stripe_internal.hpp"

#include <algorithm>
#include <bit>
#include <set>

namespace tau::shora
{
byte_buffer stripe_array::encode_rebuild(const stripe_rebuild& job) const
{
    encoder e;
    e.string("tauSHORA-native-rebuild");
    e.u32(1);
    e.u64(job.epoch);
    e.u32(static_cast<std::uint32_t>(job.targets.size()));
    for (const auto& [slot, id] : job.targets)
    {
        e.u32(slot);
        e.string(id);
    }
    e.blob(job.done);
    e.u32(job.zone);
    e.u32(job.member);
    e.u64(job.copied_bytes);
    e.u8(job.paused);
    require(e.bytes.size() <= 4096, errc::no_space, "native rebuild descriptor exceeds annotation reserve");
    return e.bytes;
}

stripe_rebuild stripe_array::decode_rebuild(decoder& d) const
{
    require(
        d.string() == "tauSHORA-native-rebuild" && d.u32() == 1,
        errc::unsupported,
        "unknown native checkpoint annotation"
    );
    stripe_rebuild job;
    job.epoch = d.u64();
    auto count = d.u32();
    require(count && count <= store_.config().parity(), errc::corrupt, "invalid native rebuild target count");
    for (std::uint32_t i = 0; i < count; ++i)
    {
        auto slot = d.u32();
        auto id = d.string();
        require(
            slot < store_.config().members && !id.empty() && id.size() <= 128 && job.targets.emplace(slot, id).second,
            errc::corrupt,
            "invalid native rebuild target"
        );
    }
    job.done = d.blob(1024);
    job.zone = d.u32();
    job.member = d.u32();
    job.copied_bytes = d.u64();
    auto paused = d.u8();
    require(paused <= 1, errc::corrupt, "invalid native rebuild pause state");
    job.paused = paused;
    require(
        job.zone < zones_.size() && job.member < store_.config().members,
        errc::corrupt,
        "invalid native rebuild progress hint"
    );
    return job;
}

std::optional<stripe_rebuild> stripe_array::rebuild_status() const
{
    std::lock_guard lock(mutex_);
    return rebuild_;
}

bool stripe_array::redundancy_restored() const
{
    std::lock_guard lock(mutex_);
    return !rebuild_ && store_.healthy()
           && std::all_of(
               indexes_.begin(),
               indexes_.end(),
               [](const auto& entry) { return entry.second.tree->membership_ready(); }
           );
}

std::uint64_t stripe_array::checkpoint_sequence() const
{
    std::lock_guard lock(mutex_);
    return store_.sequence();
}

void stripe_array::pause_rebuild(bool paused)
{
    std::lock_guard lock(mutex_);
    require(rebuild_ && can_write(), errc::read_only, "pause requires enrolled writable rebuild membership");
    rebuild_->paused = paused;
    publish(zones_);
}

void stripe_array::begin_replacement(const std::map<std::uint32_t, stripe_replacement>& replacements)
{
    std::lock_guard lock(mutex_);
    require(
        !poisoned_ && !rebuild_ && !store_.maintenance(),
        errc::resource,
        "native array already needs recovery or member enrollment"
    );
    require(
        !replacements.empty() && replacements.size() <= store_.config().parity(),
        errc::invalid,
        "invalid native replacement count"
    );
    auto maximum_stripes = checked_mul(geometry_.capacity_blocks, geometry_.block_size) / unit_;
    auto full_map =
        paged_checksums_ ? 0 : checked_mul(checked_mul(maximum_stripes, store_.config().members * 4), zones_.size());
    std::uint64_t index_reserve = 0;
    for (const auto& [id, item] : indexes_)
    {
        index_reserve = checked_add(
            index_reserve,
            std::max<std::size_t>(8192, item.root.size()) + id.size() + item.owner.size() + 32
        );
    }
    require(
        checked_add(index_reserve, checked_add(full_map, checked_add(checked_mul(zones_.size(), 200), 4352)))
            <= checkpoint_store::max_payload,
        errc::no_space,
        "native geometry lacks rebuilding metadata reserve"
    );
    std::uint32_t active = 0;
    for (const auto& z : zones_)
    {
        active += z.state != zone_state::empty && z.state != zone_state::full;
    }
    require(
        !geometry_.max_active || active + 1 < geometry_.max_active,
        errc::resource,
        "finish active zones to reserve rebuilding resources"
    );
    stripe_rebuild job;
    job.epoch = checked_add(store_.membership_epoch(), 1);
    job.done.resize(zones_.size());
    auto next_leases = leases_;
    auto next_devices = all_devices_;
    std::map<std::uint32_t, std::shared_ptr<storage_device>> metadata;
    for (const auto& [slot, replacement] : replacements)
    {
        const auto& m = replacement.metadata;
        const auto& d = replacement.data;
        require(
            slot < store_.config().members && m && d && m->identity() == d->identity()
                && !store_.knows_device(m->identity()) && same_geometry(geometry_, d->geometry()),
            errc::invalid,
            "invalid native replacement identity/geometry"
        );
        auto metadata_end = tail_region_size();
        for (const auto& [name, item] : indexes_)
        {
            (void)name;
            metadata_end =
                std::max(metadata_end, checked_add(item.offset, checked_mul(item.pages, paged_index::page_size)));
        }
        require(
            m->size() >= checked_add(checkpoint_store::media_size, metadata_end),
            errc::no_space,
            "replacement has insufficient conventional log reservation"
        );
        const auto report = d->report_zones();
        require(
            report.size() >= physical_zones_ && report.size() <= 65536,
            errc::bounds,
            "replacement physical zone count is incompatible"
        );
        for (const auto& z : report)
        {
            require(
                z.wp == 0 && z.state == zone_state::empty,
                errc::invalid,
                "replacement physical zones must be reset"
            );
        }
        auto lease = d->try_acquire_writer();
        require(bool(lease), errc::resource, "replacement physical adapter is busy or read-only");
        require(
            next_leases.emplace(d->identity(), std::move(lease)).second,
            errc::invalid,
            "duplicate native replacement identity"
        );
        metadata.emplace(slot, m);
        job.targets.emplace(slot, d->identity());
        next_devices.push_back(d);
    }
    try
    {
        store_.begin_replacement(metadata, encode_rebuild(job));
        maintenance_.reset();
        maintenance_scan_.reset();
        leases_ = std::move(next_leases);
        rebuild_ = std::move(job);
        attach(std::move(next_devices));
        validate(zones_);
    }
    catch (...)
    {
        if (store_.maintenance())
        {
            poisoned_ = true;
        }
        throw;
    }
}

void stripe_array::repair_tail_member(std::uint32_t index, std::uint32_t member)
{
    const auto& z = zones_[index];
    if (z.tail.empty())
    {
        return;
    }
    encoder e;
    e.string("tauSHORA-tail");
    e.u32(1);
    e.u32(index);
    e.u64(z.generation);
    e.u64(z.tail_version);
    e.blob(z.tail);
    auto bytes = frame(e.bytes);
    bytes.resize(static_cast<std::size_t>(tail_record_size()));
    auto offset = checked_mul(checked_add(checked_mul(index, 2), z.tail_version % 2), tail_record_size());
    try
    {
        if (unframe(store_.read_auxiliary(member, offset, bytes.size())) == e.bytes)
        {
            return;
        }
    }
    catch (const error&)
    {
    } // Repair only an invalid destination replica.
    store_.write_auxiliary_member(member, offset, bytes);
    require(
        store_.read_auxiliary(member, offset, bytes.size()) == bytes,
        errc::corrupt,
        "rebuilt native tail failed readback"
    );
}

bool stripe_array::step_rebuild(std::size_t max_bytes)
{
    std::lock_guard lock(mutex_);
    require(!poisoned_ && rebuild_, errc::invalid, "no native member rebuild to resume");
    require(max_bytes >= unit_ && max_bytes <= 16 * 1024 * 1024, errc::bounds, "invalid native rebuild byte budget");
    auto proposed = store_.proposed_members();
    require(
        std::all_of(proposed.begin(), proposed.end(), [&](const auto& id) { return leases_.contains(id); }),
        errc::read_only,
        "native rebuild needs all proposed physical writers"
    );
    if (rebuild_->paused)
    {
        return false;
    }
    try
    {
        if (store_.maintenance())
        {
            if (store_.step_maintenance(std::min<std::size_t>(max_bytes, checkpoint_store::bank_size)))
            {
                decode();
                attach(all_devices_);
            }
            return false;
        }
        require(can_write(), errc::read_only, "native rebuild needs healthy checkpoint membership");
        // Root epochs remain old while auxiliary pages are copied. Unrelated
        // native volumes remain writable; the affected block map is fenced.
        for (const auto& [name, item] : indexes_)
        {
            if (!item.tree->membership_ready())
            {
                (void)name;
                item.tree->repair_membership_step();
                return false;
            }
        }
        // Orphan/open recovery must not issue one command per physical zone
        // while holding the foreground lock. Each call retires at most one.
        if (reclaim(true))
        {
            return false;
        }
        auto& job = *rebuild_;
        auto index = static_cast<std::uint32_t>(std::find(job.done.begin(), job.done.end(), 0) - job.done.begin());
        require(index < zones_.size(), errc::corrupt, "unfinished native rebuild has no pending zone");
        const auto& z = zones_[index];
        auto count = stripe_count(z);
        if (!rebuild_scan_ || rebuild_scan_->zone != index || rebuild_scan_->generation != z.generation
            || rebuild_scan_->band != z.band || rebuild_scan_->stripes != count)
        {
            rebuild_scan_ = rebuild_scan{index, z.band, job.targets.begin()->first, z.generation, count};
        }
        auto& scan = *rebuild_scan_;
        const auto quantum = max_bytes / unit_;
        auto base = count ? checked_mul(z.band, checked_mul(geometry_.zone_blocks, geometry_.block_size)) : 0;
        if (count && scan.phase != rebuild_scan::phase_kind::verify)
        {
            const auto member = scan.member;
            const auto& target = devices_[member];
            if (scan.phase == rebuild_scan::phase_kind::prefix)
            {
                const auto physical = target->report_zone(z.band);
                scan.prefix = static_cast<std::size_t>(std::min<std::uint64_t>(physical.wp / unit_, count));
                bool valid = scan.prefix == count || (physical.wp % unit_ == 0 && physical.state != zone_state::full);
                auto end = std::min(scan.prefix, scan.cursor + quantum);
                while (scan.cursor < end && valid)
                {
                    valid = crc32c(target->read(base + scan.cursor * unit_, unit_))
                            == stripe_checksums(z, scan.cursor)[member];
                    ++scan.cursor;
                }
                if (!valid)
                {
                    scan.phase = rebuild_scan::phase_kind::sources;
                    scan.cursor = 0;
                    return false;
                }
                if (scan.cursor < scan.prefix)
                {
                    return false;
                }
                scan.phase = rebuild_scan::phase_kind::copy;
                // Keep prefix verification and copy in separate byte quanta.
                if (scan.prefix)
                {
                    return false;
                }
            }
            if (scan.phase == rebuild_scan::phase_kind::sources)
            {
                auto end = std::min(count, scan.cursor + quantum);
                for (; scan.cursor < end; ++scan.cursor)
                {
                    (void)read_stripe(z, scan.cursor, false, member);
                }
                if (scan.cursor == count)
                {
                    target->manage_zone(z.band, zone_op::reset);
                    scan.prefix = scan.cursor = 0;
                    scan.phase = rebuild_scan::phase_kind::copy;
                }
                return false;
            }
            if (scan.prefix == count)
            {
                auto next = job.targets.upper_bound(member);
                scan.cursor = 0;
                if (next == job.targets.end())
                {
                    scan.phase = rebuild_scan::phase_kind::verify;
                }
                else
                {
                    scan.member = next->first;
                    scan.phase = rebuild_scan::phase_kind::prefix;
                }
                return false;
            }
            auto chunk = std::min(count - scan.prefix, quantum);
            byte_buffer bytes;
            for (std::size_t stripe = scan.prefix; stripe < scan.prefix + chunk; ++stripe)
            {
                auto shards = physical_shards(stripe, read_stripe(z, stripe));
                bytes.insert(bytes.end(), shards[member].begin(), shards[member].end());
            }
            target->write(base + scan.prefix * unit_, bytes);
            target->flush();
            require(
                target->read(base + scan.prefix * unit_, bytes.size()) == bytes,
                errc::corrupt,
                "rebuilt native stripe failed readback"
            );
            target->manage_zone(z.band, zone_op::close);
            scan.prefix += chunk;
            job.zone = index;
            job.member = member;
            job.copied_bytes = checked_mul(scan.prefix, unit_);
            publish(zones_);
            return false;
        }
        // Final stripe verification also yields between quanta. A foreground
        // reset, remap or new sealed stripe invalidates the scan above. Tail-only
        // writes need no data rescan: their latest replicas are verified below.
        auto end = std::min(count, scan.cursor + quantum);
        for (; scan.cursor < end; ++scan.cursor)
        {
            (void)read_stripe(z, scan.cursor, true);
        }
        if (scan.cursor < count)
        {
            return false;
        }
        for (const auto& [member, id] : job.targets)
        {
            (void)id;
            repair_tail_member(index, member);
            if (count && z.state == zone_state::full && devices_[member]->report_zone(z.band).state != zone_state::full)
            {
                devices_[member]->manage_zone(z.band, zone_op::finish);
            }
        }
        if (!z.tail.empty())
        {
            (void)recover_tail(index, z, static_cast<std::uint32_t>(z.tail.size()), crc32c(z.tail), true);
        }
        job.done[index] = 1;
        job.zone = index;
        job.copied_bytes = checked_mul(count, unit_);
        bool finished = std::find(job.done.begin(), job.done.end(), 0) == job.done.end();
        if (finished)
        {
            rebuild_.reset();
        }
        publish(zones_);
        rebuild_scan_.reset();
        return finished;
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}
} // namespace tau::shora
