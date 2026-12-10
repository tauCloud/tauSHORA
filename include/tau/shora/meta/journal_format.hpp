#pragma once
// The on-media format of the per-member metadata journal (RFC 0023 sections 4.1-4.3 and 4.6 steps 2-3):
// group headers and payload entries, the scan of one member's ring with bounded resync, and the merge of
// every member's chain into one LSN sequence with proof of loss. This is a pure codec: callers supply
// the ring bytes through a group_source and every output buffer. Part of the freestanding core (D11):
// it never throws or allocates, and scripts/check_core.py builds it with -fno-exceptions -fno-rtti.
#include <tau/shora/base/byte_io.hpp>
#include <tau/shora/base/core.hpp>
#include <tau/shora/base/result.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace tau::shora::journal_format
{
inline constexpr std::uint64_t group_magic = 0x31304C4E524A5354ULL; // "TSJRNL01" little-endian
inline constexpr std::uint16_t format_version = 1;
inline constexpr std::size_t header_bytes = 96;
inline constexpr std::size_t block_bytes = 4096;
inline constexpr std::size_t entry_header_bytes = 8;
inline constexpr std::uint16_t txn_end_flag = 1;
inline constexpr std::uint32_t max_members = 255;
inline constexpr std::uint32_t max_replicas = 4; // parity() + 1 is at most 3

using incarnation_id = std::array<std::uint8_t, 16>;

// Which members hold the copies of a group (4.1). RAID0, single, mirror, RAID5 and RAID6 rotate;
// RAID10 keeps both copies of a group on one mirror pair.
enum class replica_layout : std::uint8_t
{
    rotating,
    mirror_pairs
};

struct replica_config
{
    replica_layout layout = replica_layout::rotating;
    std::uint32_t members = 1;
    std::uint32_t replicas = 1; // parity() + 1
};

// rotating: 1 <= replicas <= min(members, 4), members <= 255. mirror_pairs: an even member count and two
// replicas.
status validate(const replica_config& config) noexcept;

// The roster slot that holds copy `replica` of group `lsn`. rotating: (lsn + replica) mod members.
// mirror_pairs with k = members / 2 pairs: slot lsn mod k for replica 0, that slot + k for replica 1.
result<std::uint32_t> replica_slot(std::uint64_t lsn, std::uint32_t replica, const replica_config& config) noexcept;

// What the checkpoint's journal descriptor (3.3) tells the scanner about the current epoch.
struct journal_descriptor
{
    incarnation_id incarnation{};
    std::uint64_t epoch = 0;
    std::uint64_t next_lsn = 1;   // first LSN of the epoch; LSN 0 is never written
    std::uint64_t membership = 0; // journal membership epoch the rings are written under
    std::uint64_t region_bytes = 0;
    std::uint32_t group_max_bytes = 0;
    replica_config replicas;
};

// next_lsn >= 1; region_bytes a positive multiple of 4 KiB; group_max_bytes a multiple of 4 KiB with
// 4 KiB <= group_max_bytes <= region_bytes / 4; a valid replica_config.
status validate(const journal_descriptor& descriptor) noexcept;

// A decoded group header (4.2). Magic, format, header_crc and the reserved bytes are not stored: decode
// checks them and encode writes them.
struct group_header
{
    std::uint16_t flags = 0;
    incarnation_id incarnation{};
    std::uint64_t epoch = 0;
    std::uint64_t lsn = 0;
    std::uint64_t prev_on_member = 0;
    std::uint64_t durable_through = 0;
    std::uint64_t membership = 0;
    std::uint32_t payload_bytes = 0;
    std::uint32_t payload_crc = 0;
    std::uint32_t entry_count = 0;
    std::uint8_t slot = 0;
    std::uint8_t replica = 0;
    std::uint8_t replica_count = 0;

    constexpr bool txn_end() const noexcept
    {
        return (flags & txn_end_flag) != 0;
    }
};

// The padded on-media size of a group: the header and payload rounded up to 4 KiB.
constexpr std::uint64_t group_bytes(std::uint32_t payload_bytes) noexcept
{
    return (header_bytes + std::uint64_t{payload_bytes} + block_bytes - 1) / block_bytes * block_bytes;
}

// Writes the 96 header bytes, including header_crc, into out[0..96).
status encode_header(const group_header& header, std::span<std::uint8_t> out) noexcept;

// Decodes and checks a header on its own: size, magic, format, header_crc, flags, reserved bytes, and
// 1 <= replica_count, replica < replica_count. Every failure is errc::corrupt.
result<group_header> decode_header(std::span<const std::uint8_t> bytes) noexcept;

// Writes one copy of a group: the header with payload_bytes and payload_crc taken from `payload`, then
// the payload, then zero padding. Returns the padded size, which must fit `out`.
result<std::size_t> encode_group(
    group_header header,
    std::span<const std::uint8_t> payload,
    std::span<std::uint8_t> out
) noexcept;

// True when the fields that every replica of a group carries (4.2, "shared") are equal.
bool same_shared_fields(const group_header& a, const group_header& b) noexcept;

// Checks a decoded header against the epoch and against the member it was read from: incarnation,
// epoch, journal membership, replica count, slot, replica_slot(lsn, replica) == slot, an LSN at or after
// next_lsn, next_lsn - 1 <= durable_through < lsn, and a group that fits group_max_bytes. Each failure is
// errc::corrupt with its own message.
status check_header(const group_header& header, const journal_descriptor& descriptor, std::uint32_t slot) noexcept;

// --- Payload entries (4.3) ---------------------------------------------------------------------------

enum class entry_type : std::uint8_t
{
    zone_delta = 1,
    index_delta = 2,
    job_progress = 3,  // reserved for S1-17; version 1 rejects it
    stripe_intent = 4, // reserved for S1-18; version 1 rejects it
};

inline constexpr std::size_t index_value_bytes = 32;
inline constexpr std::size_t index_change_bytes = 8 + 1 + index_value_bytes;
inline constexpr std::uint32_t max_index_changes = 65536;

// Little-endian u32 values inside a decoded entry.
struct le_u32_view
{
    std::span<const std::uint8_t> bytes;

    constexpr std::size_t size() const noexcept
    {
        return bytes.size() / 4;
    }

    constexpr std::uint32_t operator[](std::size_t i) const noexcept
    {
        return std::uint32_t{bytes[4 * i]} | (std::uint32_t{bytes[4 * i + 1]} << 8)
               | (std::uint32_t{bytes[4 * i + 2]} << 16) | (std::uint32_t{bytes[4 * i + 3]} << 24);
    }
};

// The fixed fields of a zone_delta; the codec checks only the rules that need no replay state.
struct zone_delta_fields
{
    std::uint32_t zone = 0;
    std::uint64_t generation_before = 0;
    std::uint64_t generation_after = 0;
    std::uint8_t state_after = 0;
    std::uint32_t band_after = 0;
    std::uint32_t sealed_before = 0;
    std::uint32_t sealed_after = 0;
    std::uint32_t width = 0;
    std::uint32_t tail_offset = 0;
    std::uint32_t tail_length_after = 0;
    std::uint32_t tail_crc_after = 0;

    // The stripe count the new sums start at: 0 after a generation change, else sealed_before.
    constexpr std::uint32_t sealed_base() const noexcept
    {
        return generation_after != generation_before ? 0 : sealed_before;
    }
};

struct zone_delta
{
    zone_delta_fields fields;
    std::span<const std::uint32_t> sums; // (sealed_after - sealed_base()) * width shard CRCs
    std::span<const std::uint8_t> tail_patch;
};

struct zone_delta_view
{
    zone_delta_fields fields;
    le_u32_view sums;
    std::span<const std::uint8_t> tail_patch;
};

struct index_change_record
{
    std::uint64_t key = 0;
    bool present = false;
    std::array<std::uint8_t, index_value_bytes> value{}; // zero when absent
};

struct context_patch
{
    std::uint32_t offset = 0;
    std::span<const std::uint8_t> bytes;
};

struct index_delta
{
    std::uint16_t index_slot = 0;
    std::span<const index_change_record> changes;
    std::uint32_t context_length_after = 0;
    std::uint32_t context_crc_after = 0;
    std::span<const context_patch> patches;
};

struct index_delta_view
{
    std::uint16_t index_slot = 0;
    std::uint32_t change_count = 0;
    std::span<const std::uint8_t> change_bytes; // change_count records of index_change_bytes
    std::uint32_t context_length_after = 0;
    std::uint32_t context_crc_after = 0;
    std::uint16_t patch_count = 0;
    std::span<const std::uint8_t> patch_bytes; // patch_count {u32 offset, u32 length, bytes}

    index_change_record change(std::size_t i) const noexcept;
};

// Reads the patches of a decoded index_delta_view in order. decode_index_delta has already checked them.
class context_patch_reader
{
public:
    explicit context_patch_reader(const index_delta_view& view) noexcept
        : reader_(view.patch_bytes)
        , left_(view.patch_count)
    {
    }

    constexpr bool done() const noexcept
    {
        return left_ == 0;
    }

    result<context_patch> next() noexcept;

private:
    byte_reader reader_;
    std::uint16_t left_ = 0;
};

// The fixed bytes of an index_delta body (slot, counts, context length and CRC), and of a patch header.
inline constexpr std::size_t index_delta_fixed_bytes = 16;
inline constexpr std::size_t context_patch_header_bytes = 8;

// Context patches (4.3, S1-7e). The context an index_delta leaves is the previous one resized to
// context_length_after, added bytes zero, with the delta's patches written over it in order.
//
// The patches that turn `before` into `after`: the runs where `before`, resized to after.size(), and
// `after` differ, joined across equal gaps shorter than a patch header. When they would carry more
// than a quarter of `after`, headers included, or need more than out.size() patches, the single
// patch {0, after.size()} replaces them. Returns the number written to `out`; the patches view
// `after`. errc::invalid when out is empty but a patch is needed, errc::bounds for a context of 4 GiB.
result<std::size_t> diff_context(
    std::span<const std::uint8_t> before,
    std::span<const std::uint8_t> after,
    std::span<context_patch> out
) noexcept;

// Writes the context `delta` leaves after `before` to out.first(delta.context_length_after) and checks
// context_crc_after (errc::corrupt). errc::bounds when `out` is shorter. `out` may start where
// `before` starts, but must not overlap it otherwise.
status patch_context(
    std::span<const std::uint8_t> before,
    const index_delta_view& delta,
    std::span<std::uint8_t> out
) noexcept;

// Size of the entry (header and body) that encode_zone_delta or encode_index_delta writes.
result<std::size_t> entry_bytes(const zone_delta& delta) noexcept;
result<std::size_t> entry_bytes(const index_delta& delta) noexcept;

// Write one entry header and body. The delta must satisfy the structural rules that decode checks.
status encode_zone_delta(byte_writer& writer, const zone_delta& delta) noexcept;
status encode_index_delta(byte_writer& writer, const index_delta& delta) noexcept;

// Decode one entry body. Structural violations are errc::corrupt.
result<zone_delta_view> decode_zone_delta(std::span<const std::uint8_t> body) noexcept;
result<index_delta_view> decode_index_delta(std::span<const std::uint8_t> body) noexcept;

struct entry_view
{
    entry_type type = entry_type::zone_delta;
    std::span<const std::uint8_t> body;
};

// Walks the entries of one group payload. A non-zero entry flags or reserved field, a body that runs
// past the payload, or bytes left after entry_count entries are errc::corrupt; types other than
// zone_delta and index_delta are errc::unsupported.
class entry_reader
{
public:
    entry_reader(std::span<const std::uint8_t> payload, std::uint32_t entry_count) noexcept
        : reader_(payload)
        , left_(entry_count)
    {
    }

    constexpr bool done() const noexcept
    {
        return left_ == 0;
    }

    result<entry_view> next() noexcept;

    // After the last entry: fails when payload bytes are left over.
    status finish() const noexcept;

private:
    byte_reader reader_;
    std::uint32_t left_ = 0;
};

// Decodes every entry of a payload with the checks above.
status validate_payload(std::span<const std::uint8_t> payload, std::uint32_t entry_count) noexcept;

// --- Scan and merge (4.6 steps 2 and 3) --------------------------------------------------------------

// Reads `out.size()` bytes at byte `offset` of the journal ring of `member` (an index the caller
// chooses). errc::io and errc::unavailable mean the bytes cannot be read (a latent sector error or a
// failed member); the scan treats them like invalid bytes. Any other failure stops the scan or merge.
struct group_source
{
    status (*read)(void* context, std::uint32_t member, std::uint64_t offset, std::span<std::uint8_t> out) = nullptr;
    void* context = nullptr;
};

enum class acceptance : std::uint8_t
{
    chained,  // prev_on_member equals the previous accepted LSN on this member; payload intact
    damaged,  // chained, but the payload CRC failed or the payload could not be read
    resynced, // found by resync after an invalid position; prev_on_member is only a gap marker
};

// One accepted group of a member's chain: 32 bytes, so a scan needs at most
// region_bytes / 4096 * 32 bytes (8 MiB per GiB of ring). The merge re-reads the full header.
struct scan_record
{
    std::uint64_t lsn = 0;
    std::uint64_t offset = 0;
    std::uint64_t durable_through = 0;
    std::uint32_t payload_bytes = 0;
    std::uint16_t flags = 0;
    acceptance how = acceptance::chained;
};

static_assert(sizeof(scan_record) <= 32);

struct scan_result
{
    std::size_t records = 0;      // entries written to the output span
    std::uint64_t end_offset = 0; // ring offset after the last accepted group
    std::size_t resyncs = 0;      // gaps bridged by resync
    // The largest durable_through of every header the scan read that passed decode_header and
    // check_header, accepted or not (rejected resync candidates and off-chain headers included); at
    // least next_lsn - 1. Proof of loss uses it (4.6 step 3).
    std::uint64_t durable_through = 0;
};

// Scans one member's ring from offset 0 (4.6 step 2). `slot` is the member's roster slot under the
// descriptor's journal membership; `member` is passed through to `source`. `scratch` must hold
// group_max_bytes. Accepted groups go to `out` in ring order, with strictly increasing LSNs; running out
// of room is errc::resource.
result<scan_result> scan_member(
    const journal_descriptor& descriptor,
    std::uint32_t member,
    std::uint32_t slot,
    const group_source& source,
    std::span<std::uint8_t> scratch,
    std::span<scan_record> out
) noexcept;

struct member_scan
{
    std::uint32_t member = 0; // passed to group_source
    std::uint32_t slot = 0;
    std::span<const scan_record> records; // from scan_member
    std::uint64_t durable_through = 0;    // scan_result::durable_through
};

struct copy_location
{
    std::uint32_t member = 0;
    std::uint64_t offset = 0;
};

// One group of the merged log. `copies` lists every copy that verified on re-read, in member order;
// apply reads copies[0] and may fall back to the others.
struct merged_group
{
    std::uint64_t lsn = 0;
    std::uint32_t payload_bytes = 0;
    std::uint32_t payload_crc = 0;
    std::uint32_t entry_count = 0;
    std::uint16_t flags = 0;
    std::uint8_t copy_count = 0;
    std::array<copy_location, max_replicas> copies{};

    constexpr bool txn_end() const noexcept
    {
        return (flags & txn_end_flag) != 0;
    }
};

static_assert(sizeof(merged_group) <= 88);

struct merge_result
{
    std::uint64_t first_lsn = 0;       // descriptor.next_lsn
    std::uint64_t end_lsn = 0;         // one past the last group of the last complete transaction
    std::uint64_t stop_lsn = 0;        // first LSN with no verified copy
    std::uint64_t durable_through = 0; // largest durable_through of any verified header, or next_lsn - 1
    std::size_t groups = 0;            // end_lsn - first_lsn entries of the output span
    bool loss = false;                 // durable_through >= stop_lsn: an acknowledged transaction is gone
};

// Merges member chains (4.6 step 3). Every copy the scan accepted undamaged is re-read through `source`
// and verified again (header CRC, check_header, LSN, payload CRC); a copy that cannot be read or fails
// is treated as damaged and skipped. Verified copies of one LSN must agree in the shared header fields
// and the payload bytes (errc::corrupt otherwise). The groups [first_lsn, end_lsn) go to `out`, which
// needs room for stop_lsn - first_lsn groups (errc::resource otherwise). The scratch buffers each hold
// group_max_bytes. A proven loss is reported, not failed: check_loss turns it into the refusal. Each
// member's records must be its scan_member output, with distinct slots (errc::invalid otherwise).
result<merge_result> merge(
    const journal_descriptor& descriptor,
    std::span<const member_scan> members,
    const group_source& source,
    std::span<std::uint8_t> scratch_a,
    std::span<std::uint8_t> scratch_b,
    std::span<merged_group> out
) noexcept;

// errc::corrupt when the merge proved that an acknowledged transaction is missing.
status check_loss(const merge_result& merged) noexcept;
} // namespace tau::shora::journal_format
