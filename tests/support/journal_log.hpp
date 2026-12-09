#pragma once
// In-memory journal rings and a writer that lays out groups as the runtime will (RFC 0023 4.1-4.2),
// shared by the journal codec tests and the journal fuzz target.
#include <tau/shora/base/base.hpp>
#include <tau/shora/meta/journal_format.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <span>
#include <utility>
#include <vector>

namespace tau::shora::test
{
namespace jf = journal_format;

// One ring per member, indexed by roster slot, with optional unreadable 4 KiB blocks.
struct journal_rings
{
    std::vector<byte_buffer> media;
    std::set<std::pair<std::uint32_t, std::uint64_t>> unreadable;
    std::uint64_t bytes_read = 0;

    static status read(void* context, std::uint32_t member, std::uint64_t offset, std::span<std::uint8_t> out)
    {
        auto& self = *static_cast<journal_rings*>(context);
        if (member >= self.media.size() || offset > self.media[member].size()
            || out.size() > self.media[member].size() - offset)
        {
            return fail(errc::bounds, "read past the journal ring");
        }
        for (auto block = offset / jf::block_bytes * jf::block_bytes; block < offset + out.size();
             block += jf::block_bytes)
        {
            if (self.unreadable.contains({member, block}))
            {
                return fail(errc::io, "unreadable journal block");
            }
        }
        self.bytes_read += out.size();
        std::memcpy(out.data(), self.media[member].data() + offset, out.size());
        return {};
    }

    jf::group_source source()
    {
        return {.read = read, .context = this};
    }
};

inline jf::incarnation_id journal_test_incarnation()
{
    jf::incarnation_id id{};
    for (std::size_t i = 0; i < id.size(); ++i)
    {
        id[i] = static_cast<std::uint8_t>(0xc0 + i);
    }
    return id;
}

// A payload of one zone_delta whose tail patch has `patch` bytes derived from `lsn`.
inline byte_buffer journal_zone_payload(std::uint64_t lsn, std::size_t patch)
{
    byte_buffer tail(patch);
    for (std::size_t i = 0; i < patch; ++i)
    {
        tail[i] = static_cast<std::uint8_t>(lsn * 31 + i * 7);
    }
    const jf::zone_delta delta{
        .fields =
            {.zone = static_cast<std::uint32_t>(lsn % 7),
             .generation_before = 1,
             .generation_after = 1,
             .state_after = 3,
             .band_after = static_cast<std::uint32_t>(lsn % 5),
             .sealed_before = 2,
             .sealed_after = 2,
             .width = 3,
             .tail_offset = 0,
             .tail_length_after = static_cast<std::uint32_t>(patch),
             .tail_crc_after = crc32c(tail)},
        .sums = {},
        .tail_patch = tail,
    };
    byte_buffer payload(value_or_throw(jf::entry_bytes(delta)));
    byte_writer writer(payload);
    value_or_throw(jf::encode_zone_delta(writer, delta));
    require(writer.remaining() == 0, errc::corrupt, "zone payload size mismatch");
    return payload;
}

// A payload of two entries: a zone_delta that seals `stripes` stripes of width 3 and replaces the tail,
// and an index_delta with `changes` changes and one context patch.
inline byte_buffer journal_mixed_payload(std::uint64_t lsn, std::uint32_t stripes, std::uint32_t changes)
{
    std::vector<std::uint32_t> sums(std::size_t{stripes} * 3);
    for (std::size_t i = 0; i < sums.size(); ++i)
    {
        sums[i] = static_cast<std::uint32_t>(lsn * 0x9e3779b9U + i);
    }
    const byte_buffer tail(512, static_cast<std::uint8_t>(lsn));
    const jf::zone_delta zone{
        .fields =
            {.zone = static_cast<std::uint32_t>(lsn % 3),
             .generation_before = 4,
             .generation_after = 4,
             .state_after = 3,
             .band_after = 2,
             .sealed_before = 6,
             .sealed_after = 6 + stripes,
             .width = 3,
             .tail_offset = 0,
             .tail_length_after = static_cast<std::uint32_t>(tail.size()),
             .tail_crc_after = crc32c(tail)},
        .sums = sums,
        .tail_patch = tail,
    };
    std::vector<jf::index_change_record> records(changes);
    for (std::uint32_t i = 0; i < changes; ++i)
    {
        records[i].key = lsn * 1000 + i * 3;
        records[i].present = i % 4 != 3;
        if (records[i].present)
        {
            records[i].value.fill(static_cast<std::uint8_t>(i + 1));
        }
    }
    const byte_buffer context_bytes(24, static_cast<std::uint8_t>(lsn + 1));
    const std::array<jf::context_patch, 1> patches{{{.offset = 8, .bytes = context_bytes}}};
    const jf::index_delta index{
        .index_slot = static_cast<std::uint16_t>(lsn % 2),
        .changes = records,
        .context_length_after = 64,
        .context_crc_after = static_cast<std::uint32_t>(lsn),
        .patches = patches,
    };
    byte_buffer payload(value_or_throw(jf::entry_bytes(zone)) + value_or_throw(jf::entry_bytes(index)));
    byte_writer writer(payload);
    value_or_throw(jf::encode_zone_delta(writer, zone));
    value_or_throw(jf::encode_index_delta(writer, index));
    return payload;
}

// The largest tail patch whose group still fits `blocks` 4 KiB blocks.
inline std::size_t journal_patch_for_blocks(std::size_t blocks)
{
    return blocks * jf::block_bytes - jf::header_bytes - jf::entry_header_bytes - 53;
}

struct journal_copy
{
    std::uint32_t slot = 0;
    std::uint64_t offset = 0;
    std::uint64_t bytes = 0;
};

// Writes groups into the rings exactly as RFC 0023 4.1-4.2 lays them out: placement by replica_slot,
// prev_on_member chains per member, and durable_through advanced after each transaction end.
struct journal_log
{
    jf::journal_descriptor descriptor;
    journal_rings rings;
    std::vector<std::uint64_t> tail;
    std::vector<std::uint64_t> prev;
    std::uint64_t next_lsn = 0;
    std::uint64_t durable = 0;
    std::map<std::uint64_t, std::vector<journal_copy>> copies;
    std::map<std::uint64_t, jf::group_header> headers; // replica 0's header
    std::map<std::uint64_t, byte_buffer> payloads;

    explicit journal_log(
        jf::replica_config config,
        std::uint64_t region = 256_KiB,
        std::uint32_t group_max = 32_KiB,
        std::uint64_t epoch = 11
    )
    {
        descriptor = {
            .incarnation = journal_test_incarnation(),
            .epoch = epoch,
            .next_lsn = 100,
            .membership = 5,
            .region_bytes = region,
            .group_max_bytes = group_max,
            .replicas = config,
        };
        value_or_throw(jf::validate(descriptor));
        rings.media.assign(config.members, byte_buffer(region, 0));
        tail.assign(config.members, 0);
        prev.assign(config.members, descriptor.next_lsn - 1);
        next_lsn = descriptor.next_lsn;
        durable = next_lsn - 1;
    }

    // Starts a new epoch over the same rings: they restart at offset 0 (4.1).
    void restart(std::uint64_t epoch)
    {
        descriptor.epoch = epoch;
        descriptor.next_lsn = next_lsn;
        std::fill(tail.begin(), tail.end(), 0);
        std::fill(prev.begin(), prev.end(), next_lsn - 1);
        durable = next_lsn - 1;
        copies.clear();
        headers.clear();
    }

    std::uint64_t group(const byte_buffer& payload, std::uint32_t entries, bool txn_end)
    {
        const auto lsn = next_lsn++;
        for (std::uint32_t i = 0; i < descriptor.replicas.replicas; ++i)
        {
            const auto slot = value_or_throw(jf::replica_slot(lsn, i, descriptor.replicas));
            const jf::group_header header{
                .flags = txn_end ? jf::txn_end_flag : std::uint16_t{0},
                .incarnation = descriptor.incarnation,
                .epoch = descriptor.epoch,
                .lsn = lsn,
                .prev_on_member = prev[slot],
                .durable_through = durable,
                .membership = descriptor.membership,
                .entry_count = entries,
                .slot = static_cast<std::uint8_t>(slot),
                .replica = static_cast<std::uint8_t>(i),
                .replica_count = static_cast<std::uint8_t>(descriptor.replicas.replicas),
            };
            const auto size = jf::group_bytes(static_cast<std::uint32_t>(payload.size()));
            require(size <= descriptor.region_bytes - tail[slot], errc::no_space, "test journal ring is full");
            auto out = std::span(rings.media[slot]).subspan(tail[slot], size);
            const auto written = value_or_throw(jf::encode_group(header, payload, out));
            if (i == 0)
            {
                headers[lsn] = value_or_throw(jf::decode_header(out));
            }
            copies[lsn].push_back({.slot = slot, .offset = tail[slot], .bytes = written});
            payloads[lsn] = payload;
            tail[slot] += written;
            prev[slot] = lsn;
        }
        if (txn_end)
        {
            durable = lsn;
        }
        return lsn;
    }

    // One group holding a zone_delta with a `patch`-byte tail.
    std::uint64_t group(std::size_t patch, bool txn_end)
    {
        return group(journal_zone_payload(next_lsn, patch), 1, txn_end);
    }

    const journal_copy& copy_on(std::uint64_t lsn, std::uint32_t slot) const
    {
        for (const auto& copy : copies.at(lsn))
        {
            if (copy.slot == slot)
            {
                return copy;
            }
        }
        throw error(errc::invalid, "no journal copy on that slot");
    }

    // Rewrites the header of one copy with `edit` applied and a valid header CRC.
    template <class Edit>
    void rewrite_header(std::uint64_t lsn, std::uint32_t slot, Edit edit)
    {
        auto bytes = std::span(rings.media[slot]).subspan(copy_on(lsn, slot).offset, jf::header_bytes);
        auto header = value_or_throw(jf::decode_header(bytes));
        edit(header);
        value_or_throw(jf::encode_header(header, bytes));
    }
};

// Scans every listed slot and merges them.
struct journal_merge
{
    std::vector<std::vector<jf::scan_record>> records;
    std::vector<jf::scan_result> scans;
    result<jf::merge_result> merged = fail(errc::invalid, "not merged");
    std::vector<jf::merged_group> groups;
};

inline result<std::vector<jf::scan_record>> journal_scan(
    journal_log& log,
    std::uint32_t slot,
    jf::scan_result* summary = nullptr,
    std::size_t capacity = 4096
)
{
    std::vector<jf::scan_record> out(capacity);
    byte_buffer scratch(log.descriptor.group_max_bytes);
    TAU_SHORA_TRY_ASSIGN(auto scanned, jf::scan_member(log.descriptor, slot, slot, log.rings.source(), scratch, out));
    out.resize(scanned.records);
    if (summary != nullptr)
    {
        *summary = scanned;
    }
    return out;
}

// `between` runs after the scans and before the merge, to change the media under the merge.
inline journal_merge journal_merge_slots(
    journal_log& log,
    const std::vector<std::uint32_t>& slots,
    std::size_t capacity = 4096,
    const std::function<void(journal_log&)>& between = {}
)
{
    journal_merge m;
    for (auto slot : slots)
    {
        jf::scan_result summary;
        m.records.push_back(value_or_throw(journal_scan(log, slot, &summary)));
        m.scans.push_back(summary);
    }
    std::vector<jf::member_scan> members;
    for (std::size_t i = 0; i < slots.size(); ++i)
    {
        members.push_back(
            {.member = slots[i],
             .slot = slots[i],
             .records = m.records[i],
             .durable_through = m.scans[i].durable_through}
        );
    }
    if (between)
    {
        between(log);
    }
    m.groups.resize(capacity);
    byte_buffer a(log.descriptor.group_max_bytes);
    byte_buffer b(log.descriptor.group_max_bytes);
    m.merged = jf::merge(log.descriptor, members, log.rings.source(), a, b, m.groups);
    m.groups.resize(m.merged ? m.merged->groups : 0);
    return m;
}

inline std::vector<std::uint32_t> journal_all_slots(const journal_log& log)
{
    std::vector<std::uint32_t> slots;
    for (std::uint32_t i = 0; i < log.descriptor.replicas.members; ++i)
    {
        slots.push_back(i);
    }
    return slots;
}
} // namespace tau::shora::test
