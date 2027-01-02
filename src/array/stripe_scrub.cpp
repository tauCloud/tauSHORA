#include <tau/shora/array/stripe_array.hpp>
#include "stripe_internal.hpp"

namespace tau::shora
{
namespace jf = journal_format;

stripe_array::stripe_probe stripe_array::probe_zone(const zone_mapping& zone) const
{
    stripe_probe probe;
    for (const auto& device : devices_)
    {
        const auto wp = [&] { return device ? device->report_zone(zone.band).wp : 0; };
        probe.pointers.push_back(try_or_none(wp).value_or(0));
    }
    return probe;
}

void stripe_array::scrub_stripe(
    const zone_mapping& zone,
    std::size_t stripe,
    stripe_probe& probe,
    scrub_report& report,
    std::vector<byte_buffer>* verified_shards
) const
{
    ++report.stripes;
    const auto& config = store_.config();
    const auto start = stripe * stripe_bytes();
    const auto number = static_cast<std::uint32_t>(stripe);
    probe.missing.clear();
    const auto sums = try_or_none([&] { return stripe_checksums(zone, stripe); });
    if (!sums)
    {
        report.complete = false;
        report.add(
            {damage_kind::index_page,
             UINT32_MAX,
             false,
             checksum_key(zone.logical, stripe, 0),
             zone.logical,
             number,
             zone.generation,
             start,
             stripe_bytes()}
        );
        return;
    }
    bool verified = false;
    try
    {
        const auto data = read_stripe(zone, stripe, false, UINT32_MAX, *sums, {}, &probe);
        // decode_shards verified every survivor. Also require independent
        // CRCs for the reconstructed shards, even when only parity is lost.
        verified = true;
        if (verified_shards || !probe.missing.empty())
        {
            auto shards = physical_shards(stripe, data);
            for (std::size_t m = 0; m < shards.size(); ++m)
            {
                verified &= crc32c(shards[m]) == sums->at(m);
            }
            if (verified && verified_shards)
            {
                *verified_shards = std::move(shards);
            }
        }
    }
    catch (const error& e)
    {
        if (e.code != errc::corrupt && e.code != errc::unavailable && e.code != errc::io)
        {
            throw;
        }
    }
    const bool pq = config.layout == raid_layout::raid5 || config.layout == raid_layout::raid6;
    if (!verified && probe.missing.empty())
    {
        // All CRCs matched but the redundancy disagrees. No safe attribution.
        report.add(
            {pq ? damage_kind::parity : damage_kind::data_shard,
             UINT32_MAX,
             false,
             zone.band,
             zone.logical,
             number,
             zone.generation,
             start,
             stripe_bytes()}
        );
    }
    for (auto member : probe.missing)
    {
        const auto k = config.data_members();
        const auto shard = (member + config.members - physical_slot(stripe, 0)) % config.members;
        const bool parity = pq && shard >= k;
        report.add(
            {parity ? damage_kind::parity : damage_kind::data_shard,
             member,
             verified,
             zone.band,
             zone.logical,
             number,
             zone.generation,
             parity ? start : start + std::uint64_t{shard % k} * unit_,
             parity ? stripe_bytes() : unit_}
        );
    }
}

// Walk the committed prefix by LSN, including on a read-only assembly.
// A bad payload on every copy stops recovery's merge. Its checked header
// still locates the following group so scrub can keep going.
void stripe_array::scrub_journal(scrub_report& report) const
{
    if (journal_writer_)
    {
        try
        {
            // Retain the writer's exact ring length, copy count and merge checks.
            journal_writer_->scrub(store_, options_.journal_cache_bytes);
            return;
        }
        catch (const error& e)
        {
            // Localize media failures below, even past a gap in the merged log.
            if (e.code != errc::corrupt && e.code != errc::unavailable && e.code != errc::io)
            {
                throw;
            }
        }
    }
    const auto before = report.errors;
    const auto desc = journal_writer_ ? journal_writer_->descriptor() : journal_descriptor();
    const auto end = journal_writer_ ? journal_writer_->next_lsn() : replayed_end_;
    // After losing all headers of a group, its exact length is unknown.
    // Search only possible aligned starts, up to the maximum group length.
    std::vector<std::uint64_t> offsets(devices_.size());
    std::vector<std::uint64_t> latest(devices_.size());
    std::vector<std::uint64_t> searched(devices_.size());
    std::vector<std::uint64_t> previous(devices_.size(), desc.next_lsn - 1);
    // Each member receives a transaction in one write. Only the last one can
    // be short on some members after a cut. A read error is never such a trace.
    std::uint64_t recent = 0;
    bool ended = false;
    for (auto lsn = desc.next_lsn; lsn < end; ++lsn)
    {
        std::optional<jf::group_header> source;
        byte_buffer payload;
        std::uint64_t size = 0;
        bool conflict = false;
        bool unreadable = false;
        std::vector<std::uint32_t> bad;
        if (std::exchange(ended, false))
        {
            recent = 0;
        }
        for (std::uint32_t copy = 0; copy < desc.replicas.replicas; ++copy)
        {
            const auto m = value_or_throw(jf::replica_slot(lsn, copy, desc.replicas));
            auto& offset = offsets[m];
            const auto read = [&](std::uint64_t start, std::size_t bytes)
            { return store_.read_auxiliary(m, journal_.region_offset + start, bytes); };
            std::optional<byte_buffer> raw;
            std::optional<jf::group_header> header;
            // Do not reread a growing gap on a failed member for every LSN.
            auto& pos = searched[m];
            for (pos = std::max(pos, offset); pos <= latest[m] && pos < desc.region_bytes; pos += jf::block_bytes)
            {
                raw = try_or_none([&] { return read(pos, jf::block_bytes); });
                unreadable |= !raw;
                const auto h = raw ? jf::decode_header(*raw) : jf::decode_header({});
                if (h && jf::check_header(*h, desc, m) && h->lsn >= lsn
                    && jf::group_bytes(h->payload_bytes) <= desc.region_bytes - pos)
                {
                    if (h->lsn == lsn)
                    {
                        header = *h;
                        latest[m] = offset = pos;
                    }
                    break;
                }
            }
            if (!header)
            {
                bad.push_back(m);
                continue;
            }
            const auto bytes = jf::group_bytes(header->payload_bytes);
            if (!size)
            {
                size = bytes;
            }
            conflict |= size != bytes;
            if (bytes > raw->size())
            {
                const auto rest = try_or_none([&] { return read(offset + jf::block_bytes, bytes - jf::block_bytes); });
                if (!rest)
                {
                    unreadable = true;
                    bad.push_back(m);
                    continue;
                }
                raw->insert(raw->end(), rest->begin(), rest->end());
            }
            if (header->prev_on_member != previous[m])
            {
                bad.push_back(m);
                continue;
            }
            const auto body = std::span(*raw).subspan(jf::header_bytes, header->payload_bytes);
            if (crc32c(body) != header->payload_crc)
            {
                bad.push_back(m);
                continue;
            }
            if (source)
            {
                conflict |= !jf::same_shared_fields(*header, *source) || !std::ranges::equal(payload, body);
            }
            else
            {
                source = *header;
                payload.assign(body.begin(), body.end());
            }
        }
        if (conflict)
        {
            bad.push_back(UINT32_MAX);
        }
        for (auto m : bad)
        {
            report.add({damage_kind::journal_copy, m, source && !conflict, lsn});
            recent += source && !conflict && !unreadable;
        }
        ended = source && source->txn_end();
        for (std::uint32_t copy = 0; copy < desc.replicas.replicas; ++copy)
        {
            const auto m = value_or_throw(jf::replica_slot(lsn, copy, desc.replicas));
            previous[m] = lsn;
            offsets[m] += size && !conflict ? size : jf::block_bytes;
            latest[m] += size && !conflict ? size : desc.group_max_bytes;
        }
    }
    if (journal_writer_)
    {
        if (before == report.errors)
        {
            report.add({damage_kind::journal_copy, UINT32_MAX, false});
            report.complete = false;
        }
        return;
    }
    // A read-only assembly can replay a shorter prefix after an interrupted
    // write or after loss of the last replica. Report uncertain evidence,
    // without claiming that the transaction was acknowledged.
    for (std::uint32_t copy = 0; copy < desc.replicas.replicas; ++copy)
    {
        const auto m = value_or_throw(jf::replica_slot(end, copy, desc.replicas));
        if (offsets[m] >= desc.region_bytes || offsets[m] != latest[m])
        {
            continue;
        }
        const auto raw =
            try_or_none([&] { return store_.read_auxiliary(m, journal_.region_offset + offsets[m], jf::block_bytes); });
        const bool suffix = raw && possible_journal_suffix(*raw, desc, end);
        if (journal_loss_ || suffix)
        {
            report.complete &= !journal_loss_;
            report.add({damage_kind::journal_copy, m, false, end});
            // An unfinished transaction follows every complete one.
            recent = ended ? 1 : recent + 1;
            ended = false;
        }
    }
    report.interrupted += journal_loss_ ? 0 : recent;
}

void stripe_array::scrub_metadata(scrub_report& report, std::vector<std::uint8_t>* refresh) const
{
    if (refresh)
    {
        refresh->resize(durable_map_.directory.size());
    }
    store_.scrub_copies(report);
    for (std::uint32_t page = 0; page < durable_map_.directory.size(); ++page)
    {
        const auto& ref = durable_map_.directory[page];
        const auto offset = durable_map_.offset + ref.slot * checkpoint_store::page_size;
        const auto expected = map_page(durable_map_, page);
        require(crc32c(expected) == ref.checksum, errc::corrupt, "bad durable map image");
        std::vector<std::uint32_t> bad;
        bool conflict = false;
        for (std::uint32_t m = 0; m < devices_.size(); ++m)
        {
            const auto bytes = try_or_none([&] { return store_.read_auxiliary(m, offset, expected.size()); });
            if (bytes != expected)
            {
                conflict |= bytes && crc32c(*bytes) == ref.checksum;
                bad.push_back(m);
            }
        }
        const bool repairable = bad.size() < devices_.size() && !conflict;
        if (refresh && repairable && !bad.empty())
        {
            (*refresh)[page] = 1;
        }
        for (auto m : bad)
        {
            report.add({damage_kind::index_page, m, repairable, offset});
        }
    }
    scrub_journal(report);
}

void stripe_array::scrub()
{
    const auto report = scrub_media();
    if (!report.clean())
    {
        const bool erasure = !report.findings.empty() && report.findings.front().zone != no_band
                             && report.findings.front().member != no_band;
        throw error(erasure ? errc::unavailable : errc::corrupt, "native scrub found damaged media");
    }
}

scrub_report stripe_array::scrub_media()
{
    exclusive_section section(*this);
    require_live();
    // Scrub checks durable state only, never uncommitted RAM bytes (4.7.4): it commits first, and no
    // request completes until it ends.
    bool pending = false;
    {
        const std::scoped_lock lock(sync_->pending);
        pending = sync_->completed != sync_->durable;
    }
    if (pending)
    {
        try
        {
            commit_captured(section.state, true);
        }
        catch (...)
        {
            poison();
            throw;
        }
    }
    require(!rebuild_, errc::resource, "native member rebuild is incomplete");
    scrub_report report;
    scrub_metadata(report);
    for (const auto& [id, item] : indexes_)
    {
        (void)id;
        paged_index::scrub_cursor cursor;
        (void)item.tree->scrub_pages(cursor, paged_index::max_pages, &report);
    }
    const auto checksums = index(checksum_index).tree->begin_scan(65536);
    const auto units = relocation_units(member_transfer);
    for (std::uint32_t index = 0; index < zone_count_; ++index)
    {
        const auto& zone = mapping(index);
        if (zone.sealed)
        {
            auto probe = probe_zone(zone);
            for (std::size_t stripe = 0; stripe < zone.sealed; ++stripe)
            {
                if (stripe % units == 0)
                {
                    fill_run(probe, zone, stripe, std::min(stripe_count(zone), stripe + units), false);
                }
                scrub_stripe(zone, stripe, probe, report);
            }
        }
    }
    try
    {
        scrub_tails(&report);
    }
    catch (const error& e)
    {
        if (e.code != errc::corrupt && e.code != errc::unavailable && e.code != errc::io)
        {
            throw;
        }
        report.complete = false;
        if (!report.counts[static_cast<std::size_t>(damage_kind::journal_copy)])
        {
            report.add({damage_kind::journal_copy, UINT32_MAX, false});
        }
    }
    return report;
}
} // namespace tau::shora
