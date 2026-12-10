// libFuzzer target for the journal codec, member scan and merge (RFC 0023 S1-4). See docs/fuzzing.md.
//
// The first input byte selects a fixture: an intact journal over the rings of an older epoch, for one of
// four placements. The rest is a mutation program over the member rings (byte flips, tears, block
// copies, raw writes, unreadable blocks, and CRC refreshes that let field edits through the CRCs). The
// harness then scans every member, merges, and decodes every merged payload, and checks the invariants
// below. With the top bit of the first byte set, the rest of the input goes straight to the decoders.
#include "../support/journal_log.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace tau::shora;
using namespace tau::shora::test;

namespace
{
void invariant(bool condition)
{
    if (!condition)
    {
        std::abort();
    }
}

std::vector<journal_log> make_fixtures()
{
    using jf::replica_layout;
    std::vector<journal_log> logs;
    for (auto config :
         {jf::replica_config{.layout = replica_layout::rotating, .members = 1, .replicas = 1},
          jf::replica_config{.layout = replica_layout::rotating, .members = 4, .replicas = 2},
          jf::replica_config{.layout = replica_layout::rotating, .members = 5, .replicas = 3},
          jf::replica_config{.layout = replica_layout::mirror_pairs, .members = 4, .replicas = 2}})
    {
        journal_log log(config, 64_KiB, 16_KiB, 11);
        for (int i = 0; i < 6; ++i)
        {
            log.group(500 + 1500 * i, i % 2 == 0);
        }
        log.restart(12);
        for (std::uint32_t i = 0; i < 8; ++i)
        {
            if (i % 3 == 1)
            {
                log.group(journal_mixed_payload(log.next_lsn, i, 3 + i), 2, i % 2 == 0 || i == 7);
            }
            else
            {
                log.group(100 + 1200 * i, i % 2 == 0 || i == 7);
            }
        }
        logs.push_back(std::move(log));
    }
    return logs;
}

const std::vector<journal_log>& fixtures()
{
    static const auto logs = make_fixtures();
    return logs;
}

class program
{
public:
    explicit program(std::span<const std::uint8_t> input)
        : input_(input)
    {
    }

    bool more() const
    {
        return !input_.empty();
    }

    std::uint8_t u8()
    {
        if (input_.empty())
        {
            return 0;
        }
        auto v = input_[0];
        input_ = input_.subspan(1);
        return v;
    }

    std::uint32_t u16()
    {
        return u8() | (std::uint32_t{u8()} << 8);
    }

    std::span<const std::uint8_t> bytes(std::size_t n)
    {
        n = std::min(n, input_.size());
        auto out = input_.first(n);
        input_ = input_.subspan(n);
        return out;
    }

private:
    std::span<const std::uint8_t> input_;
};

void store_u32(byte_buffer& ring, std::size_t at, std::uint32_t v)
{
    for (std::size_t i = 0; i < 4; ++i)
    {
        ring[at + i] = static_cast<std::uint8_t>(v >> (8 * i));
    }
}

// Recomputes the payload CRC and the header CRC of whatever header-shaped bytes lie at `at`.
void refresh(byte_buffer& ring, std::size_t at)
{
    if (ring.size() - at < jf::header_bytes)
    {
        return;
    }
    const std::uint32_t payload = ring[at + 72] | (std::uint32_t{ring[at + 73]} << 8)
                                  | (std::uint32_t{ring[at + 74]} << 16) | (std::uint32_t{ring[at + 75]} << 24);
    if (payload <= ring.size() - at - jf::header_bytes)
    {
        store_u32(ring, at + 76, crc32c(std::span(ring).subspan(at + jf::header_bytes, payload)));
    }
    store_u32(ring, at + 12, 0);
    store_u32(ring, at + 12, crc32c(std::span(ring).subspan(at, jf::header_bytes)));
}

struct fault_summary
{
    unsigned ops = 0;
    // Only faults that media produce: byte flips, tears and unreadable blocks. No CRC refresh, raw write,
    // block copy or field edit.
    bool natural = true;
};

fault_summary mutate(journal_log& log, program& p)
{
    fault_summary faults;
    const auto members = log.rings.media.size();
    const auto region = log.descriptor.region_bytes;
    const auto blocks = region / jf::block_bytes;
    for (; p.more() && faults.ops < 64; ++faults.ops)
    {
        const auto op = p.u8() % 7;
        faults.natural = faults.natural && (op == 0 || op == 1 || op == 5);
        auto& ring = log.rings.media[p.u8() % members];
        const auto member = static_cast<std::uint32_t>(&ring - log.rings.media.data());
        switch (op)
        {
            case 0:
            {
                const auto at = p.u16() * 2 % region;
                ring[at] ^= static_cast<std::uint8_t>(p.u8() | 1U);
                break;
            }
            case 1:
            {
                // A tear: from a 512 B boundary on, the bytes never reached the medium.
                const auto at = p.u16() * 512 % region;
                const auto length = std::min<std::uint64_t>((p.u8() + 1) * 512ULL, region - at);
                std::memset(ring.data() + at, p.u8() & 1 ? 0xff : 0, length);
                break;
            }
            case 2:
            {
                auto& to = log.rings.media[p.u8() % members];
                const auto from = p.u8() % blocks * jf::block_bytes;
                const auto at = p.u8() % blocks * jf::block_bytes;
                std::memmove(to.data() + at, ring.data() + from, jf::block_bytes);
                break;
            }
            case 3:
                refresh(ring, p.u8() % blocks * jf::block_bytes);
                break;
            case 4:
            {
                const auto at = p.u16() % region;
                const auto data = p.bytes(std::min<std::uint64_t>(p.u8(), region - at));
                std::memcpy(ring.data() + at, data.data(), data.size());
                break;
            }
            case 5:
                log.rings.unreadable.insert({member, p.u8() % blocks * jf::block_bytes});
                break;
            default:
            {
                // A field edit at a header position, then a refresh so that it passes the CRCs.
                const auto at = p.u8() % blocks * jf::block_bytes;
                const auto field = p.u8() % jf::header_bytes;
                ring[at + field] = p.u8();
                refresh(ring, at);
                break;
            }
        }
    }
    return faults;
}

// patch_context on untrusted, possibly overlapping patches over an arbitrary previous context: it
// succeeds exactly when the naive reconstruction has context_crc_after, writes that reconstruction,
// and gives the same result in place (out starting at before).
void check_patch_context(const jf::index_delta_view& delta, std::span<const std::uint8_t> before)
{
    const std::size_t length = delta.context_length_after;
    if (length > 64_KiB)
    {
        byte_buffer small(64);
        invariant(jf::patch_context(before, delta, small).code() == errc::bounds);
        return;
    }
    byte_buffer naive(before.begin(), before.begin() + static_cast<std::ptrdiff_t>(std::min(before.size(), length)));
    naive.resize(length);
    jf::context_patch_reader patches(delta);
    while (!patches.done())
    {
        const auto patch = patches.next();
        std::copy(patch->bytes.begin(), patch->bytes.end(), naive.begin() + patch->offset);
    }
    const bool valid = crc32c(naive) == delta.context_crc_after;
    byte_buffer out(length);
    const auto built = jf::patch_context(before, delta, out);
    invariant(built.has_value() == valid && (valid || built.code() == errc::corrupt));
    invariant(!valid || out == naive);
    byte_buffer in_place(std::max(before.size(), length));
    std::copy(before.begin(), before.end(), in_place.begin());
    const auto again = jf::patch_context(std::span(in_place).first(before.size()), delta, in_place);
    invariant(again.has_value() == valid);
    invariant(!valid || std::equal(naive.begin(), naive.end(), in_place.begin()));
}

void touch_entries(std::span<const std::uint8_t> payload, std::uint32_t count)
{
    jf::entry_reader entries(payload, count);
    while (!entries.done())
    {
        auto entry = entries.next();
        if (!entry)
        {
            invariant(entry.code() == errc::corrupt || entry.code() == errc::unsupported);
            return;
        }
        if (entry->type == jf::entry_type::zone_delta)
        {
            if (auto zone = jf::decode_zone_delta(entry->body))
            {
                std::uint32_t sum = 0;
                for (std::size_t i = 0; i < zone->sums.size(); ++i)
                {
                    sum ^= zone->sums[i];
                }
                invariant(
                    zone->sums.size()
                    == std::uint64_t{zone->fields.sealed_after - zone->fields.sealed_base()} * zone->fields.width
                );
                invariant(
                    std::uint64_t{zone->fields.tail_offset} + zone->tail_patch.size() == zone->fields.tail_length_after
                );
                (void)sum;
            }
        }
        else if (auto index = jf::decode_index_delta(entry->body))
        {
            for (std::uint32_t i = 1; i < index->change_count; ++i)
            {
                invariant(index->change(i - 1).key < index->change(i).key);
            }
            jf::context_patch_reader patches(*index);
            while (!patches.done())
            {
                auto patch = patches.next();
                invariant(patch.has_value());
                invariant(std::uint64_t{patch->offset} + patch->bytes.size() <= index->context_length_after);
            }
            check_patch_context(*index, entry->body);
        }
    }
    (void)entries.finish();
}

void raw(std::span<const std::uint8_t> input)
{
    if (auto header = jf::decode_header(input))
    {
        byte_buffer again(jf::header_bytes);
        invariant(jf::encode_header(*header, again).has_value());
        invariant(std::memcmp(again.data(), input.data(), jf::header_bytes) == 0);
    }
    const std::uint32_t count = input.empty() ? 0 : input[0] % 8;
    (void)jf::validate_payload(input, count);
    touch_entries(input.empty() ? input : input.subspan(1), count);
    (void)jf::decode_zone_delta(input);
    (void)jf::decode_index_delta(input);
}

// What the scan of member `m` is guaranteed to see, from the fixture's truth and the faults alone: the
// largest durable_through among the copies whose intact headers lie on positions the scan must probe.
// A header is intact when its 96 bytes are unchanged and its first block is readable. The scan accepts
// an intact header in the chain; after a broken one it probes every copy that starts within
// group_max_bytes, and continues the chain after the first one whose payload is also intact.
std::uint64_t must_see(const journal_log& log, const journal_log& original, std::uint32_t m)
{
    std::vector<std::pair<std::uint64_t, journal_copy>> copies;
    for (const auto& [lsn, list] : original.copies)
    {
        for (const auto& c : list)
        {
            if (c.slot == m)
            {
                copies.emplace_back(lsn, c);
            }
        }
    }
    const auto& ring = log.rings.media[m];
    const auto& truth = original.rings.media[m];
    auto readable = [&](std::uint64_t from, std::uint64_t to)
    {
        for (auto b = from; b < to; b += jf::block_bytes)
        {
            if (log.rings.unreadable.contains({m, b}))
            {
                return false;
            }
        }
        return true;
    };
    auto header_intact = [&](const journal_copy& c)
    {
        return readable(c.offset, c.offset + jf::block_bytes)
               && std::memcmp(ring.data() + c.offset, truth.data() + c.offset, jf::header_bytes) == 0;
    };
    auto payload_intact = [&](std::uint64_t lsn, const journal_copy& c)
    {
        const auto bytes = original.payloads.at(lsn).size();
        return readable(c.offset, c.offset + c.bytes)
               && std::memcmp(ring.data() + c.offset, truth.data() + c.offset, jf::header_bytes + bytes) == 0;
    };
    std::uint64_t seen = original.descriptor.next_lsn - 1;
    std::size_t i = 0;
    while (i < copies.size())
    {
        const auto& [lsn, c] = copies[i];
        if (header_intact(c))
        {
            seen = std::max(seen, original.headers.at(lsn).durable_through);
            ++i;
            continue;
        }
        bool found = false;
        for (auto j = i + 1; j < copies.size() && copies[j].second.offset <= c.offset + log.descriptor.group_max_bytes;
             ++j)
        {
            if (header_intact(copies[j].second))
            {
                seen = std::max(seen, original.headers.at(copies[j].first).durable_through);
                if (payload_intact(copies[j].first, copies[j].second))
                {
                    i = j + 1;
                    found = true;
                    break;
                }
            }
        }
        if (!found)
        {
            break;
        }
    }
    return seen;
}

// True when the faults forged something that still passes a CRC: a changed header that decodes, or a
// changed payload that matches its CRC. Media faults do not do that; a fuzzer steering XOR values by
// comparison feedback can, so such inputs are not judged by the natural-fault oracle.
bool forged(const journal_log& log, const journal_log& original)
{
    for (std::size_t m = 0; m < log.rings.media.size(); ++m)
    {
        const auto& ring = log.rings.media[m];
        const auto& truth = original.rings.media[m];
        for (std::size_t at = 0; at < ring.size(); at += jf::block_bytes)
        {
            const auto header = std::span(ring).subspan(at, jf::header_bytes);
            if (std::memcmp(header.data(), truth.data() + at, jf::header_bytes) != 0 && jf::decode_header(header))
            {
                return true;
            }
        }
    }
    for (const auto& [lsn, list] : original.copies)
    {
        const auto& payload = original.payloads.at(lsn);
        for (const auto& c : list)
        {
            const auto now = std::span(log.rings.media[c.slot]).subspan(c.offset + jf::header_bytes, payload.size());
            if (!std::equal(now.begin(), now.end(), payload.begin())
                && crc32c(now) == original.headers.at(lsn).payload_crc)
            {
                return true;
            }
        }
    }
    return false;
}

void scan_and_merge(journal_log& log, const journal_log& original, fault_summary faults)
{
    faults.natural = faults.natural && !forged(log, original);
    const auto& d = log.descriptor;
    const auto members = static_cast<std::uint32_t>(log.rings.media.size());
    std::vector<std::vector<jf::scan_record>> records(members);
    std::vector<jf::member_scan> scans;
    byte_buffer scratch(d.group_max_bytes);
    const auto capacity = d.region_bytes / jf::block_bytes;
    for (std::uint32_t m = 0; m < members; ++m)
    {
        records[m].resize(capacity);
        auto scanned = jf::scan_member(d, m, m, log.rings.source(), scratch, records[m]);
        invariant(scanned.has_value());
        records[m].resize(scanned->records);
        invariant(scanned->end_offset <= d.region_bytes && scanned->end_offset % jf::block_bytes == 0);
        std::uint64_t lsn = d.next_lsn - 1;
        std::uint64_t offset = 0;
        for (const auto& r : records[m])
        {
            invariant(r.lsn > lsn && r.offset >= offset && r.offset % jf::block_bytes == 0);
            invariant(r.durable_through < r.lsn && r.durable_through <= scanned->durable_through);
            lsn = r.lsn;
            offset = r.offset + jf::group_bytes(r.payload_bytes);
        }
        // A repeated scan is identical.
        std::vector<jf::scan_record> again(capacity);
        auto second = jf::scan_member(d, m, m, log.rings.source(), scratch, again);
        invariant(second.has_value() && second->records == records[m].size());
        for (std::size_t i = 0; i < records[m].size(); ++i)
        {
            invariant(again[i].offset == records[m][i].offset && again[i].how == records[m][i].how);
            invariant(again[i].lsn == records[m][i].lsn);
        }
        invariant(second->durable_through == scanned->durable_through);
        scans.push_back({.member = m, .slot = m, .records = records[m], .durable_through = scanned->durable_through});
    }
    std::vector<jf::merged_group> out(capacity * members);
    byte_buffer a(d.group_max_bytes);
    byte_buffer b(d.group_max_bytes);
    auto merged = jf::merge(d, scans, log.rings.source(), a, b, out);
    if (!merged)
    {
        // Natural faults never make genuine copies disagree.
        invariant(merged.code() == errc::corrupt && !faults.natural);
        return;
    }
    const auto& r = *merged;
    invariant(r.first_lsn == d.next_lsn && r.first_lsn <= r.end_lsn && r.end_lsn <= r.stop_lsn);
    invariant(r.groups == r.end_lsn - r.first_lsn && r.loss == (r.durable_through >= r.stop_lsn));
    invariant(jf::check_loss(r).has_value() == !r.loss);
    for (std::size_t i = 0; i < r.groups; ++i)
    {
        const auto& g = out[i];
        invariant(g.lsn == r.first_lsn + i && g.copy_count >= 1 && g.copy_count <= d.replicas.replicas);
        byte_buffer group(jf::group_bytes(g.payload_bytes));
        invariant(journal_rings::read(&log.rings, g.copies[0].member, g.copies[0].offset, group).has_value());
        const auto payload = std::span(group).subspan(jf::header_bytes, g.payload_bytes);
        invariant(crc32c(payload) == g.payload_crc);
        if (faults.natural)
        {
            // Recovered groups are exactly what was written.
            const auto& truth = original.payloads.at(g.lsn);
            invariant(payload.size() == truth.size() && std::equal(payload.begin(), payload.end(), truth.begin()));
            invariant(original.headers.at(g.lsn).flags == g.flags);
        }
        touch_entries(payload, g.entry_count);
        (void)jf::validate_payload(payload, g.entry_count);
    }
    if (r.groups > 0)
    {
        invariant(out[r.groups - 1].txn_end());
    }
    if (faults.natural)
    {
        // Every transaction that a header the scan must see declares durable is recovered, or its loss
        // is proven. Without faults, everything is recovered.
        std::uint64_t acknowledged = d.next_lsn - 1;
        for (std::uint32_t m = 0; m < members; ++m)
        {
            acknowledged = std::max(acknowledged, must_see(log, original, m));
        }
        invariant(r.end_lsn > acknowledged || r.loss);
        if (faults.ops == 0)
        {
            invariant(!r.loss && r.end_lsn == original.next_lsn);
        }
    }
}
} // namespace

// Seeds: each fixture unchanged, one raw input, and the regression for review finding 1 (proof of loss
// from a header the scan verified but did not accept): on the single-member fixture, the acknowledged
// last-but-one group has an unreadable header block and the last group, which declares it durable, a
// torn payload.
std::vector<byte_buffer> seeds()
{
    std::vector<byte_buffer> out;
    for (std::uint8_t i = 0; i < fixtures().size(); ++i)
    {
        out.push_back({i});
    }
    out.push_back({0x80});
    const auto& single = fixtures()[0];
    const auto last = single.next_lsn - 1;
    const auto& acknowledged = single.copy_on(last - 1, 0);
    const auto& torn = single.copy_on(last, 0);
    const auto at = (torn.offset + jf::header_bytes + 4) / 2;
    out.push_back(
        {0,
         5,
         0,
         static_cast<std::uint8_t>(acknowledged.offset / jf::block_bytes),
         0,
         0,
         static_cast<std::uint8_t>(at),
         static_cast<std::uint8_t>(at >> 8),
         0x40}
    );
    return out;
}

extern "C" int LLVMFuzzerInitialize(int* argc, char*** argv)
{
    (void)fixtures();
    for (int i = 1; i < *argc; ++i)
    {
        const std::string_view argument = (*argv)[i];
        constexpr std::string_view prefix = "--write-seeds=";
        if (!argument.starts_with(prefix))
        {
            continue;
        }
        const std::filesystem::path path(argument.substr(prefix.size()));
        require(!path.empty() && !std::filesystem::exists(path), errc::invalid, "seed directory must be new");
        std::filesystem::create_directories(path);
        const auto all = seeds();
        for (std::size_t n = 0; n < all.size(); ++n)
        {
            std::ofstream output(path / ("seed-" + std::to_string(n)), std::ios::binary);
            output.write(reinterpret_cast<const char*>(all[n].data()), static_cast<std::streamsize>(all[n].size()));
            require(bool(output), errc::io, "cannot write fuzz seed");
        }
        std::cout << "Wrote " << all.size() << " journal seeds\n";
        std::exit(0);
    }
    return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    if (size == 0 || size > 64_KiB)
    {
        return 0;
    }
    if (data[0] & 0x80)
    {
        raw(std::span(data + 1, size - 1));
        return 0;
    }
    const auto& original = fixtures()[data[0] % fixtures().size()];
    auto log = original;
    program p(std::span(data + 1, size - 1));
    const auto faults = mutate(log, p);
    scan_and_merge(log, original, faults);
    return 0;
}
