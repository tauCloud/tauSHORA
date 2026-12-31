# RFC 0051 · Retaining checksum intervals on overwrite

**Status** · Implemented for ordinary and logged Format 3. Online
compaction of fragmented files is not.

## Mapping and proof

[RFC 0041](0041-shorafs-format3.md) stores running CRC32C states. At
an interior cut neither the old final CRC nor the CRC of the replacement
gives the state at the cut. Reading the old interval to derive that
state makes isolated full-page replacements seek once per page.

Keep the mapping's logical offset, visible length and first mapped LBA.
In tag 5 replace the little-endian u64 length with u32 length, u8 leading
and u8 trailing page counts and two zero bytes. The slot CRC covers
all three fields. Zero counts describe a whole run. Keep the 4 KiB
rounded mapping length for ownership, allocation, AVL counts and seeks.
Expand it by the two counts **only for verification**. Check the expanded
range against the same zone, generation, capacity and write pointer.
Reject logical underflow, coverage over 8 MiB and complete unmapped
intervals on either edge.

Keep the old shift. Take all intervals intersecting the retained pages
including both edge intervals in full. Subtract the contribution of
the first prefix state from subsequent states by advancing its XOR
through each interval. The new chain starts at zero and ends with the
CRC of the expanded range. The chain belongs to the new node. Repeated
cuts use the same rule. Without a chain (short or migrated run up to
1 MiB), retain the entire CRC and range. One page left out of 256 can
need a count of 255. Never extend a slice as if its CRC covered just
the mapping. A complete validated split-cache hit can still give an
exact cut.

A point read or unlocked hint covers the selected interval. Verify
before copying only the intersection with the visible range. A shrink
can hide bytes inside the final physical page. Growth cannot expose
them. Punch removes complete pages and rewrites partial edges that
need old bytes. Range copy reads and writes private bytes. There is no
reflink. [Snapshots](0048-shorafs-snapshots.md) are a model only.
[Format 4](0049-shorafs-version-history.md) retains its exact private
live and undo CRCs, including its read on a split. Reject slice counts
there.

## Collection and integrity

Only mapped pages are live. Proofs can overlap, ownership cannot.
Superseded pages still occupy append space. Every dependency has a
nonempty mapping in the same zone, so even one surviving page prevents
reset. Evacuation needs space for just the mapped pages. Verify the
source, copy only those pages and recalculate fresh proofs. The same
phase needs the same internal cuts since no complete edge interval was
dropped from the mapping. Reuse those slots. Count the exact number of
proof slots of each slice in the 256-pair pack budget. With no mappings
left the independent reference audit and durable release permit reset.
The ordinary reserve and logged empty-zone floor still apply. Low live
occupancy makes a victim cheap in destination bytes even if verification
reads the zone. Scattered live pages can still make collection slow or
exhaust space.

The native layer checks complete sealed shards independently. Damage
in a superseded page on the same shard already required reconstruction.
A mirror can supply a verified copy and read repair or repairing scrub
can move the band. Without a good source the retained read fails
(EIO on the mount). A proof crossing shards can newly depend on damage
in another shard. Check and fsck verify expanded data but count mapped
bytes. Fsck can regenerate internal states only from a valid whole CRC.
Ordered verification may share reads across overlapping proofs. Scrub
continues to check all native copies, including unreferenced bytes.

## Cost and publication

On 64 KiB aligned shards a cold point still needs one data member read.
A crossing or migrated whole-run proof can require more. Sequential
reads face the same scattered mappings. Separate slices can verify
the same interval repeatedly, up to 16 page reads' worth per retained
page (256 with migration). The native cache can save disk reads but
not CRC work. For online compaction a future idle worker can pick
dense fragmented windows, read and verify in logical order, recheck
the inode version and any dirty overlay under the writer lock, then
replace unchanged data through a funded normal write. Skip holes,
busy files and low reserves. Bound each turn and yield to requests.

At 4 KiB granularity a 32 GiB file can reach 8,388,608 singleton
extents. Each costs one slot. A longer run adds one per 12 internal
cuts, at most 11. A radix leaf holds 32 slots, the arena budgets 24
per 4 KiB page. The singleton case needs at least 349,526 arena pages
plus space for other records and outstanding reservations. Each install
writes changed leaves and their distinct ancestors on each member.
For P modified slots the upper bound per level is the smaller of P
and the number of pages at that level. The 65,536-key limit allows
32,768 pairs. Retain the [edit and copy bounds](0047-durable-write-back-log.md#edit-bounds)
and check actual paths before a speculative pack.

No new persistence site. Append before publishing the mapping and its
private proofs. Verify the new pack and checkpoint before releasing
the log prefix as before. Until publication the old graph still pins
the source. Replay uses the same complete pages, direct dependencies
and anchors. A full-page edit can now defer discovery of old damage
until read, audit or collection.
