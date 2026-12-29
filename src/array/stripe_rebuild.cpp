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
    e.u32(format_version_ == native_format_version_v9 ? 2 : 1);
    e.u64(job.epoch);
    e.u32(static_cast<std::uint32_t>(job.targets.size()));
    for (const auto& [slot, id] : job.targets)
    {
        e.u32(slot);
        e.string(id);
    }
    if (format_version_ == native_format_version_v9)
    {
        // The rebuild always verifies the first unfinished zone. Encoding
        // that frontier keeps enrollment below the 4 KiB suffix reserve,
        // even for 65,535 logical zones. Never hide an out-of-order bit.
        const auto first = std::ranges::find(job.done, 0);
        require(
            job.done.size() == zone_count_ && first != job.done.end()
                && std::all_of(job.done.begin(), first, [](auto bit) { return bit == 1; })
                && std::all_of(first, job.done.end(), [](auto bit) { return bit == 0; }),
            errc::corrupt,
            "invalid native rebuild frontier"
        );
        e.u32(static_cast<std::uint32_t>(first - job.done.begin()));
    }
    else
    {
        e.blob(job.done);
    }
    e.u32(job.zone);
    e.u32(job.member);
    e.u64(job.copied_bytes);
    e.u8(job.paused);
    require(
        e.bytes.size() <= checkpoint_store::max_payload_suffix,
        errc::no_space,
        "native rebuild descriptor exceeds annotation reserve"
    );
    return e.bytes;
}

stripe_rebuild stripe_array::decode_rebuild(decoder& d) const
{
    require(
        d.string() == "tauSHORA-native-rebuild" && d.u32() == (format_version_ == native_format_version_v9 ? 2U : 1U),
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
    std::uint32_t frontier = 0;
    if (format_version_ == native_format_version_v9)
    {
        frontier = d.u32();
        require(frontier < zone_count_, errc::corrupt, "native rebuild frontier out of bounds");
        job.done.resize(zone_count_);
        std::fill_n(job.done.begin(), frontier, 1);
    }
    else
    {
        job.done = d.blob(1024);
    }
    job.zone = d.u32();
    job.member = d.u32();
    job.copied_bytes = d.u64();
    auto paused = d.u8();
    require(paused <= 1, errc::corrupt, "invalid native rebuild pause state");
    job.paused = paused;
    require(
        job.zone < zone_count_ && job.member < store_.config().members
            && (format_version_ != native_format_version_v9 || job.zone == frontier || job.zone + 1 == frontier),
        errc::corrupt,
        "invalid native rebuild progress hint"
    );
    return job;
}

std::optional<stripe_rebuild> stripe_array::rebuild_status() const
{
    const std::shared_lock state(sync_->state);
    return rebuild_;
}

bool stripe_array::redundancy_restored() const
{
    const std::shared_lock state(sync_->state);
    return !rebuild_ && store_.healthy()
           && std::all_of(
               indexes_.begin(),
               indexes_.end(),
               [](const auto& entry) { return entry.second.tree->membership_ready(); }
           );
}

std::uint64_t stripe_array::checkpoint_sequence() const
{
    const std::shared_lock state(sync_->state);
    return checked_add(store_.sequence(), journal_commits_);
}

void stripe_array::pause_rebuild(bool paused)
{
    const exclusive_section section(*this);
    require_mutable();
    require(can_write(), errc::read_only, "pause requires enrolled writable rebuild membership");
    require_value(rebuild_, errc::read_only, "pause requires enrolled writable rebuild membership").paused = paused;
    publish();
}

std::uint32_t stripe_array::logical_zone_count() const
{
    const std::shared_lock state(sync_->state);
    return zone_count_;
}

void stripe_array::begin_replacement(
    const std::map<std::uint32_t, stripe_replacement>& replacements,
    const std::shared_ptr<void>& sole_lease
)
{
    const exclusive_section section(*this, true);
    require_mutable();
    if (sole_lease)
    {
        bool matched = false;
        for (const auto& [id, weak] : volume_leases_)
        {
            if (auto lease = weak.lock())
            {
                require(
                    lease == sole_lease && !lease.owner_before(sole_lease) && !sole_lease.owner_before(lease),
                    errc::resource,
                    "replacement requires exclusive ownership of all mounted volumes"
                );
                matched = true;
            }
        }
        require(matched, errc::invalid, "mounted replacement requires a live volume lease");
    }
    // An assembly that accepted a journal loss is read-only: maintenance publications would write.
    require(!journal_loss_, errc::read_only, "native array accepted a journal loss and is read-only");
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
    std::uint32_t active = 0;
    {
        const std::scoped_lock lock(sync_->pending);
        check_checkpoint_budget(zone_count_);
        active = sync_->active_zones;
    }
    require(
        !geometry_.max_active || active + 1 < geometry_.max_active,
        errc::resource,
        "finish active zones to reserve rebuilding resources"
    );
    stripe_rebuild job;
    job.epoch = checked_add(store_.membership_epoch(), 1);
    job.done.resize(zone_count_);
    auto next_leases = leases_;
    auto next_devices = all_devices_;
    std::map<std::uint32_t, std::shared_ptr<storage_device>> metadata;
    for (const auto& [slot, replacement] : replacements)
    {
        const auto& m = replacement.metadata;
        const auto& d = replacement.data;
        require(
            slot < store_.config().members && m && d && m->identity() == d->identity()
                && !store_.knows_device(m->identity()) && same_geometry(geometry_, d->geometry())
                && (!options_.stripe_stage || m->identity() != options_.stripe_stage->identity()),
            errc::invalid,
            "invalid native replacement identity/geometry"
        );
        // Tails, index arenas and the journal region (3.2).
        require(
            m->size() >= checked_add(checkpoint_store::media_size, metadata_end()),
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
        require(static_cast<bool>(lease), errc::resource, "replacement physical adapter is busy or read-only");
        require(
            next_leases.emplace(d->identity(), std::move(lease)).second,
            errc::invalid,
            "duplicate native replacement identity"
        );
        metadata.emplace(slot, m);
        job.targets.emplace(slot, d->identity());
        next_devices.push_back(d);
    }
    // Every argument is valid: only now may the call write anything.
    if (can_write())
    {
        // J5a: fold the journal into a checkpoint, so the maintenance publication carries the latest
        // state forward (every request has already committed).
        try
        {
            publish();
        }
        catch (...)
        {
            poison();
            throw;
        }
    }
    try
    {
        store_.begin_replacement(metadata, encode_rebuild(job));
        maintenance_.reset();
        maintenance_report_.complete = false;
        drop_scratch();
        sync_->repairs.discard();
        leases_ = std::move(next_leases);
        rebuild_ = std::move(job);
        sync_->job_reconciled = false;
        attach(std::move(next_devices));
        validate();
    }
    catch (...)
    {
        if (store_.maintenance())
        {
            poison();
        }
        throw;
    }
}

// Rebuilds `member`'s copy of the record the durable checkpoint references, from the copies on the
// other members (4.7.4, N2). The record written is the referenced one byte for byte, never built
// from the RAM tail.
void stripe_array::repair_tail_member(std::uint32_t index, std::uint32_t member)
{
    const auto& referenced = zones_[index].referenced;
    if (!referenced.length)
    {
        return;
    }
    const auto record = encode_tail(index, referenced.generation, referenced.version, recover_tail(index, referenced));
    const auto offset = tail_offset(index, referenced.version, referenced.slot);
    // Repair only an invalid destination replica.
    if (try_or_none([&] { return store_.read_auxiliary(member, offset, record.size()) == record; }).value_or(false))
    {
        return;
    }
    store_.write_auxiliary_member(member, offset, record);
    require(
        store_.read_auxiliary(member, offset, record.size()) == record,
        errc::corrupt,
        "rebuilt native tail failed readback"
    );
}

bool stripe_array::step_rebuild(std::size_t max_bytes)
{
    const exclusive_section section(*this, true, exclusive_section::staged_batches::unless_paused);
    require_mutable();
    require(!journal_loss_, errc::read_only, "native array accepted a journal loss and is read-only");
    auto& job = require_value(rebuild_, errc::invalid, "no native member rebuild to resume");
    require(max_bytes >= unit_ && max_bytes <= 16_MiB, errc::bounds, "invalid native rebuild byte budget");
    auto proposed = store_.proposed_members();
    require(
        std::all_of(proposed.begin(), proposed.end(), [&](const auto& id) { return leases_.contains(id); }),
        errc::read_only,
        "native rebuild needs all proposed physical writers"
    );
    if (job.paused)
    {
        return false;
    }
    try
    {
        if (store_.maintenance())
        {
            if (store_.step_maintenance(std::min<std::size_t>(max_bytes, checkpoint_store::bank_size)))
            {
                // J5c: replay this epoch's rings again under the new roster, then start a new epoch
                // before any group, rebuild publication or foreground write.
                recover();
                attach(all_devices_);
                if (can_write())
                {
                    recovery_checkpoint();
                    find_remaps();
                }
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
        // Reconcile once per assembly or job. A v9 member can have tens
        // of thousands of bands. Do not rescan all of them between data
        // quanta. Foreground operations reconcile their own releases.
        if (format_version_ != native_format_version_v9 || !sync_->job_reconciled)
        {
            if (reclaim(true))
            {
                return false;
            }
            sync_->job_reconciled = true;
        }
        // v9 validates the hint against the persisted prefix at assembly.
        // Avoid rescanning that prefix for every 64 KiB copy quantum.
        const auto index =
            format_version_ == native_format_version_v9
                ? job.zone + static_cast<std::uint32_t>(job.done[job.zone])
                : static_cast<std::uint32_t>(std::find(job.done.begin(), job.done.end(), 0) - job.done.begin());
        require(index < zone_count_, errc::corrupt, "unfinished native rebuild has no pending zone");
        const auto& z = mapping(index);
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
                    // The one B1 exception (4.8): the zone's own band, reset on a rebuild target whose
                    // shards of this zone are pending, so no state reads them.
                    require(
                        bands_.live_owner(z.band) == index && bands_.durable_owner(z.band) == index && !job.done[index]
                            && pending_target(index, member),
                        errc::corrupt,
                        "rebuild target reset outside its pending zone"
                    );
                    manage_band({target}, z.band, zone_op::reset);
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
            const band_pin pin(bands_, z.band);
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
            manage_band({target}, z.band, zone_op::close);
            scan.prefix += chunk;
            job.zone = index;
            job.member = member;
            job.copied_bytes = checked_mul(scan.prefix, unit_);
            // Only verified zones advance the durable v9 frontier. A crash
            // during a copy rechecks the actual target write pointer and CRCs.
            if (format_version_ != native_format_version_v9)
            {
                publish();
            }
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
        // A tail changed since the durable checkpoint first becomes the referenced record, written by
        // a checkpoint to every member, targets included (4.7.4, N2).
        if (zones_[index].tail_changed)
        {
            publish();
        }
        for (const auto& [member, id] : job.targets)
        {
            (void)id;
            repair_tail_member(index, member);
            if (count && z.state == zone_state::full && devices_[member]->report_zone(z.band).state != zone_state::full)
            {
                manage_band({devices_[member]}, z.band, zone_op::finish);
            }
        }
        if (const auto& referenced = zones_[index].referenced; referenced.length)
        {
            (void)recover_tail(index, referenced, true);
        }
        job.done[index] = 1;
        job.zone = index;
        job.copied_bytes = checked_mul(count, unit_);
        if (format_version_ == native_format_version_v9)
        {
            // Empty zones need no target I/O. Bound the walk and retain
            // the same publication fence as one ordinary verified zone.
            const auto stop = std::min(zone_count_, index + 1024);
            for (auto next = index + 1; next < stop; ++next)
            {
                const auto& r = zones_[next];
                if (r.current.band != no_band || r.current.sealed || !r.current.tail().empty() || r.tail_changed
                    || r.referenced.length)
                {
                    break;
                }
                job.done[next] = 1;
                job.zone = next;
                job.copied_bytes = 0;
            }
        }
        const bool finished = format_version_ == native_format_version_v9
                                  ? job.zone + 1 == zone_count_
                                  : std::ranges::find(job.done, 0) == job.done.end();
        if (finished)
        {
            if (format_version_ == native_format_version_v9)
            {
                // Repair all currently referenced map replicas before a
                // checkpoint may advertise complete redundancy.
                for (const auto& [member, id] : job.targets)
                {
                    (void)id;
                    repair_map_pages(member);
                }
                scrub_map_pages();
            }
            rebuild_.reset(); // Ends the lifetime of job.
        }
        publish();
        rebuild_scan_.reset();
        return finished;
    }
    catch (...)
    {
        poison();
        throw;
    }
}
} // namespace tau::shora
