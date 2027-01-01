# RFC 0053 · Sequential slot deltas for logged overwrites

**Status** · Experimental. Bound Format 3 on native v9.

## Estimate before implementation

Use the [grouped trace](../shorafs-logged.md#grouped-installation).
A single member transfers 64,000 pages/s. Charge 180 ms per 16,384
writes and 100 µs per command. Estimate 36 commands for the pack,
checksums, map and barriers plus two per MiB of index. Include a
final fold. Exclude setup, CPU, log service, contention and GC.

| Dense file | HDD B written / read per page | Commands/page | B written / read per SSD leg | Slot table | Mean turn | Pages/s | Cold transfer |
|---|---:|---:|---:|---:|---:|---:|---:|
| 32 GiB | 3,230 / 3,230 | 0.0045 | 4,610 / 4,610 | 159 MiB | 591 ms | 27,714 | 4.7 s |
| 1 TiB | 3,658 / 3,658 | 0.0054 | 4,610 / 4,610 | 244 MiB | 646 ms | 25,359 | 6.8 s |

Allow 6.4 and 8.4 changed pairs per overwrite, respectively, and
2.6 and 4 million slots after 1,200,128 distinct writes. The first
pair estimate uses the peak grouped edit. Allow two more to split
extents and their proofs at lower write density. Assume warm records, ample
arena, 512-byte log alignment and full turns. Count 17 pairs per
16 changes, 32 pairs per leaf, 64/63 for parents and 0.004 native
pages per write. A partial group or another fold costs more.
Budget two tables for a complete replacement. Cold transfer assumes one scan of the
unfolded file index at 250 MiB/s (49,152 and 1,572,864 base pairs)
and 1.2 GiB of dirty images with framing at 2 GiB/s on a single leg.
Allow another 0.7 s for a second serial log scan. Restart also pays
for seeks, native assembly, validation and any pack check or remap.

## Choice

An SSD redirect can describe the generation, band, old and new
sealed counts, every shard CRC, parity layout, exact file mapping,
attributes, pack CRC and both anchors. It must also carry the actual
unsealed bytes or leave them protected elsewhere. With a bound
recovery path that applies this before native pointer reconciliation,
only the full stripes and redundancy need member flush and verification
per pack. Retain the old owners and prevent reset. A durable redirect
on every leg must precede image reuse. Both head generations and a
surviving leg must select a complete history across wrap and fold.

At 65,422 pages the RFC 0052 path union costs 0.98 index pages per
write. Even eliminating every barrier gives 64,000 / 2.96 or 21,622
pages/s. Larger redirects with a dense rebuild could meet the goal.
They need a second native recovery and repair path. An SSD arena
would add about 7.1 KiB per leg per write at 1.78 index pages and
still need an independent HDD base for untouched records.

Append changed slots sequentially inside the replicated file index.
One ordinary checkpoint per pack fits the estimate. No new SSD
dependency. Losing a single-device log can lose acknowledged
changes. Either known-current mirror survivor permits read-only
recovery.

## Encoding and order

Keep a dense base of ordinary slot pairs. Append groups of one
directory pair containing 16 little-endian u32 logical slots and
16 ordinary pairs in that order. Pad with null slots and zero pairs.
Keep each slot CRC bound to the logical address. Context 7 adds
two u32 counts in pairs, base size and suffix length, after the
pack CRC in context 6. Keep the applied and required anchors H and R.
Replay in order before walking the filesystem. The last pair wins.
The inode chain and extent trees define live slots. Deletion needs
no tombstone. Trim a free tail at publication. Ignore old pairs
beyond the current high water. Reuse and growth write fresh pairs.
Require complete coverage of newly allocated slots.

A worker can start a suffix on a group or a stable overwrite edit
of at least 256 pairs. Group whole aligned inline overwrites that
preserve EOF. Count pages, including superseded images. Admit
unchanged-size attribute frames within a 32,768-frame bound.
Once active, encode every file edit, including namespace changes,
clips, direct references, carried images, foreground drain and
collection. Native remaps preserve the file root.

Keep up to 512 pointers to directories of 256 pointers to chunks
of 64 pairs. Copy the root and only modified directories and
chunks. Keep the earlier table for the borrowed reader. Verify the
physical pairs through the published root and the logical edit
through the new table. Check every shard and tail as in
[RFC 0052](0052-shorafs-grouped-installation.md). Only then advance
the floor on all legs.

## Folding

Reserve a complete dense replacement outside the current tree.
Limit logical slots to 8,388,608 and the suffix to 12,582,912 pairs.
Allow 196,608 physical pairs for a group or 34,816 for an ordinary
ticket including directory pairs. Fold when the next reservation
does not fit or at detach. With an empty log the worker can
also start at two thirds of the suffix allowance or with less than
two group reservations left. Wait 250 ms between idle checks and
defer to reads. Once started, finish before the next file edit.
Use flat CoW when the arena cannot
fund a new suffix. Writable restart needs no conversion.

Build leaves in slot order, then parents. Keep H, R and the pack
CRC. Flush and compare at most 16 MiB per slice, bounded also by
the file cache. The worker releases the request mutex during I/O
and services queued references between slices. Only the installer
can edit the file tree. A direct checkpoint may advance the
sequence without changing that tree. Certify the new root before
retiring any old page. A cut discards unfinished work. A lagging
floor still requires pack verification. Native scrub and repair
cover even superseded pairs. Detach still needs both ordinary banks.

The [trace and mixed loads](../shorafs-logged.md#sequential-slot-deltas)
use a 32 GiB file. The 1 TiB estimate assumes a 1,048,576-page
arena. Further fragmentation and short turns can exhaust the gain.
