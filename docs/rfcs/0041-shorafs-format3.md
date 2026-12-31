# RFC 0041 · shoraFS format 3 and metadata growth

Format 3 is experimental. It uses the same protected native index, volume
lease, data placement and durability barriers as [format 2](0026-shorafs-extents.md).
It adds per-inode attributes and a paged extent tree. Array format v8 and
its volume addressing limits remain unchanged.

## Operator contract

* `shorafs mkfs ID --format 3 MEMBERS...` selects the new format on an empty
  volume. Creation defaults to format 2. The optional `--metadata-pages P`
  and its default retain the sizing rules of RFC 0026.
* `shorafs check ID MEMBERS...` opens the assembly read-only, reports the
  format and verifies all reachable file data. Mount detects the current
  format. Format 1 remains read-only. Neither check nor mount upgrades it.
* `shorafs grow ID --metadata-pages P MEMBERS...` sets the total arena size
  of a format 2 or 3 volume, in 4 KiB pages. Equal sizes succeed without
  modification. Shrinking is rejected.
* `shorafs upgrade ID MEMBERS...` converts format 2 to format 3. Repeat the
  same command after interruption. A completed upgrade is a no-op on retry.
  Old binaries cannot open the new context. Keep an independent backup
  before migrating. There is no in-place downgrade.

Use `--linux` before the member list for physical members under the same
restrictions as mkfs. Unmount and release the array before changing its
geometry or format. Verify it again with check after the operation.
A writable, healthy assembly is required. If an interrupted native checkpoint
leaves replicas at different committed sequences, reconcile the native
metadata first. The filesystem never silently repairs array membership.

## Encoding and validation

All integers use little-endian encoding. The framed context keeps the
format 2 field order through the live count, changes the u32 version to
3 and appends 36 bytes of root attributes. Each record still occupies
two keys, has a zero-padded 60-byte payload and ends in the CRC32C of
that payload followed by its u32 slot number. All slot links use u32,
with UINT32_MAX as null. Numeric inode IDs keep their existing meaning.

The record for slot S occupies keys 2S and 2S+1. A radix leaf contains
64 entries, so even the final pair starts and ends in the same leaf.
Format 2 and 3 readers can resolve both halves under one index lock
with a single root-to-leaf lookup. Require both presence bits, then
verify the slot CRC and ownership as before. Neither a missing half
nor a torn record may be interpreted as a free slot during recovery.

| Tag (u8) | Payload following tag |
|---|---|
| 1 regular, 2 directory | u64 inode, u64 size, u64 parent, next inode slot, extent tree root, attribute slot, u8 name length, up to 22 inline name bytes |
| 3 name continuation | u64 inode, next continuation slot, up to 47 name bytes |
| 5 extent | u64 inode, u64 file offset, u64 visible length, u64 volume LBA, u64 zone generation, u32 data CRC32C, left slot, right slot, u8 height, first proof slot, u8 proof shift |
| 6 proof | owning extent slot, next proof slot, u8 count, up to 12 cumulative u32 CRC32C values |
| 7 attributes | u64 inode, first name continuation slot, 36 bytes of attributes |

Every non-root inode has one attribute slot even for short names. The
attribute tuple contains u32 UID, GID, mode and signed i64 atime, mtime,
ctime in Unix nanoseconds. See [inode attributes](../shorafs-attributes.md)
for the full creation, permission, timestamp and recovery rules. A new
root uses the formatter's effective UID and GID and mode 0700. Migration
uses the effective UID and GID of the upgrade command for every inode.
The C++ API accepts both IDs explicitly and defaults them to zero.
Directories including the root get mode 0700 and regular files get 0600.
All three timestamps start at zero. If interrupted, the activation that
commits determines ownership. Neither retries after activation nor
subsequent mounts change these IDs.

The tree is an AVL tree keyed by file offset. A leaf has height one.
Subtree heights differ by at most one. Reject depth over 46, stale or
duplicate slots, wrong owners, bad checksums, bad ordering or overlapping
ranges. Directories have null extent roots. A node covers up to 8 MiB
in a single logical zone. Starts are 4 KiB aligned and physical lengths
are rounded up to 4 KiB. Holes have no nodes. Tag 4 is reserved for format 2.

Each proof is the running CRC32C from the start of the extent to an
internal boundary where (file offset in pages + proof shift) is a
multiple of 16. The shift uses one former padding byte (0 to 15).
Older readers reject a nonzero shift. For stripe units divisible by
64 KiB, new runs use the zone-relative physical page minus the file
page, modulo 16. Other units use zero. This keeps consecutive writes
packed and needs at most 128 internal proofs in 11 slots per 8 MiB.
Proof slots carry these values in increasing order, filling every slot
before starting another. The initial state is zero and the final state
is the node's data checksum. Verify the affected intervals on a partial
read. An extent of at most 1 MiB may omit the entire chain so that old
extents can migrate without rewriting file data. A read then verifies
the full extent. A new run without an internal boundary omits the chain.
Splits inherit the shift and keep whole intervals at both cuts, see
[RFC 0051](0051-shorafs-proof-slices.md). GC
can recalculate the shift and proofs from verified bytes if the chain
length in slots stays the same and the edits fit the index transaction.
Otherwise the original shift and proofs remain valid at the new LBA.
The mapping and any changed proofs publish together.

## Publication and mount costs

The native deferred radix index stores the AVL nodes. A rotation edits
logical slots. The array journal or a CoW checkpoint publishes their
physical pages and the new context atomically. Name, link, attribute
and root updates share that transaction. The existing data-before-index
ordering applies, including the separate flush for a multi-piece append.
A sync drains pending writes before the native durability barrier. No
external cache participates in recovery.

After native checkpoint selection and journal replay, validate the context
and walk every reachable record. Verify ownership, namespace connectivity,
logical bounds, zone generation, write pointers and physical non-overlap.
Read-only and writable mounts validate metadata before serving requests
and check data on access. The checker verifies all file contents.
Unreachable records below the high-water mark are reusable.

An open file keeps its tree root. Lookup loads nodes on demand from the
bounded native page cache. [Physical overlap validation](../shorafs-tree.md#physical-overlap-on-large-volumes)
claims the first occupied 256 GiB window with at most 8 MiB of bitmap
scratch. Larger volumes also track an exclusive end per zone across
all inodes, at eight bytes per zone. A range starting before that end
requires an exact bitmap pass in each affected window that has not yet
been checked. This can still take one pass per window on fragmented
media. A single allocation bitmap costs one bit per slot below the
high-water mark, at most 48 MiB of bits at the arena limit. It doubles as
the duplicate-reference check. A normal mount retains inode and directory
maps proportional to the namespace. The [namespace benchmark](../shorafs-namespace.md)
measures this separately from extent count. The optional
[bounded read-only mode](../shorafs-bounded.md) trades extra scans for
up to 4,096 inode anchors, an 8,192-name validation window and paged
directory handles. Both modes check the physical windows and live data.
Format 2 migration also needs its legacy in-memory extent map and temporary
workspace. These limits preclude inferring full-drive readiness from the
larger maximum extent size alone.

## Unlinked files

A removed or replaced file that is still referenced keeps its inode, data
and attribute slot. The transaction that switches the name also sets its
parent to 0 and its name to its own inode number in hexadecimal. Inode 0
does not exist, so no lookup or listing can reach the record. The checkers
accept parent 0 only for a regular file with exactly that name. Inode
numbers are never reused. A second transaction frees the file after its
last reference. A crash in between leaves the record for the next writable
mount. GC moves its data like that of any other file.

## Metadata growth

The arena supplies 24 slots per page and 48 keys per page, with a maximum
of 16,777,216 pages. Current growth requires the final arena in the native
metadata area and contiguous zero bytes on every member. Another arena,
insufficient conventional space, nonzero extension bytes or insufficient
CoW reserve prevent growth. Growth is explicit and does not relocate other
indexes.

1. Drain the filesystem, take the exclusive array section, validate the
   range and checkpoint pending deltas at their original radix height.
2. For each additional radix level, allocate one parent in a free page
   of the original arena with the previous root at child zero. A null
   root needs no parents. Write and verify these pages on every member.
3. Publish the new page count, key limit, height and root in one native
   checkpoint. Until it commits, old readers ignore all new ancestors
   and the extension remains zero. After commit, new keys are available.

## Restartable conversion

For N non-root inodes and E extent records, reserve space for 2N + E
additional slots. If unavailable, grow the arena first. Migration preserves
inode IDs, names, directory relationships, holes, data checksums, LBAs
and zone generations. It retains long-name continuations in place.

1. Validate format 2, drain and sync. Keep the old graph live. Build
   balanced shadow trees in postorder from sorted mappings. Clone each
   inode with its new tree root and attribute slot.
2. Publish bounded batches of fully populated shadow slots. Each batch
   still carries a format 2 context naming the original inode head and
   live count, with an updated high-water mark. No editor can borrow
   these slots while the exclusive converter runs. Flush the batches.
3. Activate the entire graph in one context-only edit. Publish version 3,
   root attributes, new inode head and live count. Retire old inode and
   mapping slots only in this edit. Flush before returning success.

Recovery before activation sees format 2 and can immediately reuse every
orphan shadow slot. Repeating the command rebuilds the shadow graph from
the recovered source. Recovery after activation sees the complete format 3
graph. There is no intermediate reader mode or host-side conversion log.

[Regression and power-cut tests](../../tests/fs/format3_test.cpp) cover
growth across a radix boundary, insufficient workspace, a neighboring
arena, sparse files, long names, legacy proof derivation and interruption
during both growth and migration. The fault model is software injection.
