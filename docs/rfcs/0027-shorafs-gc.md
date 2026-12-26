# 0027 · shoraFS reclamation, placement and clean reads

[RFC 0028](0028-shorafs-batch-gc.md) supersedes the placement, scheduling
and single-zone collection policy below. The cache contract still applies.

Experimental, implemented for [format 2](0026-shorafs-extents.md). The on-disk
encoding stays unchanged. The single filesystem owner holds the volume lease
and serializes reads, mutations, manual controls and reclamation. Format 1
and offline checking never collect.

## Placement and pressure

Count allocated pages, including padding at EOF, as live. Holes contribute
nothing. Written bytes come from the native write pointers, including
unreachable appends. The difference is garbage. All space counters use the
logical RAID volume, before replication or parity.

1. Classify a page-aligned write overlapping allocated data as hot. Send
   new runs, including writes into holes, to the cold stream. A write can
   touch both kinds and then goes entirely to the hot stream. This predicts
   overwrite frequency independently of the read cache.
2. Prefer a matching or unclassified tail, then a new zone, then a different
   stream's tail. Under tight open/active limits, on small volumes or with
   multiple leftover tails, use existing space first. Count bytes crossing
   a known stream boundary. Labels are hints and start unknown on mount.
3. On volumes of at least four zones keep one empty zone out of foreground
   allocation. Smaller volumes have best-effort reclamation. A request needs
   room for its entire padded append while its previous version remains
   reachable. The reserve alone cannot guarantee progress at arbitrary
   occupancy, with fragmented tails, or after exhausting metadata.
4. Plan before publishing. On pressure, attempt at most one pass per zone
   in the volume, replanning after each pass. Return ENOSPC when the
   request cannot fit. An unsuccessful write may have moved existing
   extents or flushed earlier writes. It cannot expose a partial replacement.

## Evacuate one zone

Build live counts from the mounted extent graph. Prefer a written zone
with zero live references. Otherwise maximize reclaimable sectors among
victims with a single destination that can hold all surviving extents.
Choose the tightest fitting destination. A manual pass reports false if
nothing is eligible. There is no background worker.

Read survivors in physical order via the native extent verifier, checking
generation, written bounds and CRC32C. Pack whole extents across file
boundaries into at most 1 MiB per append. Preserve inode, logical offset,
visible length, checksum, index slot and successor. Change only LBA and
zone generation. Publish each pack with its index changes in one native
append transaction. Install each successful update in memory immediately.
The destination becomes cold. No file content version changes.

Flush the array even for a wholly dead victim. This also protects earlier
unlinks and truncates. Recompute reachability and require zero live sectors
before asking the native volume to reset the victim. The native layer owns
reset ordering and generation changes. A failed copy, publication or
barrier stops the pass before reset. After interruption, normal journal
replay can select a mixture of old and relocated packs. Rescan the resulting
graph on the next pass. No persistent collector cursor is needed.

The current algorithm scans the namespace and zone reports. Victim selection
can take quadratic time in the zone count. A foreground write can wait for
all relocation, flush and reset work. See the [95% measurements](../shorafs-steady.md).

## File cache identity

Each mount has a fresh cache attachment. Within it, inode and content
transaction identify immutable bytes. Existing files start at the recovered
transaction. Creation, writes and truncates use the publishing transaction.
Retire the old version after publication. Unlink and replacement retire the
removed identity. A pure rename or relocation keeps the source version
and pins. Read-modify-write and relocation bypass cached file pages.

The [cache](../file-cache.md) uses second-touch admission and optional
manual selection of whole files or ranges. All copies are clean. A pinned
page reserves RAM until unpin, invalidation or teardown. The optional external
tier requires an expected page checksum held independently of the tier.
shoraFS learns it from a verified extent read on promotion. Losing any cache
state must cause at most a miss. Recovery never consults this tier.

The [Linux control ABI](../../include/tau/shora/fs/control.hpp) uses a
128-byte version 1 request and response on an open regular file. Offset and
length are bytes. UINT64_MAX selects through EOF. Drop, statistics and
collection require the default range. Statistics and GC refer to the entire
mounted filesystem. See the [commands and C++ API](../shorafs.md#cache-and-collection).

The optional online clean-tier snapshot uses a separate output-only
`fs_tier_ioctl` command, `_IOR('S', 0xb5, fs_tier_stats)`. Its 72-byte
response contains two 32-bit words for version 1 and device availability,
then eight 64-bit words for slots, hits, misses, writes, errors, corrupt,
eligible and eligible_hits. It has no input payload or embedded pointers.
The existing `fs_ioctl` number, 128-byte layout and operation codes remain
unchanged. A daemon without this command returns ENOTTY. Clients must
check success and the version before interpreting the response.
