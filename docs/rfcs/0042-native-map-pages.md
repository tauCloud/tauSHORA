# RFC 0042 · Native RAID v9 paged checkpoints

Status is experimental. V9 implements full-domain addressing, a protected
page directory and pooled partial tails. It keeps the certificate, journal,
barriers, generation fences and physical recovery rules of [RFC 0023](0023-write-back-journal-and-async-io.md).
The [HC620 simulation](0024-hc620-paged-recovery.md) is the earlier design
estimate. This implementation still reads the complete reachable map and
index graph before serving requests.

## Selection and compatibility

`shora native-array-create LAYOUT POOL ZONES --format 9 FILE...` selects v9
on fresh members. The rotating RAID5 variant accepts the same option.
The default writer remains v8. The reader selects the version from the
certified root. Existing v8 arrays retain their encoding, tail addresses
and capacity limits. V5 through v7 and unknown versions are rejected.
Changing just a v8 version field never produces a valid v9 array.

The native RAID version and [shoraFS version](0041-shorafs-format3.md)
are independent. Formatting or upgrading a filesystem does not convert
its array. For offline migration of supported regular-file members,
`shora native-migrate-v9 DEST_DIR SOURCE_FILE...` constructs a distinct
destination. Finish jobs, sync and release all source writers first. The
source opens read-only. The copy reconstructs placements and native
checksums and verifies the destination without external caches. Keep the
source for rollback. No operation changes a live v8 array to v9 in place.

## Per-member conventional space

Let P be the persisted physical zone count, at most 65,536. Above 1,024
physical zones reserve four spare bands. The largest logical map then has
P − 4 zones. The HC620 profile has P = 51,632 and up to 51,628 logical
zones. For smaller devices retain v8's minimum of one spare and default
of two when possible. Increasing the logical count never changes the map
arena size or the checksum key domain.

The protected auxiliary area starts after the checkpoint store. Lay it
out in the following order.

1. Reserve twice min(P, 1,024) tail records. Each has size
   round_up(full stripe bytes + 512, 4,096).
2. Reserve the checksum radix tree for the full growable logical domain.
   Each stripe has ceil(members / 8) consecutive keys. Include branch,
   CoW and deferred page reserves.
3. Place the journal at the next 1 MiB boundary. Its default size uses
   the existing quarter-space rule after subtracting the page reservation
   below, with a 4 MiB minimum and 1 GiB maximum.
4. The map starts exactly at the end of that journal. Reserve two 4 KiB
   slots per chunk for ceil((256 KiB + 200P) / 4,000) chunks. New arrays
   require the entire reservation to be zero on each member.
5. User indexes start beyond both copies of every reserved map page.

| P | Maximum chunks | Reserved bytes per member | Maximum directory bytes before enrollment |
|---:|---:|---:|---:|
| 6 | 66 | 540,672 | 1,111 |
| 51,632 | 2,648 | 21,692,416 | 42,423 |
| 65,536 | 3,343 | 27,385,856 | 53,543 |

The map budget charges 200 bytes per logical zone to include ownership
and a possible 128-byte volume name. It also charges each embedded index
for its ID, owner and reserved or live root size. Large user contexts can
exhaust the map budget before the maximum count of 64 indexes. The
certified directory and replacement suffix have a separate 192 KiB limit.
Admission checks both budgets, including in-flight root reservations.
`native-inspect` reports required and available bytes for each. Reported
capacity also depends on sector and stripe sizes, index geometry and the
actual conventional space of the smallest member.

## Root and page encoding

All integers are little endian. Strings have a u32 length in bytes. The
checkpoint store certifies a small root containing these fields in order.

| Offset | Type | Meaning |
|---:|---|---|
| 0 | string | `tauSHORA-native` |
| 19 | u32 | Native version 9 |
| 23 | u32 | Directory version 1 |
| 27 | u32 | P |
| 31 | u64 | Map offset relative to auxiliary start |
| 39 | u64 | Membership epoch when the native image was published |
| 47 | u32 | Canonical image length L |
| 51 | u32 | Number of entries N = ceil(L / 4,000) |
| 55 | N × 16 bytes | Page references in logical page order |

Each reference is a u64 generation, u32 physical slot and u32 CRC32C
covering the entire 4 KiB page. For logical page i, only slots 2i and
2i + 1 are valid. The byte address relative to auxiliary start is the
map offset plus 4,096 times the slot. The store may append its bounded
replacement annotation after the directory during enrollment.

| Offset | Type | Page contents |
|---:|---|---|
| 0 | string | `tauSHORA-native-page` |
| 24 | u32 | Page version 1 |
| 28 | string | 36-byte store incarnation |
| 68 | u64 | Generation of the native checkpoint that wrote this page |
| 76 | u64 | Auxiliary-relative map offset |
| 84 | u32 | Logical page i |
| 88 | u32 | Physical slot |
| 92 | u32 | Bytes used, min(4,000, L − 4,000i) |
| 96 | 4,000 bytes | Image slice followed by zero padding |

The canonical image follows the native v8 field order including the
magic, with version 9. Each zone row appends a u32 tail slot after the
tail CRC, giving 37 bytes per row. Volume extents encode ownership.
Physical band allocation is reconstructed from the unique live band
numbers and durable generations. Index roots, journal descriptor, job
cursor and maintenance state follow. The v9 rebuild annotation uses
version 2 and a u32 completed-prefix length in place of the v8 per-zone
completion blob. Each completed zone precedes every pending zone.
The descriptor must fit the 4 KiB store annotation allowance.

## Publication and reuse

Take a consistent cut under the existing exclusive publication guard.
Reserve slots for changed tails and capture each deferred index. Serialize
the canonical image with the next store sequence as journal epoch.
Compare each chunk byte for byte against the last certified image.

* An unchanged chunk under the same membership keeps its slot, generation
  and checksum. A changed chunk takes the opposite slot with the new
  generation. A newly needed chunk starts at its even slot. A membership
  change refreshes every reachable page.
* Submit new page images, CoW index pages and changed tail records in
  the same protected checkpoint operation. The existing data barrier
  and member flushes precede root certification. Keep the old directory
  authoritative until successful publication. A failed I/O poisons the
  active writer and requires reassembly.
* Advance the durable directory, index captures, band allocator and
  tail references only after certification. The commit starts a fresh
  journal epoch. Recovery never guesses which slot is newer by scanning
  uncertified media. A process interruption leaves either complete
  certified graph recoverable according to the store's selection rules.

Logical growth, ownership edits and maintenance updates use this same
publication path. Variable-length directory changes can shift later
chunks and cause more pages to be rewritten. A checkpoint still scans
the complete in-memory zone map to find changes.

## Journal and FLUSH

One zone delta must fit a complete journal group. With four members,
4 KiB sectors, 256 MiB zones and 64 KiB stripe units, the minimum group
sizes are 320 KiB for RAID0, 192 KiB for RAID10, 256 KiB for RAID5 and
192 KiB for RAID6. If the combined zone and index changes of a capture
outgrow the ring, publish a full checkpoint covering the capture.

FLUSH takes a sparse snapshot of zones with staged or in-flight batches.
Keep each zone in that set through installation or reset. Under exclusive
state access, recheck the covered completion frontier so a racing seal
cannot strand a promised prefix. The [journal and rebuild tests](../../tests/array/v9_rebuild_test.cpp)
exercise a high-zone seal at this boundary and a capture larger than one
ring.

## Partial tails and overlays

At most min(P, 1,024) nonempty tails may be live, including tails in
closed or early-finished zones. Reserve capacity at admission until
sealing completes or reset releases it. A checkpoint protects every old
referenced slot, even when the zone was sealed or reset in memory.
Unchanged tails retain their slots. Changed nonempty tails take free
slots in logical order. Empty tails use UINT32_MAX. Tail payload framing
remains that of v8. Verify uniqueness, bounds, versions and lengths before
journal replay. Replay enforces the live-tail limit at transaction
boundaries. An exhausted pool requires sealing or resetting a zone.

V9 caps the sum of deferred request overlay quotas at 16,384 radix pages.
With user indexes, the checksum tree gets at most three quarters of this
budget. Divide the rest evenly across user indexes, capped at each tree's
page count and the 4,096-page default. Repartition only on assembly or
with clean overlays under exclusive admission. Capture buffers, recovery
scratch and clean caches consume additional memory. Neither this quota nor
the tail slot count is a process RSS limit.

## Recovery and limits

Select a certified root. Check arena bounds, directory length, generation
and slot identity before allocating the image. Read the active pages in
physical windows of at most 1 MiB, with at most two slots per chunk.
Retry a bad or missing replica on other members at the same referenced
address. Reject the assembly if no replica matches the certified CRC,
incarnation, slot, identity, used length and padding.

Cross-check the body geometry against the directory. The map must start
at journal end, membership must match the journal descriptor and the
newest referenced generation must be the native journal epoch. A store
maintenance publication can carry that epoch forward. A replacement
suffix may supersede a previous maintenance request. Resume from the
verified rebuild frontier. Reconstruct band ownership, validate all
non-overlapping reservations and process only valid committed journal
transactions before exposing the array. Reconcile physical write pointers
using the existing quarantine and remap rules. A strict scrub checks every
replica. Replacement verifies the map on the new members before clearing
the job. No external cache supplies recovery evidence.

The current reader retains the canonical image and full logical zone
table. At maximum P the image is bounded by 13,372,000 bytes. During
publication the next image and changed-page buffers also occupy memory.
Cold recovery additionally scans all reachable embedded indexes. It has
no fixed wall-clock bound on a failing member. The lazy allocator and
active-only recovery estimates in RFC 0024 remain future work. The
checkpoint timer policy is unchanged.

[Map tests](../../tests/array/v9_map_test.cpp) check the directory,
unaltered-page reuse, reserve boundaries, replica fallback and malformed
pages even when their checksums and certificates have been recomputed.
[Recovery tests](../../tests/array/v9_recovery_test.cpp) exercise stale
images and interrupted publication. Sparse full-geometry testing,
physically filling disks and attended loss of power are separate evidence.
