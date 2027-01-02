#include <tau/shora/array/stripe_array.hpp>
#include "stripe_internal.hpp"

#include <algorithm>
#include <numeric>

namespace tau::shora
{
// Do not call the normal recovery constructor. J4 would fold the journal
// before accounting for its replicas, potentially destroying evidence.
stripe_array::stripe_array(
    audit_tag request,
    checkpoint_store store,
    std::vector<std::shared_ptr<zoned_device>> devices
)
    : store_(std::move(store))
    , sync_(std::make_unique<concurrency>())
{
    require(!store_.poisoned_, errc::io, "native audit needs a newly assembled store");
    if (request.repair)
    {
        require(
            store_.acquire_writers(store_.members()),
            errc::resource,
            "native repair needs every metadata member exclusively writable"
        );
    }
    // A degraded store may have had no leases at assembly. Compare to a
    // fresh selection under the leases before trusting any in-memory root.
    auto current = checkpoint_store::select(store_.devices_, false, request.log_transition);
    require(
        current.descriptor_ == store_.descriptor_ && current.payload_ == store_.payload_,
        errc::corrupt,
        "native audit checkpoint changed since assembly"
    );
    // The fence checks both banks against the log under these leases.
    // Its interrupted publication can leave the inactive bank torn.
    if (!request.log_transition)
    {
        current.audit_history();
    }
    else
    {
        // Retain both authenticated trees from the allocator walk.
        options_.index_cache_pages = request.checksum_pages;
        options_.index_cache_id = std::move(request.logged_index);
        logged_file_pages_ = request.file_pages;
    }
    store_.healthy_ = current.healthy_;
    store_.maintenance_ = std::move(current.maintenance_);
    request.report.checkpoint_errors = !store_.healthy() || store_.maintenance();
    decode();
    // Only an interrupted, same-roster, same-payload store repair can be
    // resumed. Never run alongside a rebuild, enrollment or native job.
    require(
        !maintenance_ && !rebuild_
            && (!store_.maintenance()
                || (store_.maintenance()->payload_suffix.empty() && store_.proposed_members() == store_.members())),
        errc::resource,
        "native audit conflicts with a maintenance or rebuild job"
    );
    attach(std::move(devices), request.repair);
    for (std::size_t i = 0; i < devices_.size(); ++i)
    {
        request.report.missing_members += !devices_[i] || !store_.knows_device(store_.members()[i]);
    }
    if (request.repair)
    {
        require(
            !request.report.missing_members && leases_.size() == devices_.size(),
            errc::resource,
            "native repair needs every data member exclusively writable"
        );
    }
    replay_journal(&request.report);
    // A bound Format 3 delta table fills from dense groups of keys.
    // Detach builds it without opening a logged session first.
    if (request.log_transition && indexes_.contains(options_.index_cache_id))
    {
        index(options_.index_cache_id).tree->prefer_runs_ = true;
    }
}

void stripe_array::audit_journal(native_media_audit& report, const journal_recovery& found) const
{
    namespace jf = journal_format;
    const auto descriptor = journal_descriptor();
    bool uncertain = found.merged.loss || found.next_free_lsn != found.merged.end_lsn;
    for (std::uint32_t slot = 0; slot < found.members.size(); ++slot)
    {
        const auto& member = found.members[slot];
        report.journal_errors += member.unavailable || member.damaged || member.scan.resyncs;
        if (!member.unavailable)
        {
            // A later epoch cannot start before its root commits. This also
            // catches erased certificates when newer rings still survive.
            const auto first = store_.read_auxiliary(slot, journal_.region_offset, jf::block_bytes);
            const auto header = jf::decode_header(first);
            uncertain |= header && header->incarnation == descriptor.incarnation && header->epoch > descriptor.epoch;
        }
    }
    // Rebuild ring positions from the merged groups. A member whose
    // final header was damaged may have stopped one group too early.
    std::vector<std::uint64_t> positions(found.members.size());
    for (const auto& group : found.groups)
    {
        report.journal_errors += group.copy_count != descriptor.replicas.replicas;
        for (std::uint32_t copy = 0; copy < descriptor.replicas.replicas; ++copy)
        {
            const auto member = value_or_throw(jf::replica_slot(group.lsn, copy, descriptor.replicas));
            positions[member] = checked_add(positions[member], jf::group_bytes(group.payload_bytes));
            require(positions[member] <= descriptor.region_bytes, errc::corrupt, "native audit journal overflow");
        }
    }
    // Even an *unproven* loss is not automatically disposable in a repair.
    // Look for the next LSN on its expected members as well. Those headers
    // may all have failed their CRCs, leaving no accepted scan record.
    for (std::uint32_t copy = 0; copy < descriptor.replicas.replicas; ++copy)
    {
        const auto member = value_or_throw(jf::replica_slot(found.merged.end_lsn, copy, descriptor.replicas));
        const auto& scan = found.members.at(member);
        if (scan.unavailable || positions[member] == descriptor.region_bytes)
        {
            continue;
        }
        const auto bytes = store_.read_auxiliary(member, journal_.region_offset + positions[member], jf::block_bytes);
        uncertain |= possible_journal_suffix(bytes, descriptor, found.merged.end_lsn);
    }
    if (uncertain)
    {
        ++report.journal_errors;
        ++report.uncorrectable;
    }
}

void stripe_array::audit_replicas(native_media_audit& report, bool restore)
{
    using copies = checkpoint_store::replicas;
    // The canonical image must also exist on disk. A cached decode alone
    // never authorizes repair. Preserve every matching copy throughout.
    auto replicas = [&](std::uint64_t offset, const byte_buffer& expected, bool page, copies batch = {})
    {
        std::vector<std::uint32_t> damaged;
        for (std::uint32_t member = 0; member < store_.config().members; ++member)
        {
            byte_buffer raw;
            const auto bytes = try_or_none(
                [&]() -> std::span<const std::uint8_t>
                {
                    if (!batch.empty())
                    {
                        return value_or_throw(batch[member]);
                    }
                    raw = store_.read_auxiliary(member, offset, expected.size());
                    return raw;
                }
            );
            if (!bytes || !std::ranges::equal(*bytes, expected))
            {
                require(
                    !page || !bytes || crc32c(*bytes) != crc32c(expected),
                    errc::corrupt,
                    "native audit found conflicting valid page replicas"
                );
                damaged.push_back(member);
            }
        }
        require(damaged.size() < store_.config().members, errc::unavailable, "no intact native replica for repair");
        if (!restore)
        {
            report.replica_errors += damaged.size();
            return;
        }
        for (auto member : damaged)
        {
            store_.write_auxiliary_member(member, offset, expected);
            require(
                store_.read_auxiliary(member, offset, expected.size()) == expected,
                errc::io,
                "native replica repair failed verification"
            );
            ++report.repaired_replicas;
        }
    };
    constexpr auto page_size = checkpoint_store::page_size;
    const auto& directory = durable_map_.directory;
    for (std::size_t first = 0; first < directory.size(); first += 8192)
    {
        const auto count = std::min<std::size_t>(8192, directory.size() - first);
        std::vector<std::uint32_t> order(count);
        std::iota(order.begin(), order.end(), first);
        std::ranges::sort(order, {}, [&](auto i) { return directory[i].slot; });
        std::vector<std::uint32_t> slots;
        slots.reserve(count);
        for (auto i : order)
        {
            slots.push_back(directory[i].slot);
        }
        store_.read_replicas(
            durable_map_.offset,
            slots,
            [&](std::size_t i, copies batch)
            {
                const auto expected = map_page(durable_map_, order[i]);
                require(
                    crc32c(expected) == directory[order[i]].checksum,
                    errc::corrupt,
                    "native audit map image mismatch"
                );
                replicas(durable_map_.offset + slots[i] * page_size, expected, true, batch);
                report.map_pages += !restore;
                return true;
            }
        );
    }
    for (const auto& [id, item] : indexes_)
    {
        (void)id;
        const auto& tree = *item.tree;
        require(tree.membership_ready(), errc::resource, "native index membership needs reconstruction");
        if (!tree.root_.present())
        {
            continue;
        }
        // Follow only the durable root. A cached canonical node still
        // has to match every byte on media. For a cold node select a
        // verified source from the same run, without a separate read.
        std::vector<paged_index::page_visit> pending{{tree.root_, tree.height_, 0}};
        std::vector<std::uint64_t> seen(tree.bitmap_.size());
        tree.visit_pages(
            pending,
            seen,
            SIZE_MAX,
            nullptr,
            nullptr,
            [&](const auto& work, copies batch)
            {
                const auto& [ref, level, prefix] = work;
                const auto node = tree.cache_index_.contains(ref)
                                      ? tree.load(ref, level, prefix)
                                      : tree.read_node(ref, level, prefix, false, nullptr, batch);
                const auto expected = tree.encode(node, ref);
                require(crc32c(expected) == ref.checksum, errc::corrupt, "native audit index image mismatch");
                replicas(tree.offset_ + ref.slot * page_size, expected, true, batch);
                report.index_pages += !restore;
                return node;
            }
        );
    }
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        const auto& ref = zones_[i].referenced;
        if (ref.length)
        {
            const auto expected = encode_tail(i, ref.generation, ref.version, recover_tail(i, ref));
            replicas(tail_offset(i, ref.version, ref.slot), expected, false);
            report.tails += !restore;
        }
    }
}

std::vector<std::uint32_t> stripe_array::audit_stripes(native_media_audit& report)
{
    const auto checksums = index(checksum_index).tree->begin_scan(65536);
    const auto units = relocation_units(member_transfer);
    std::vector<std::uint32_t> damaged;
    for (std::uint32_t index = 0; index < zone_count_; ++index)
    {
        const auto& zone = mapping(index);
        ++report.zones;
        if (zone.band == no_band)
        {
            continue;
        }
        bool relocate = false;
        const auto expected = checked_mul(stripe_count(zone), unit_);
        stripe_probe probe;
        probe.pointers.resize(devices_.size());
        for (std::size_t i = 0; i < devices_.size(); ++i)
        {
            if (const auto& member = devices_[i])
            {
                const auto physical = member->report_zone(zone.band);
                probe.pointers[i] = physical.wp;
                if (physical.wp < expected
                    || (zone.state != zone_state::full
                        && (physical.wp != expected || physical.state == zone_state::full)))
                {
                    ++report.pointer_errors;
                    relocate = true;
                }
            }
        }
        for (std::size_t stripe = 0; stripe < stripe_count(zone); ++stripe)
        {
            if (stripe % units == 0)
            {
                fill_run(probe, zone, stripe, std::min(stripe_count(zone), stripe + units), false);
            }
            ++report.stripes;
            probe.bad = 0;
            try
            {
                const auto sums = stripe_checksums(zone, stripe);
                const auto data = read_stripe(zone, stripe, false, UINT32_MAX, sums, {}, &probe);
                // decode_shards compares the surviving data/parity. Require
                // reconstructed shards, including missing P and Q, to match
                // the independent committed CRCs as well.
                const auto shards = physical_shards(stripe, data);
                for (std::size_t i = 0; i < shards.size(); ++i)
                {
                    require(crc32c(shards[i]) == sums[i], errc::corrupt, "native audit reconstructed CRC mismatch");
                }
            }
            catch (const error& e)
            {
                if (e.code != errc::unavailable && e.code != errc::corrupt)
                {
                    throw;
                }
                ++report.uncorrectable;
            }
            report.shard_errors += probe.bad;
            relocate |= probe.bad != 0;
        }
        if (relocate)
        {
            damaged.push_back(index);
        }
    }
    return damaged;
}

native_media_audit stripe_array::audit_media(
    checkpoint_store store,
    std::vector<std::shared_ptr<zoned_device>> devices,
    bool repair
)
{
    native_media_audit report;
    stripe_array array(audit_tag{report, repair}, std::move(store), std::move(devices));
    array.audit_replicas(report, false);
    const auto damaged = array.audit_stripes(report);
    report.complete = true;
    if (!repair || report.clean() || report.uncorrectable)
    {
        return report;
    }

    auto& target = array.store_;
    if (report.checkpoint_errors)
    {
        if (!target.maintenance())
        {
            target.begin_repair();
        }
        while (!target.step_maintenance(checkpoint_store::bank_size))
        {
        }
    }
    target.scrub();
    require(array.can_write(), errc::read_only, "native repair lost exclusive membership");
    if (report.replica_errors)
    {
        array.audit_replicas(report, true);
    }
    array.scrub_tails();
    if (report.journal_errors || !damaged.empty())
    {
        // Publish the verified replay before starting any new transaction.
        array.recovery_checkpoint();
        for (auto index : damaged)
        {
            // Tail replicas are already verified. Avoid rewriting them
            // again after a band move, including a pointer-only repair.
            exclusive_section section(array, true);
            array.remap(index, section.state);
            ++report.repaired_zones;
        }
    }
    // Re-read from independent caches, retaining the writer leases.
    const auto checked = audit_media(checkpoint_store::assemble(target.devices_, false), array.all_devices_, false);
    require(checked.clean(), errc::corrupt, "native offline repair did not verify");
    report.verified = true;
    return report;
}
} // namespace tau::shora
