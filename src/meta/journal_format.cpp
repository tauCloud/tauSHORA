// The journal group and entry codec, member scan and merge (RFC 0023 4.2, 4.3, 4.6). Part of the
// freestanding core; scripts/check_core.py builds it with -fno-exceptions -fno-rtti.
#include <tau/shora/meta/journal_format.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace tau::shora::journal_format
{
namespace
{
constexpr std::size_t header_crc_offset = 12;
constexpr std::size_t zone_delta_fixed_bytes = 53;

constexpr bool unreadable(const status& s) noexcept
{
    return !s && (s.code() == errc::io || s.code() == errc::unavailable);
}

// Without <algorithm>, which is not on the freestanding allow list (scripts/check_core.py).
constexpr bool is_zero(std::span<const std::uint8_t> bytes) noexcept
{
    std::uint8_t any = 0;
    for (auto b : bytes)
    {
        any |= b;
    }
    return any == 0;
}

constexpr std::uint64_t larger(std::uint64_t a, std::uint64_t b) noexcept
{
    return a < b ? b : a;
}

std::uint32_t header_crc(std::span<const std::uint8_t> header) noexcept
{
    std::array<std::uint8_t, header_bytes> copy{};
    std::memcpy(copy.data(), header.data(), header_bytes);
    std::memset(copy.data() + header_crc_offset, 0, sizeof(std::uint32_t));
    return crc32c(copy);
}

status check_zone_fields(const zone_delta_fields& f, std::uint64_t sums, std::uint64_t patch, errc code) noexcept
{
    if (f.generation_after < f.generation_before)
    {
        return fail(code, "zone_delta generation goes backwards");
    }
    if (f.width == 0 || f.width > max_members)
    {
        return fail(code, "zone_delta width is invalid");
    }
    const auto base = f.sealed_base();
    if (f.sealed_after < base)
    {
        return fail(code, "zone_delta sealed count goes backwards");
    }
    if (std::uint64_t{f.sealed_after - base} * f.width != sums)
    {
        return fail(code, "zone_delta sum count does not match its newly sealed stripes");
    }
    const bool replaced = f.generation_after != f.generation_before || f.sealed_after != base;
    if (replaced && f.tail_offset != 0)
    {
        return fail(code, "zone_delta patches a tail that it replaces");
    }
    if (std::uint64_t{f.tail_offset} + patch != f.tail_length_after)
    {
        return fail(code, "zone_delta tail patch does not produce tail_length_after");
    }
    return {};
}

status check_change(const index_change_record& change, std::uint64_t previous, bool first, errc code) noexcept
{
    if (!first && change.key <= previous)
    {
        return fail(code, "index_delta keys are not strictly ascending");
    }
    if (!change.present && !is_zero(change.value))
    {
        return fail(code, "index_delta removal carries a value");
    }
    return {};
}

status check_patch(std::uint32_t offset, std::uint64_t length, std::uint32_t context_length, errc code) noexcept
{
    if (std::uint64_t{offset} + length > context_length)
    {
        return fail(code, "index_delta context patch exceeds context_length_after");
    }
    return {};
}

status write_entry_header(byte_writer& writer, entry_type type, std::size_t body) noexcept
{
    TAU_SHORA_TRY_ASSIGN(auto length, try_narrow<std::uint32_t>(body));
    TAU_SHORA_TRY(writer.u8(static_cast<std::uint8_t>(type)));
    TAU_SHORA_TRY(writer.u8(0));
    TAU_SHORA_TRY(writer.u16(0));
    return writer.u32(length);
}

result<std::size_t> zone_body_bytes(const zone_delta& d) noexcept
{
    TAU_SHORA_TRY(check_zone_fields(d.fields, d.sums.size(), d.tail_patch.size(), errc::invalid));
    TAU_SHORA_TRY_ASSIGN(auto sums, try_mul(d.sums.size(), sizeof(std::uint32_t)));
    TAU_SHORA_TRY_ASSIGN(auto total, try_add(zone_delta_fixed_bytes + sums, d.tail_patch.size()));
    return try_narrow<std::size_t>(total);
}

result<std::size_t> index_body_bytes(const index_delta& d) noexcept
{
    if (d.changes.size() > max_index_changes)
    {
        return fail(errc::invalid, "index_delta has too many changes");
    }
    if (d.patches.size() > UINT16_MAX)
    {
        return fail(errc::invalid, "index_delta has too many context patches");
    }
    for (std::size_t i = 0; i < d.changes.size(); ++i)
    {
        TAU_SHORA_TRY(check_change(d.changes[i], i ? d.changes[i - 1].key : 0, i == 0, errc::invalid));
    }
    std::uint64_t total = index_delta_fixed_bytes + d.changes.size() * index_change_bytes;
    for (const auto& patch : d.patches)
    {
        if (patch.bytes.size() > UINT32_MAX)
        {
            return fail(errc::invalid, "index_delta context patch is too large");
        }
        TAU_SHORA_TRY(check_patch(patch.offset, patch.bytes.size(), d.context_length_after, errc::invalid));
        TAU_SHORA_TRY_ASSIGN(total, try_add(total, context_patch_header_bytes + patch.bytes.size()));
    }
    return try_narrow<std::size_t>(total);
}

struct group_candidate
{
    bool found = false;
    scan_record record;
    // The header decoded and passed check_header, whether or not the group was accepted.
    bool verified = false;
    std::uint64_t durable_through = 0;
};

// Reads and checks the group at `offset`. `resync` applies the candidate rules of 4.6 step 2: the
// prev_on_member chain is not required, but the payload must be intact.
result<group_candidate> try_group(
    const journal_descriptor& descriptor,
    std::uint32_t member,
    std::uint32_t slot,
    const group_source& source,
    std::span<std::uint8_t> scratch,
    std::uint64_t offset,
    std::uint64_t last_lsn,
    bool resync
) noexcept
{
    auto block = scratch.first(block_bytes);
    if (auto read = source.read(source.context, member, offset, block); !read)
    {
        if (unreadable(read))
        {
            return group_candidate{};
        }
        return read.error();
    }
    auto header = decode_header(block);
    if (!header || !check_header(*header, descriptor, slot))
    {
        return group_candidate{};
    }
    // From here on the header is genuine evidence of this epoch, even if the group is not accepted.
    group_candidate
        candidate{.found = false, .record = {}, .verified = true, .durable_through = header->durable_through};
    const auto size = group_bytes(header->payload_bytes);
    if (header->lsn <= last_lsn || (!resync && header->prev_on_member != last_lsn)
        || size > descriptor.region_bytes - offset)
    {
        return candidate;
    }
    bool intact = true;
    if (size > block_bytes)
    {
        auto rest = scratch.subspan(block_bytes, static_cast<std::size_t>(size - block_bytes));
        if (auto read = source.read(source.context, member, offset + block_bytes, rest); !read)
        {
            if (!unreadable(read))
            {
                return read.error();
            }
            intact = false;
        }
    }
    if (intact)
    {
        intact = crc32c(scratch.subspan(header_bytes, header->payload_bytes)) == header->payload_crc;
    }
    if (resync && !intact)
    {
        return candidate;
    }
    candidate.found = true;
    candidate.record = {
        .lsn = header->lsn,
        .offset = offset,
        .durable_through = header->durable_through,
        .payload_bytes = header->payload_bytes,
        .flags = header->flags,
        .how = resync   ? acceptance::resynced
               : intact ? acceptance::chained
                        : acceptance::damaged,
    };
    return candidate;
}

// True when `slot` holds a copy of `lsn`.
bool holds_copy(std::uint64_t lsn, std::uint32_t slot, const replica_config& config) noexcept
{
    for (std::uint32_t i = 0; i < config.replicas; ++i)
    {
        if (auto placed = replica_slot(lsn, i, config); placed && *placed == slot)
        {
            return true;
        }
    }
    return false;
}

struct verified_copy
{
    bool ok = false;
    group_header header;
};

// Re-reads the copy `record` of a member into `scratch` and verifies it again: header CRC,
// check_header, the scanned LSN and size, and the payload CRC. A copy that cannot be read or does not
// verify is not ok, which the merge treats like a damaged copy.
result<verified_copy> reread_copy(
    const journal_descriptor& descriptor,
    const group_source& source,
    const member_scan& member,
    const scan_record& record,
    std::span<std::uint8_t> scratch
) noexcept
{
    const auto size = static_cast<std::size_t>(group_bytes(record.payload_bytes));
    if (auto read = source.read(source.context, member.member, record.offset, scratch.first(size)); !read)
    {
        if (unreadable(read))
        {
            return verified_copy{};
        }
        return read.error();
    }
    auto header = decode_header(scratch);
    if (!header || !check_header(*header, descriptor, member.slot) || header->lsn != record.lsn
        || header->payload_bytes != record.payload_bytes
        || crc32c(scratch.subspan(header_bytes, header->payload_bytes)) != header->payload_crc)
    {
        return verified_copy{};
    }
    return verified_copy{.ok = true, .header = *header};
}
} // namespace

status validate(const replica_config& config) noexcept
{
    if (config.members == 0 || config.members > max_members)
    {
        return fail(errc::invalid, "journal member count is out of range");
    }
    if (config.layout == replica_layout::rotating)
    {
        if (config.replicas == 0 || config.replicas > config.members || config.replicas > max_replicas)
        {
            return fail(errc::invalid, "journal replica count is out of range");
        }
        return {};
    }
    if (config.layout == replica_layout::mirror_pairs)
    {
        if (config.members % 2 != 0 || config.replicas != 2)
        {
            return fail(errc::invalid, "mirror-pair journal placement needs pairs and two replicas");
        }
        return {};
    }
    return fail(errc::invalid, "unknown journal replica layout");
}

result<std::uint32_t> replica_slot(std::uint64_t lsn, std::uint32_t replica, const replica_config& config) noexcept
{
    TAU_SHORA_TRY(validate(config));
    if (replica >= config.replicas)
    {
        return fail(errc::invalid, "journal replica index is out of range");
    }
    if (config.layout == replica_layout::mirror_pairs)
    {
        const auto pairs = config.members / 2;
        return static_cast<std::uint32_t>(lsn % pairs) + replica * pairs;
    }
    return static_cast<std::uint32_t>((lsn % config.members + replica) % config.members);
}

status validate(const journal_descriptor& d) noexcept
{
    TAU_SHORA_TRY(validate(d.replicas));
    if (d.next_lsn == 0)
    {
        return fail(errc::invalid, "journal LSNs start at 1");
    }
    if (d.region_bytes == 0 || d.region_bytes % block_bytes != 0)
    {
        return fail(errc::invalid, "journal region is not a positive multiple of 4 KiB");
    }
    if (d.group_max_bytes < block_bytes || d.group_max_bytes % block_bytes != 0
        || d.group_max_bytes > d.region_bytes / 4)
    {
        return fail(errc::invalid, "journal group_max_bytes is invalid for the region");
    }
    return {};
}

status encode_header(const group_header& h, std::span<std::uint8_t> out) noexcept
{
    if (out.size() < header_bytes)
    {
        return fail(errc::bounds, "output buffer too small");
    }
    if ((h.flags & ~txn_end_flag) != 0 || h.replica_count == 0 || h.replica >= h.replica_count)
    {
        return fail(errc::invalid, "invalid journal group header");
    }
    byte_writer w(out.first(header_bytes));
    TAU_SHORA_TRY(w.u64(group_magic));
    TAU_SHORA_TRY(w.u16(format_version));
    TAU_SHORA_TRY(w.u16(h.flags));
    TAU_SHORA_TRY(w.u32(0));
    TAU_SHORA_TRY(w.bytes(h.incarnation));
    TAU_SHORA_TRY(w.u64(h.epoch));
    TAU_SHORA_TRY(w.u64(h.lsn));
    TAU_SHORA_TRY(w.u64(h.prev_on_member));
    TAU_SHORA_TRY(w.u64(h.durable_through));
    TAU_SHORA_TRY(w.u64(h.membership));
    TAU_SHORA_TRY(w.u32(h.payload_bytes));
    TAU_SHORA_TRY(w.u32(h.payload_crc));
    TAU_SHORA_TRY(w.u32(h.entry_count));
    TAU_SHORA_TRY(w.u8(h.slot));
    TAU_SHORA_TRY(w.u8(h.replica));
    TAU_SHORA_TRY(w.u8(h.replica_count));
    TAU_SHORA_TRY(w.zeros(1 + sizeof(std::uint64_t)));
    const auto crc = header_crc(out);
    byte_writer patch(out.subspan(header_crc_offset, sizeof(std::uint32_t)));
    return patch.u32(crc);
}

result<group_header> decode_header(std::span<const std::uint8_t> bytes) noexcept
{
    if (bytes.size() < header_bytes)
    {
        return fail(errc::corrupt, "truncated journal group header");
    }
    bytes = bytes.first(header_bytes);
    byte_reader r(bytes);
    group_header h;
    TAU_SHORA_TRY_ASSIGN(auto magic, r.u64());
    TAU_SHORA_TRY_ASSIGN(auto format, r.u16());
    TAU_SHORA_TRY_ASSIGN(h.flags, r.u16());
    TAU_SHORA_TRY_ASSIGN(auto crc, r.u32());
    TAU_SHORA_TRY_ASSIGN(auto incarnation, r.bytes(h.incarnation.size()));
    std::memcpy(h.incarnation.data(), incarnation.data(), h.incarnation.size());
    TAU_SHORA_TRY_ASSIGN(h.epoch, r.u64());
    TAU_SHORA_TRY_ASSIGN(h.lsn, r.u64());
    TAU_SHORA_TRY_ASSIGN(h.prev_on_member, r.u64());
    TAU_SHORA_TRY_ASSIGN(h.durable_through, r.u64());
    TAU_SHORA_TRY_ASSIGN(h.membership, r.u64());
    TAU_SHORA_TRY_ASSIGN(h.payload_bytes, r.u32());
    TAU_SHORA_TRY_ASSIGN(h.payload_crc, r.u32());
    TAU_SHORA_TRY_ASSIGN(h.entry_count, r.u32());
    TAU_SHORA_TRY_ASSIGN(h.slot, r.u8());
    TAU_SHORA_TRY_ASSIGN(h.replica, r.u8());
    TAU_SHORA_TRY_ASSIGN(h.replica_count, r.u8());
    TAU_SHORA_TRY_ASSIGN(auto reserved, r.bytes(1 + sizeof(std::uint64_t)));
    if (magic != group_magic)
    {
        return fail(errc::corrupt, "journal group magic mismatch");
    }
    if (crc != header_crc(bytes))
    {
        return fail(errc::corrupt, "journal group header CRC mismatch");
    }
    if (format != format_version)
    {
        return fail(errc::corrupt, "unknown journal group format");
    }
    if ((h.flags & ~txn_end_flag) != 0 || !is_zero(reserved))
    {
        return fail(errc::corrupt, "journal group header has reserved bits set");
    }
    if (h.replica_count == 0 || h.replica >= h.replica_count)
    {
        return fail(errc::corrupt, "journal group replica index is out of range");
    }
    return h;
}

result<std::size_t> encode_group(
    group_header header,
    std::span<const std::uint8_t> payload,
    std::span<std::uint8_t> out
) noexcept
{
    TAU_SHORA_TRY_ASSIGN(header.payload_bytes, try_narrow<std::uint32_t>(payload.size()));
    header.payload_crc = crc32c(payload);
    const auto size = group_bytes(header.payload_bytes);
    if (size > out.size())
    {
        return fail(errc::bounds, "output buffer too small");
    }
    TAU_SHORA_TRY(encode_header(header, out));
    byte_writer w(out.subspan(header_bytes, static_cast<std::size_t>(size) - header_bytes));
    TAU_SHORA_TRY(w.bytes(payload));
    TAU_SHORA_TRY(w.zeros(w.remaining()));
    return static_cast<std::size_t>(size);
}

bool same_shared_fields(const group_header& a, const group_header& b) noexcept
{
    return a.flags == b.flags && a.incarnation == b.incarnation && a.epoch == b.epoch && a.lsn == b.lsn
           && a.durable_through == b.durable_through && a.membership == b.membership
           && a.payload_bytes == b.payload_bytes && a.payload_crc == b.payload_crc && a.entry_count == b.entry_count
           && a.replica_count == b.replica_count;
}

status check_header(const group_header& h, const journal_descriptor& d, std::uint32_t slot) noexcept
{
    if (h.incarnation != d.incarnation)
    {
        return fail(errc::corrupt, "journal group belongs to another incarnation");
    }
    if (h.epoch != d.epoch)
    {
        return fail(errc::corrupt, "journal group belongs to another epoch");
    }
    if (h.membership != d.membership)
    {
        return fail(errc::corrupt, "journal group belongs to another journal membership");
    }
    if (h.replica_count != d.replicas.replicas)
    {
        return fail(errc::corrupt, "journal group has the wrong replica count");
    }
    if (h.slot != slot)
    {
        return fail(errc::corrupt, "journal group was written for another member");
    }
    TAU_SHORA_TRY_ASSIGN(auto placed, replica_slot(h.lsn, h.replica, d.replicas));
    if (placed != slot)
    {
        return fail(errc::corrupt, "journal group replica index does not match its placement");
    }
    if (h.lsn < d.next_lsn)
    {
        return fail(errc::corrupt, "journal group LSN precedes the epoch");
    }
    if (h.durable_through < d.next_lsn - 1 || h.durable_through >= h.lsn)
    {
        return fail(errc::corrupt, "journal group durable_through is out of range");
    }
    if (group_bytes(h.payload_bytes) > d.group_max_bytes)
    {
        return fail(errc::corrupt, "journal group exceeds group_max_bytes");
    }
    return {};
}

index_change_record index_delta_view::change(std::size_t i) const noexcept
{
    index_change_record c;
    const auto bytes = change_bytes.subspan(i * index_change_bytes, index_change_bytes);
    for (std::size_t b = 0; b < sizeof(std::uint64_t); ++b)
    {
        c.key |= std::uint64_t{bytes[b]} << (8 * b);
    }
    c.present = bytes[sizeof(std::uint64_t)] != 0;
    std::memcpy(c.value.data(), bytes.data() + sizeof(std::uint64_t) + 1, index_value_bytes);
    return c;
}

result<context_patch> context_patch_reader::next() noexcept
{
    if (left_ == 0)
    {
        return fail(errc::invalid, "no context patches left");
    }
    context_patch patch;
    TAU_SHORA_TRY_ASSIGN(patch.offset, reader_.u32());
    TAU_SHORA_TRY_ASSIGN(auto length, reader_.u32());
    TAU_SHORA_TRY_ASSIGN(patch.bytes, reader_.bytes(length));
    --left_;
    return patch;
}

result<std::size_t> diff_context(
    std::span<const std::uint8_t> before,
    std::span<const std::uint8_t> after,
    std::span<context_patch> out
) noexcept
{
    if (after.size() > UINT32_MAX)
    {
        return fail(errc::bounds, "index context is too large");
    }
    const auto old = [&](std::size_t i) -> std::uint8_t { return i < before.size() ? before[i] : 0; };
    std::size_t count = 0;
    std::uint64_t carried = 0;
    bool whole = false;
    for (std::size_t i = 0; i < after.size() && !whole;)
    {
        if (after[i] == old(i))
        {
            ++i;
            continue;
        }
        // A differing run, extended over equal gaps too short to pay for another patch header.
        auto end = i + 1;
        for (auto j = end; j < after.size() && j - end < context_patch_header_bytes; ++j)
        {
            if (after[j] != old(j))
            {
                end = j + 1;
            }
        }
        carried += context_patch_header_bytes + (end - i);
        if (count == out.size() || carried * 4 > after.size())
        {
            whole = true;
            break;
        }
        out[count++] = {static_cast<std::uint32_t>(i), after.subspan(i, end - i)};
        i = end;
    }
    if (!whole)
    {
        return count;
    }
    if (out.empty())
    {
        return fail(errc::invalid, "no room for a context patch");
    }
    out[0] = {0, after};
    return std::size_t{1};
}

status patch_context(
    std::span<const std::uint8_t> before,
    const index_delta_view& delta,
    std::span<std::uint8_t> out
) noexcept
{
    const std::size_t length = delta.context_length_after;
    if (out.size() < length)
    {
        return fail(errc::bounds, "index context buffer is too small");
    }
    const auto keep = before.size() < length ? before.size() : length;
    if (keep != 0 && out.data() != before.data())
    {
        std::memmove(out.data(), before.data(), keep);
    }
    for (auto i = keep; i < length; ++i)
    {
        out[i] = 0;
    }
    context_patch_reader patches(delta);
    while (!patches.done())
    {
        TAU_SHORA_TRY_ASSIGN(const auto patch, patches.next());
        if (std::uint64_t{patch.offset} + patch.bytes.size() > length)
        {
            return fail(errc::corrupt, "index_delta context patch exceeds context_length_after");
        }
        if (!patch.bytes.empty())
        {
            std::memcpy(out.data() + patch.offset, patch.bytes.data(), patch.bytes.size());
        }
    }
    if (crc32c(out.first(length)) != delta.context_crc_after)
    {
        return fail(errc::corrupt, "index_delta context checksum mismatch");
    }
    return {};
}

result<std::size_t> entry_bytes(const zone_delta& delta) noexcept
{
    TAU_SHORA_TRY_ASSIGN(auto body, zone_body_bytes(delta));
    return try_narrow<std::size_t>(entry_header_bytes + std::uint64_t{body});
}

result<std::size_t> entry_bytes(const index_delta& delta) noexcept
{
    TAU_SHORA_TRY_ASSIGN(auto body, index_body_bytes(delta));
    return try_narrow<std::size_t>(entry_header_bytes + std::uint64_t{body});
}

status encode_zone_delta(byte_writer& w, const zone_delta& d) noexcept
{
    TAU_SHORA_TRY_ASSIGN(auto body, zone_body_bytes(d));
    if (entry_header_bytes + std::uint64_t{body} > w.remaining())
    {
        return fail(errc::bounds, "output buffer too small");
    }
    const auto& f = d.fields;
    TAU_SHORA_TRY(write_entry_header(w, entry_type::zone_delta, body));
    TAU_SHORA_TRY(w.u32(f.zone));
    TAU_SHORA_TRY(w.u64(f.generation_before));
    TAU_SHORA_TRY(w.u64(f.generation_after));
    TAU_SHORA_TRY(w.u8(f.state_after));
    TAU_SHORA_TRY(w.u32(f.band_after));
    TAU_SHORA_TRY(w.u32(f.sealed_before));
    TAU_SHORA_TRY(w.u32(f.sealed_after));
    TAU_SHORA_TRY(w.u32(f.width));
    for (auto sum : d.sums)
    {
        TAU_SHORA_TRY(w.u32(sum));
    }
    TAU_SHORA_TRY(w.u32(f.tail_offset));
    TAU_SHORA_TRY(w.u32(static_cast<std::uint32_t>(d.tail_patch.size())));
    TAU_SHORA_TRY(w.u32(f.tail_length_after));
    TAU_SHORA_TRY(w.u32(f.tail_crc_after));
    return w.bytes(d.tail_patch);
}

status encode_index_delta(byte_writer& w, const index_delta& d) noexcept
{
    TAU_SHORA_TRY_ASSIGN(auto body, index_body_bytes(d));
    if (entry_header_bytes + std::uint64_t{body} > w.remaining())
    {
        return fail(errc::bounds, "output buffer too small");
    }
    TAU_SHORA_TRY(write_entry_header(w, entry_type::index_delta, body));
    TAU_SHORA_TRY(w.u16(d.index_slot));
    TAU_SHORA_TRY(w.u32(static_cast<std::uint32_t>(d.changes.size())));
    for (const auto& c : d.changes)
    {
        TAU_SHORA_TRY(w.u64(c.key));
        TAU_SHORA_TRY(w.u8(c.present ? 1 : 0));
        TAU_SHORA_TRY(w.bytes(c.value));
    }
    TAU_SHORA_TRY(w.u32(d.context_length_after));
    TAU_SHORA_TRY(w.u32(d.context_crc_after));
    TAU_SHORA_TRY(w.u16(static_cast<std::uint16_t>(d.patches.size())));
    for (const auto& p : d.patches)
    {
        TAU_SHORA_TRY(w.u32(p.offset));
        TAU_SHORA_TRY(w.u32(static_cast<std::uint32_t>(p.bytes.size())));
        TAU_SHORA_TRY(w.bytes(p.bytes));
    }
    return {};
}

result<zone_delta_view> decode_zone_delta(std::span<const std::uint8_t> body) noexcept
{
    byte_reader r(body);
    zone_delta_view v;
    auto& f = v.fields;
    TAU_SHORA_TRY_ASSIGN(f.zone, r.u32());
    TAU_SHORA_TRY_ASSIGN(f.generation_before, r.u64());
    TAU_SHORA_TRY_ASSIGN(f.generation_after, r.u64());
    TAU_SHORA_TRY_ASSIGN(f.state_after, r.u8());
    TAU_SHORA_TRY_ASSIGN(f.band_after, r.u32());
    TAU_SHORA_TRY_ASSIGN(f.sealed_before, r.u32());
    TAU_SHORA_TRY_ASSIGN(f.sealed_after, r.u32());
    TAU_SHORA_TRY_ASSIGN(f.width, r.u32());
    // The sum count depends on these two rules, so they are checked before the full set below.
    if (f.generation_after < f.generation_before)
    {
        return fail(errc::corrupt, "zone_delta generation goes backwards");
    }
    if (f.sealed_after < f.sealed_base())
    {
        return fail(errc::corrupt, "zone_delta sealed count goes backwards");
    }
    const auto sums = std::uint64_t{f.sealed_after - f.sealed_base()} * f.width;
    if (sums > r.remaining() / sizeof(std::uint32_t))
    {
        return fail(errc::corrupt, "truncated record");
    }
    TAU_SHORA_TRY_ASSIGN(v.sums.bytes, r.bytes(static_cast<std::size_t>(sums) * sizeof(std::uint32_t)));
    TAU_SHORA_TRY_ASSIGN(f.tail_offset, r.u32());
    TAU_SHORA_TRY_ASSIGN(auto patch, r.u32());
    TAU_SHORA_TRY_ASSIGN(f.tail_length_after, r.u32());
    TAU_SHORA_TRY_ASSIGN(f.tail_crc_after, r.u32());
    TAU_SHORA_TRY_ASSIGN(v.tail_patch, r.bytes(patch));
    TAU_SHORA_TRY(r.end());
    TAU_SHORA_TRY(check_zone_fields(f, v.sums.size(), v.tail_patch.size(), errc::corrupt));
    return v;
}

result<index_delta_view> decode_index_delta(std::span<const std::uint8_t> body) noexcept
{
    byte_reader r(body);
    index_delta_view v;
    TAU_SHORA_TRY_ASSIGN(v.index_slot, r.u16());
    TAU_SHORA_TRY_ASSIGN(v.change_count, r.u32());
    if (v.change_count > max_index_changes)
    {
        return fail(errc::corrupt, "index_delta has too many changes");
    }
    TAU_SHORA_TRY_ASSIGN(v.change_bytes, r.bytes(v.change_count * index_change_bytes));
    std::uint64_t previous = 0;
    for (std::uint32_t i = 0; i < v.change_count; ++i)
    {
        if (v.change_bytes[i * index_change_bytes + sizeof(std::uint64_t)] > 1)
        {
            return fail(errc::corrupt, "index_delta presence flag is invalid");
        }
        const auto change = v.change(i);
        TAU_SHORA_TRY(check_change(change, previous, i == 0, errc::corrupt));
        previous = change.key;
    }
    TAU_SHORA_TRY_ASSIGN(v.context_length_after, r.u32());
    TAU_SHORA_TRY_ASSIGN(v.context_crc_after, r.u32());
    TAU_SHORA_TRY_ASSIGN(v.patch_count, r.u16());
    const auto patches_start = r.position();
    for (std::uint16_t i = 0; i < v.patch_count; ++i)
    {
        TAU_SHORA_TRY_ASSIGN(auto offset, r.u32());
        TAU_SHORA_TRY_ASSIGN(auto length, r.u32());
        TAU_SHORA_TRY(r.skip(length));
        TAU_SHORA_TRY(check_patch(offset, length, v.context_length_after, errc::corrupt));
    }
    v.patch_bytes = body.subspan(patches_start, r.position() - patches_start);
    TAU_SHORA_TRY(r.end());
    return v;
}

result<entry_view> entry_reader::next() noexcept
{
    if (left_ == 0)
    {
        return fail(errc::invalid, "no journal entries left");
    }
    TAU_SHORA_TRY_ASSIGN(auto type, reader_.u8());
    TAU_SHORA_TRY_ASSIGN(auto flags, reader_.u8());
    TAU_SHORA_TRY_ASSIGN(auto reserved, reader_.u16());
    TAU_SHORA_TRY_ASSIGN(auto length, reader_.u32());
    if (flags != 0 || reserved != 0)
    {
        return fail(errc::corrupt, "journal entry has reserved bits set");
    }
    if (type == static_cast<std::uint8_t>(entry_type::job_progress)
        || type == static_cast<std::uint8_t>(entry_type::stripe_intent))
    {
        return fail(errc::unsupported, "journal entry type is reserved for a later format");
    }
    if (type != static_cast<std::uint8_t>(entry_type::zone_delta)
        && type != static_cast<std::uint8_t>(entry_type::index_delta))
    {
        return fail(errc::unsupported, "unknown journal entry type");
    }
    TAU_SHORA_TRY_ASSIGN(auto body, reader_.bytes(length));
    --left_;
    return entry_view{.type = static_cast<entry_type>(type), .body = body};
}

status entry_reader::finish() const noexcept
{
    if (left_ != 0)
    {
        return fail(errc::corrupt, "journal payload holds fewer entries than entry_count");
    }
    return reader_.end();
}

status validate_payload(std::span<const std::uint8_t> payload, std::uint32_t entry_count) noexcept
{
    entry_reader entries(payload, entry_count);
    while (!entries.done())
    {
        TAU_SHORA_TRY_ASSIGN(auto entry, entries.next());
        if (entry.type == entry_type::zone_delta)
        {
            TAU_SHORA_TRY(decode_zone_delta(entry.body));
        }
        else
        {
            TAU_SHORA_TRY(decode_index_delta(entry.body));
        }
    }
    return entries.finish();
}

result<scan_result> scan_member(
    const journal_descriptor& descriptor,
    std::uint32_t member,
    std::uint32_t slot,
    const group_source& source,
    std::span<std::uint8_t> scratch,
    std::span<scan_record> out
) noexcept
{
    TAU_SHORA_TRY(validate(descriptor));
    if (source.read == nullptr || slot >= descriptor.replicas.members)
    {
        return fail(errc::invalid, "invalid journal scan arguments");
    }
    if (scratch.size() < descriptor.group_max_bytes)
    {
        return fail(errc::bounds, "journal scan scratch is smaller than group_max_bytes");
    }
    scan_result result{.durable_through = descriptor.next_lsn - 1};
    auto last = descriptor.next_lsn - 1;
    std::uint64_t offset = 0;
    auto accept = [&](const scan_record& record) -> status
    {
        if (result.records == out.size())
        {
            return fail(errc::resource, "journal scan record capacity exceeded");
        }
        out[result.records++] = record;
        last = record.lsn;
        offset = record.offset + group_bytes(record.payload_bytes);
        return {};
    };
    auto note = [&](const group_candidate& candidate)
    {
        if (candidate.verified)
        {
            result.durable_through = larger(result.durable_through, candidate.durable_through);
        }
    };
    while (descriptor.region_bytes - offset >= block_bytes)
    {
        TAU_SHORA_TRY_ASSIGN(auto next, try_group(descriptor, member, slot, source, scratch, offset, last, false));
        note(next);
        if (next.found)
        {
            TAU_SHORA_TRY(accept(next.record));
            continue;
        }
        // Resync (4.6 step 2): the next group of an intact log starts at most group_max_bytes past the
        // invalid position. The position itself is a candidate too, so a header that is valid but off
        // the chain becomes a gap marker.
        const auto window_end = offset + descriptor.group_max_bytes;
        bool found = false;
        for (auto at = offset; at <= window_end && descriptor.region_bytes - at >= block_bytes; at += block_bytes)
        {
            TAU_SHORA_TRY_ASSIGN(auto candidate, try_group(descriptor, member, slot, source, scratch, at, last, true));
            note(candidate);
            if (candidate.found)
            {
                TAU_SHORA_TRY(accept(candidate.record));
                ++result.resyncs;
                found = true;
                break;
            }
        }
        if (!found)
        {
            break;
        }
    }
    result.end_offset = offset;
    return result;
}

result<merge_result> merge(
    const journal_descriptor& descriptor,
    std::span<const member_scan> members,
    const group_source& source,
    std::span<std::uint8_t> scratch_a,
    std::span<std::uint8_t> scratch_b,
    std::span<merged_group> out
) noexcept
{
    TAU_SHORA_TRY(validate(descriptor));
    if (source.read == nullptr || members.size() > descriptor.replicas.members)
    {
        return fail(errc::invalid, "invalid journal merge arguments");
    }
    if (scratch_a.size() < descriptor.group_max_bytes || scratch_b.size() < descriptor.group_max_bytes)
    {
        return fail(errc::bounds, "journal merge scratch is smaller than group_max_bytes");
    }
    merge_result merged{
        .first_lsn = descriptor.next_lsn,
        .end_lsn = descriptor.next_lsn,
        .stop_lsn = descriptor.next_lsn,
        .durable_through = descriptor.next_lsn - 1,
    };
    std::array<bool, max_members> seen{};
    for (const auto& m : members)
    {
        if (m.slot >= descriptor.replicas.members || seen[m.slot])
        {
            return fail(errc::invalid, "journal merge member slots are not distinct");
        }
        seen[m.slot] = true;
        merged.durable_through = larger(merged.durable_through, m.durable_through);
        std::uint64_t previous = descriptor.next_lsn - 1;
        for (const auto& record : m.records)
        {
            // Scan output satisfies these; checking them keeps every re-read inside the scratch.
            if (record.lsn <= previous || !holds_copy(record.lsn, m.slot, descriptor.replicas)
                || group_bytes(record.payload_bytes) > descriptor.group_max_bytes
                || record.durable_through >= record.lsn || record.durable_through < descriptor.next_lsn - 1)
            {
                return fail(errc::invalid, "journal merge input is not a member scan");
            }
            previous = record.lsn;
            merged.durable_through = larger(merged.durable_through, record.durable_through);
        }
    }
    std::array<std::size_t, max_members> cursor{};
    std::size_t count = 0;
    auto lsn = descriptor.next_lsn;
    for (;; ++lsn)
    {
        merged_group group{.lsn = lsn};
        group_header first;
        std::span<const std::uint8_t> first_payload;
        for (std::size_t m = 0; m < members.size(); ++m)
        {
            const auto& records = members[m].records;
            auto& c = cursor[m];
            while (c < records.size() && records[c].lsn < lsn)
            {
                ++c;
            }
            if (c == records.size() || records[c].lsn != lsn || records[c].how == acceptance::damaged)
            {
                continue;
            }
            const auto& record = records[c];
            auto scratch = group.copy_count == 0 ? scratch_a : scratch_b;
            TAU_SHORA_TRY_ASSIGN(auto copy, reread_copy(descriptor, source, members[m], record, scratch));
            if (!copy.ok)
            {
                continue;
            }
            auto payload = std::span<const std::uint8_t>(scratch.subspan(header_bytes, copy.header.payload_bytes));
            if (group.copy_count == 0)
            {
                first = copy.header;
                first_payload = payload;
            }
            else if (!same_shared_fields(first, copy.header))
            {
                return fail(errc::corrupt, "journal replicas disagree on shared header fields");
            }
            else if (!payload.empty() && std::memcmp(payload.data(), first_payload.data(), payload.size()) != 0)
            {
                return fail(errc::corrupt, "journal replicas disagree on payload bytes");
            }
            // One record per member and every member holds a placement slot, so this never exceeds
            // replicas <= max_replicas.
            group.copies[group.copy_count++] = {.member = members[m].member, .offset = record.offset};
        }
        if (group.copy_count == 0)
        {
            break;
        }
        if (count == out.size())
        {
            return fail(errc::resource, "journal merge output capacity exceeded");
        }
        group.payload_bytes = first.payload_bytes;
        group.payload_crc = first.payload_crc;
        group.entry_count = first.entry_count;
        group.flags = first.flags;
        out[count++] = group;
        if (group.txn_end())
        {
            merged.end_lsn = lsn + 1;
        }
        if (lsn == UINT64_MAX)
        {
            return fail(errc::corrupt, "journal LSN space exhausted");
        }
    }
    merged.stop_lsn = lsn;
    merged.groups = static_cast<std::size_t>(merged.end_lsn - merged.first_lsn);
    merged.loss = merged.durable_through >= merged.stop_lsn;
    return merged;
}

status check_loss(const merge_result& merged) noexcept
{
    if (merged.loss)
    {
        return fail(errc::corrupt, "the journal proves that an acknowledged transaction is lost");
    }
    return {};
}
} // namespace tau::shora::journal_format
