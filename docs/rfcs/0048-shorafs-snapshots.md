# RFC 0048 — Read-only snapshots and file clones for shoraFS

Proposal for an opt-in successor to [Format 3](0041-shorafs-format3.md).
Only the [ownership model](../../tests/fs/snapshot_model.hpp) runs today.
This RFC allocates no format number, feature bit or ioctl. Sizes below are
layout calculations. There are no performance measurements.

## Decision

Share immutable namespace and extent trees. Count direct links to each
node. Move physical placement out of the file tree into a shared extent
object. Keep that object, its checksums, all trees and the deletion queue
in the same leased `fs/<volume>` index. A snapshot adds one namespace root
reference. A whole-file clone adds one mapping root reference and edits
the destination inode path. Neither walks the file data.

The filesystem knows **which bytes must survive**. The array knows the
write pointers, generations, checksums, stripe tails and actual band
owners. One native commit can publish an append and the location that
every reader follows. A separate snapshot of the native radix root
would freeze old locations, complicate index page reuse and keep old
zones pinned after relocation. A snapshot here retains logical contents.
Every view follows the **current** placement of each retained object.

Today [format.cpp](../../src/fs/format.cpp) follows a descending inode
list and claims each slot once. [tree.cpp](../../src/fs/tree.cpp) binds
an AVL node to an inode, changes logical slots during rotations, binds
proofs to that node and rejects physical overlap across files. Native
page CoW alone does not preserve a previous image of those slots. The
directory handle views and `shora_fs::snapshot` in the cache path are
volatile. Neither gives a recoverable filesystem root.

## Visible operations

* Create a snapshot of the one writable volume under its maintenance
  guard and lease. Finish prepared reads, stop mutations and GC and
  call `sync()` to drain the append window and T1. A drain failure aborts
  creation. Capture the named tree, root attributes and transaction.
  Publish a new monotone snapshot ID, catalogue links and root increment
  together. Flush the array before returning the ID. This is one
  filesystem cut, including earlier successful namespace changes. An
  application needing a multi-call invariant must quiesce its writers.
* List and open by ID through the same owner. Use a read-only view
  handle with its own root, lookup, stat, directory cookies and reads.
  No recursive catalogue, atime writes or mutation through the view
  (`EROFS`). Keep the control namespace out of user directories.
  Bind FUSE node IDs, handles, read windows and clean cache identities
  to the view as well as inode and content version. Revalidate prepared
  reads across publication or discard them. An old inode number alone
  cannot distinguish two versions. Keep the volume lease exclusive.
* Require administrative authority for create and delete. Check access
  within each view. Refuse deletion with `EBUSY` while a view is open,
  including outstanding lookup, read and send references. Serialize
  opening with removal. After a crash there are no surviving handles.
  Deletion makes the ID unreachable durably before success. Space can
  return later. A missing ID on retry means there is nothing to delete.
  List after an uncertain create. Never reuse a published ID.
* For a FICLONE-style operation use readable source and writable
  destination regular files in the same filesystem (`EXDEV` across
  volumes). Allow an immutable source. Replace the entire destination
  contents and EOF, including the empty-file case. Retain its inode,
  name, owner and permissions subject to the usual write rules. Stamp
  mtime and ctime and clear set-ID bits as in
  [attributes.cpp](../../src/fs/attributes.cpp). Reject whole-file
  self-clone. Existing destination handles see the replacement.
* For FICLONERANGE-style cloning resolve zero length through source EOF.
  Check signed file limits, sums, source bounds and non-overlap in the
  same live inode before editing. Reject invalid ranges with `EINVAL`.
  An empty resolved range does nothing. Require 4 KiB aligned starts
  and length, allowing a short final page at source EOF if the range
  reaches or passes destination EOF. Reject other unaligned cases
  initially. Replace exactly the interval, including punching out
  destination bytes opposite source holes. Preserve both outside ranges,
  extend with a sparse gap if needed and never shrink on range clone.
* Take both file images under the guard after draining pending writes.
  Split the destination tree at the endpoints. Use ordered AVL split
  and join to detach the middle without enumerating it. Insert the
  source slices with translated logical keys from the **pre-edit** view.
  Rebuild a balanced middle for K mappings in O(K) space and work plus
  the boundary paths. A wide range must fit one publication or fail
  before changing the destination. Use the root shortcut for whole
  files. Publish the path, attributes, counts and retirement work
  together. Retire destination cache entries and pins, invalidate FUSE
  windows and update the content version. Use ordinary write durability,
  including sync flags and later file or directory fsync.

These are proposed library semantics. The present low-level FUSE
[frontend](../../apps/shorafs/main.cpp) only handles private controls
in its ioctl callback. A caller's source fd is meaningless in the
daemon's fd table. Start with an explicit clone request using two
validated open handles under the same owner and caller credentials.
Verify kernel dispatch, fd lifetime, partial EOF and longer-destination
semantics separately before advertising Linux ioctl compatibility.
Never report a byte copy as successful mandatory sharing.

### Unlinked files

Keep the [parent-zero convention](0041-shorafs-format3.md#unlinked-files)
and an independent, single-owner orphan list in the context. On unlink
or rename over an open target, switch the named root and add a private
orphan inode and attributes in the same edit. Count its mapping edge
in addition to the old inode's edge until the old inode retires.
Its hexadecimal name fits inline. Open handles continue to
read and write that inode. A snapshot taken earlier still has its old
name and bytes. Later snapshots omit the orphan list entirely. On last
close and forget, unlink the orphan record and drop its mapping edge
atomically. Repeat for surviving orphans on writable recovery. A
read-only assembly hides them but retains their allocations. Never
recycle inode numbers or follow a new occupant of the old name.

## Ownership and record budget

Use the existing little-endian slot envelope, paired keys and CRC32C
over the padded 60-byte body and slot number. Keep u32 slot links and
the null sentinel. Use one new framed context with the volume identity,
transaction, next inode, root attributes, allocation high water and
live slot count, plus the named and orphan roots, catalogue head, next
snapshot and object IDs, and retirement FIFO head and tail. Fail before
counter wrap. The catalogue is outside the snapshot graph.

A proposed packing follows. Each counted record starts with a one-byte
type, u32 incoming count and u32 queue link (9 bytes). A null queue link
is mandatory on a referenced record. Validate padding and type for
every reachable slot.

| Record | Fields after the common header, unless stated otherwise | Bytes used out of 60 |
|---|---|---:|
| Regular or directory, AVL keyed by inode | u32 left, right, u8 height, u64 inode, size, parent, u32 mapping root, details, u8 name length, first 9 name bytes | 60 |
| Private details, no common header | tag, u32 inode slot, continuation link, 36 attribute bytes, next 13 name bytes | 58 |
| Mapping, AVL keyed by file offset | u32 left, right, u8 height, u64 offset, u32 visible length, object slot, u64 object ID, u32 offset into object | 46 |
| Object | u64 ID, volume LBA, zone generation, u32 physical length, whole CRC32C, proof head | 45 |
| Private proof, no common header | tag, u32 object slot, next, u8 count, up to 12 u32 CRCs | 58 |
| Catalogue, two private slots | tag, u64 ID, cut transaction, u32 named root, previous, next, detail slot. Second slot holds tag, u32 owner slot and root attributes | 33 and 41 |

Keep the 22-byte inline name total and up to five 47-byte continuation
slots. Private records have one owner and retire with it. A catalogue
entry owns one counted root link. A RAM map from ID to entry makes
removal independent of list length. Rebuild it from the checked list.
All records, including private ones and the FIFO, consume live slots.

* The head, catalogue and orphan links and each distinct parent's
  non-null child fields contribute **one per edge**. A referenced parent
  owns its outgoing links exactly once regardless of its incoming count.
  Queue links contribute no references. The same object can occur in
  several mappings, including disjoint pieces of one file. Its count
  does not tell whether one of those mappings has many readers.
* Always copy changed paths, including rotations, names and attributes.
  Never infer exclusive access from a leaf count of one. Build the final
  graph privately, discard unpublished intermediate nodes and sum deltas
  per slot. Count children of each new node and drop displaced root links.
  A retired parent still owns its children until processed. Check underflow,
  overflow and type before publishing. No resurrection of queued slots.
  Reuse a retired slot only in a subsequent edit. Check the monotone
  object ID on every mapping lookup. Discard all slot hints on a
  transaction change unless re-resolved.
* Only counts, queue links and verified object placement may change
  underneath an immutable root. Mapping nodes no longer contain an inode
  owner or LBA. Require page-aligned file and object offsets, a nonzero
  visible length and checked ends within EOF and object bounds. Check
  key order and non-overlap in each tree. Retain the height limit of 46
  for both trees. A directory has no mapping root.
* An object contains immutable, page-rounded bytes up to 8 MiB within
  one zone. Store cumulative CRC32C at interior 64 KiB boundaries
  **relative to the object**. Read and verify complete covering intervals
  even for a shifted clone. A proofless object up to 1 MiB requires
  whole-object verification. Preserve visible lengths on slicing and
  shrink. Growth never uncovers hidden bytes. Partial writes merge only
  verified visible bytes with zeros for holes and padding, then append
  a new object. Never extend a published object in place.

### Alternatives at the actual index density

[paged_index](../../include/tau/shora/meta/paged_index.hpp) has 4 KiB
pages and 32-byte values. A 64-key leaf holds 32 pairs. The filesystem
[allocates](../../include/tau/shora/fs/shora_fs.hpp) **24 slots per
arena page** (48 keys) to leave radix and CoW space. Thus S slots need
at least ceil(S / 24) configured pages per member, subject also to the
32-page minimum and publication reserve. The 2^24-page maximum gives
402,653,184 slots. A logical slot costs 64 value bytes and about
171 arena bytes at this limit of 24 per page.

Compare two schemes with the same indirect objects and two-slot
catalogue entries. Let U be distinct objects, P their total proof slots,
N non-root inodes, C continuation slots, M mappings in one view and
S unchanged snapshots. Ignore queued work and orphans here.

| Scheme | Slots including the head | Snapshot and whole-file clone |
|---|---|---|
| A. Private inode lists and mapping trees, counts on objects only | U + P + (S + 1) × (2N + C + M) + 2S | Copy all metadata for a snapshot and increment M object counts. Clone K file mappings with K new nodes and up to K count updates. Large copies need a persistent builder or a write freeze. |
| B. Counted trees and objects (chosen) | U + P + 2N + C + M + 2S | Two new slots and one root increment per nonempty snapshot. Whole clone replaces the destination namespace path and links the source mapping root once. |

For one short-named 1 TiB file in 131,072 aligned 8 MiB runs, each
run has 127 interior cuts, hence 11 proof slots. Format 3 spends
12 slots per run, B spends 13. With no snapshots the totals including
the inode are 1,572,866 and 1,703,938 slots. With 16 unchanged snapshots
A needs 3,801,154 slots (158,382 pages) and B needs 1,703,970 (70,999
pages). The [default](../../src/fs/format.cpp) for 1 TiB of usable
volume capacity is 131,072 pages. This compares metadata only. A full
1 TiB file would leave no evacuation space on that volume.

For 1 GiB in isolated 4 KiB mappings there are no proofs. A single
unshared file rises from 262,146 to 524,290 slots (10,923 to 21,846
pages). B also copies up to seven slots per inode on a changed path
and one slot per changed mapping node, plus count edits. A simple
whole clone into an existing short-named destination with only short
names on the path allocates 2h slots for h visited inodes. Large
divergent views can approach private-copy cost. Counts and the queue
link take eight bytes per counted record within the sizes above.

A birth epoch and a death list can identify the snapshots intersecting
a single lifetime. A u64 birth, u64 death and u32 object slot cost
20 bytes per interval, two per slot with a tag and next link. A clone
may outlive the original or bring an old object back from a snapshot.
A single lifetime then over-retains space or loses a reader. Tracking
branches, live clone counts and list transfers on out-of-order deletion
would still require a location shared by all readers. Prefer B's local
edge rule. Keeping LBAs in each mapping instead would require finding
and changing every distinct owner in one GC publication. Even a complete
reverse list cannot fit 32,769 such slot edits in one deferred batch.

## Commit and bounded deletion

Serialize all changes with the mount guard. Use the single native
`index_apply` for metadata alone or an indexed `write_volume` for an
append with its edit. For multiple independent pieces retain the
[existing barrier](../../src/fs/format.cpp) after all appends and
before the one index edit. This covers partial native stripes as well
as sealed stripes. Keep all new links, counts, allocator changes, queue
state, context and transaction number together. Install RAM changes
only after publication. A returned ordinary write can still be volatile.
[HDD FLUSH and FUA](../durability.md) keep their present meaning.

1. Splice the snapshot out of the catalogue and decrement its root
   in one edit. A null root needs no decrement. Free the two catalogue
   slots. If the count becomes zero, append the node itself to the
   FIFO in that edit. Flush before acknowledging deletion. Use the
   same enqueue rule for overwrite, truncate and orphan cleanup.
   Never traverse an entire dropped subtree in this edit.
2. In one worker turn pop one zero-count node. Validate its type,
   private records and outgoing links. Drop at most three counted
   edges (left, right and mapping or object). Append each newly
   zero-count child, updating the previous tail or empty queue.
   Free the popped node and its private slots. For an object this
   includes at most 11 proofs and removes its full physical charge.
   Until that edit publishes, even a queued object with count zero
   remains allocated and movable.
3. Publish the head advance, tail, child counts, links and revised live
   slot total in the same edit. As today, leave valid stale pairs below
   high water. No new slot or payload append is needed. The largest
   node plus private chain occupies 12 slots. Only the old surviving
   tail and up to three children need rewritten pairs for a pop. Yield
   after the edit. Use FIFO order to avoid starving old work. Give it
   turns under sustained writes and drain synchronously under pressure.

The FIFO is the persistent cursor. Native recovery selects either side
of each edit. Before unlink the old snapshot exists. Afterwards the
remaining queue and its outgoing edges are authoritative. Never replay
a decrement from RAM. In the absence of new work each pop reduces the
allocated node count by one. A shared subtree stops the descent until
its last edge disappears. Completion of the queue still need not free an
entire zone. Report the pending node count separately from free bytes.

## Relocation and reset

Replace the per-inode location walk in [gc.cpp](../../src/fs/gc.cpp)
with an enumeration of allocated objects. Use a checked traversal from
all roots and the queue, marking each slot once for discovery. A volatile
per-zone list of object slots can accelerate selection. Scanning stale
slot tags after a crash cannot rebuild it. Include snapshot-only objects,
orphans, queued nodes and all still-owned descendants.

1. Re-read the zone reports. Choose a different tail fitting the live
   physical bytes. Charge a writable source's entire remaining tail if
   it can still grow. Keep the [slice](0036-shorafs-gc-slices.md)
   and [placement](0039-shorafs-admission.md) checks. Bound a turn by
   the pack and changed-key budgets, allowing a single whole object up
   to 8 MiB with the multi-piece barrier when necessary.
2. Deduplicate by object ID. Recheck each slot, ID, location, source
   generation, capacity, alignment and write pointer. Read through the
   native verifier, bypass the file cache and verify the full padded
   CRC and proofs. Append once per object and change only its LBA
   and generation in the index. Every mapping, including a shifted
   slice in an old snapshot, now resolves to the new copy. Move the
   zone charge once. Leave versions, attributes, IDs and proofs alone.
3. At unlock discard addresses, reservations and iterators. Re-resolve
   hints against the next transaction. A crash can leave unreachable
   destination bytes or a mixture of old and new **objects** across
   packs. It cannot split one object's owners across two locations.
4. Before **any** reset, also for a wholly dead victim, independently
   trace all roots and the FIFO, check counts and recompute unique
   physical claims. Require equality with cached live sectors and zero
   claims in every victim. Drain outstanding physical reads. A sliced
   audit must restart on any transaction, geometry or generation change.
   Hold the guard through the final check and native release. A count
   of zero, missing hint or completed copy alone grants no permission.
5. Call [`reset_volume_zones`](../../src/array/stripe_io.cpp) under the
   lease. Its commit can include the last location changes and logical
   generation advances. Member data precedes the durable journal group
   or certified checkpoint. Old bands remain protected until that
   commit (B1). [Deferred erasure](0029-shorafs-deferred-reset.md)
   keeps physical claims through member completion. Before commit the
   previous generation must still be recoverable. After commit recovery
   follows only the new generation, even if erasure has yet to run.

Stop on verification, publication, barrier or reset failure. Fence an
uncertain writer and reassemble. A missing reply does not prove absence.
Never fall back to an older graph after release.

## Space and admission

Use logical RAID volume bytes before parity or replication. Show file
size and mapped page bytes per view (including repeated mappings).
For physical capacity let W be the sum of written prefixes from native
write pointers and L the sum of **distinct** allocated object lengths.
Include padding, holes within a retained object's allocation, queued
work and hidden files. Sparse gaps have no object. W − L is garbage,
including abandoned appends. A 4 KiB slice can retain all 8 MiB, a
factor of 2,048. Relocating the object preserves that cost. Report
snapshot-only bytes by comparing unique object sets in a stable walk.
Per-snapshot totals are non-additive. Do not infer exclusivity from
object counts.

A snapshot or clone reserves its metadata only. It grants no future
overwrite or deletion credit against shared payloads. Check these
resources under the guard before accepting an edit.

* Fund the entire new padded payload from usable `capacity - (wp - start)`
  in sectors converted to bytes. Keep the old version charged. Account
  for stranded tails, open and active limits, tail slots, native checksum
  capacity and remap spares. Require at least four zones initially.
  Protect the existing dynamic evacuation reserve, at least one whole
  destination. Disable reserve loans initially. During evacuation keep
  its destination for the victim and reconstruct the remaining fit
  after each turn. Do not spend garbage or pending resets as free space.
* Construct the final private edit against actual free slots. Charge
  both paths, rotations, private details and names, new objects and
  proofs, split mappings, orphan or catalogue entries and old count
  edits. For example a one-page interior overwrite can require two
  retained slices, one new mapping and one new object before path
  copies. The retained slices use their existing object's proofs.
  No borrowing from the retirement queue. Initially disable volatile
  append and T1 admission for shared volumes until their
  [credits](../../src/fs/staging.cpp) cover these paths and the
  contiguous payload plan.
* Check 2 keys per changed pair against 65,536 deferred changes, the
  32 KiB context cap, actual dirty-page limits, journal or checkpoint
  budget and CoW reserve. Use `index_batch_fits` on the final set. It
  tests a clean overlay and holds no reservation. Serialize admission,
  checkpoint competing dirty state and revalidate before issuing data.
  Keep a funded metadata-only path for catalogue unlink and one pop
  even at full logical allocation. Both fit four changed pairs (two
  catalogue neighbours, root and FIFO tail for unlink). For radix depth
  D including the leaf, allow 4D dirty pages and 4D + D free CoW pages
  after dense high-water coverage. Each pair shares a leaf. Require
  that margin at activation and after every edit and geometry change,
  including any reduction in [overlay share](../../src/array/stripe_index.cpp).

After bounded reaping, checkpoint or collection attempts, return
`ENOSPC` if no legal plan fits. A clean refusal preserves all requested
logical contents. Earlier drains and GC can have committed. No partial
clone and no accepted operation waiting for future space to sync on
healthy unchanged media. A full arena still permits deleting a view
and processing its queue. Report metadata slots and CoW headroom
separately. Use capacity minus L for potential free space and restrict
`statfs` available bytes to feasible append space after reserves and
credits, zero if even the minimum edit cannot fit. Fragmentation and
fully pinned data can prevent further writes indefinitely.

## Recovery and administration

### Mount and fsck

Select the certified native checkpoint and replay complete journal
transactions first. Refuse journal loss, unsupported required features
and inconsistent identities. Retain [RFC 0044](0044-shorafs-fsck.md)'s
exclusive lease, dense paired prefix, position-bound CRCs, read-only
planning and refusal to relink stale records. The authority is now
the context, every catalogue entry, the orphan list and the complete
retirement frontier.

1. Validate each namespace separately, including root attributes, inode
   bounds, unique names, connected parents and directory types. Reject
   cycles, duplicate catalogue IDs, broken links and counter reuse.
   Check each AVL and logical slice in its own key bounds. A second
   root can impose a different EOF on the same subtree.
2. Independently accumulate incoming edges. Visit outgoing fields of
   each distinct node once. Check private slot exclusivity, proof
   chains, object ID uniqueness, types, queue head and tail, and
   absence of cycles even among detached subtrees. Each queued node
   occurs once, has zero incoming ownership links and still owns all
   its children. Check detached subtrees locally since they may retain
   only part of a namespace. Compare all counts, unique allocated slots
   including the queue, and live bytes with authoritative records or
   mounted counters. Rebuild the free bitmap only after agreement.
3. Claim the complete padded range once per object using the existing
   physical overlap windows. Distinct objects may never overlap, even
   with equal checksums. Validate generations, WP and capacity. Check,
   fsck and read-only mount verify all retained objects, including
   queued ones. Writable mount verifies metadata first and payloads on
   access. A stale catalogue or queue can cause premature reuse. Block
   writes and reset on any discrepancy.

A flat u32 tally costs 1,536 MiB at the slot limit, besides the 48 MiB
allocation bitmap. For a bounded checker count incoming edges in windows
of slots by repeated walks, using independent visitation bits to avoid
recounting shared parents. Budget per-view validation and extra scans
explicitly. Refuse the old bounded reader and ordered verifier until
adapted. Never treat a partially checked view as safe.

Keep repair conservative. Only repair independently derived fields
such as heights and intermediate proofs after validating all owners
and the complete object CRC. A count, missing root, lost queue link or
ambiguous physical claim can indicate a lost history. Report and refuse
such repairs initially. Require restored redundancy, both indexes
writable, no jobs, one fitting atomic repair, flush and strict recheck.
[Native media repair](0043-native-repair.md) remains separate.

### Growth and replacement

[Growth](0046-shorafs-growth.md) keeps zone ordinals and slot IDs.
Hold the owner guard, pause deletion and GC, drain and sync. Recheck
both radix budgets and the metadata suffix before the native checkpoint.
Extend live counters and invalidate hints and incomplete audits.
No view can refer to new allocations by virtue of the larger geometry.
A recovered prefix is either the old or the complete expanded geometry.

Use [mounted job](0045-shorafs-jobs.md) admission. Drain writes and
resets before replacement. Freeze all edits including catalogue changes,
reaping and relocation during enrollment. Revalidate the complete
context, feature set and writable status of the filesystem **and**
checksum indexes before resuming. Native rebuild still protects the
whole array, including retained bands and metadata replicas. A physical
remap below a volume LBA needs no graph edit. Let native generation
and prefix revalidation handle concurrent relocation after enrollment.
Degraded recovery is read-only. Do no cleanup on that path.

### Planned Optane redo log

[RFC 0047](0047-durable-write-back-log.md) is a proposal. Only its media
library exists. Today's T1 is volatile, the clean
tier is disposable and a successful sync still requires HDD persistence.
Reserve the plan's proposed context version 4 for its own use. Initially
refuse binding a shared volume and require verified drain and detach
before conversion. Never interpret a bound HDD base by itself.

For eventual coexistence use a combined incompatible context and both
native fences. Keep the plan's HDD prefix H, required log head R,
committed head D and visible head V with H ≤ R ≤ D ≤ V. Recover the
base and replay (H, D] before exposing anything. A log sync alone
cannot create a self-contained snapshot. A newer CARRY can hide a
missing or obsolete base page even after its original LSN passed H.

Start with a quiescent boundary for **both** snapshot and clone.
Stop admission, reject dirty pins requiring retention, commit V, drain
without CARRY to H = R = D = V and flush. Publish the graph change
at that base under the same sequencer, preserving the binding and
prefix anchors, flush, then admit later log entries. This requires an
explicit extension to 0047's all-mutations-through-the-log rule.
Until specified and cut-tested keep the modes exclusive. Never store
a ring address in a mapping. A future asynchronous clone must retain
its exact source version through replay and ring reuse. Re-resolving a
pathname or the latest page loses overwritten sources.

GC and reaping must account for every HDD base object hidden by the
overlay, plus all snapshot and queued objects. Preserve H and R across
placement edits. Recompute log, metadata path and evacuation credits
for the shared graph before admitting log writes. Refuse a missing
required log, including during check. Retain detach before jobs,
growth or modifying fsck. Detach must keep the sharing fence and roots.

## Compatibility and conversion

Require explicit offline conversion of a healthy, idle, unbound
Format 3 volume on native v9. Use the existing upgrade to reach Format 3
first. For v8 use a separate [v9 migration](0042-native-map-pages.md)
where supported, or copy to new media. Keep an independent backup.
Ordinary mounts never convert and there is no in-place downgrade.

Use a distinct required context version (candidate 5), exact length,
required features and a matching volume ID in a required native feature
record. [The filesystem decoder](../../src/fs/format.cpp) rejects an
unknown version. [The native decoder](../../src/array/stripe_format.cpp)
rejects unknown feature bits even before a filesystem lease exists.
This also prevents older raw writers and reset tools from bypassing the
filesystem. It excludes old assembly of other volumes on the array.
New native code must enforce ownership of the marked volume even when
unmounted. Refuse a missing counterpart or unknown required bit, with
no retry against an older root.

1. Verify media, run a strict check, clean up orphans, sync and exclude
   all writers. Preflight space for the old graph **plus** a complete
   shadow graph, radix reserve and native checkpoint. For E old mappings
   allow 2N + C + 2E + P new slots with P computed at object-relative
   boundaries. Grow first or refuse. No payload rewrite is needed.
2. Follow [the shadow upgrade](../../src/fs/upgrade.cpp). Build balanced
   trees, objects with fresh IDs, counts and private proofs in bounded
   postorder batches. Preserve inode IDs, next inode, attributes, holes,
   lengths, physical bytes, LBAs, generations and whole CRCs. Derive
   shifted proofs only from whole verified objects. Keep each dense
   prefix valid under the old context, updating high water but retaining
   the old live count and roots. Flush and independently validate the
   shadow graph.
3. In one exclusive certified native checkpoint activate the required
   feature and context together with the new roots, counters and empty
   catalogue and queue. Suppress intermediate captures and journal
   publication of either half. This needs a new native activation path.
   Cover and verify both certificate banks before serving mutations or
   recycling old slots. Before activation discard unreachable shadows
   and rebuild on retry. Afterwards resume verification of the new
   fence, never restart from the old inode list. Test old mount, check,
   repair and raw tools at each cut.

## Related work

### End-to-end verification and self-healing

**Keep both checksum layers. Add verified repair as a separate job.**
Format 3 already checks padded extent CRC32C and cumulative proofs.
The native reader checks shard CRCs and can reconstruct within the
layout's redundancy. Ordinary reads do not rewrite damaged shards.
[Offline verification](../shorafs-verify.md) can compare a selected
file's SHA-256 tree against an independent value. That digest is not
stored on every extent. [Native audit and repair](0043-native-repair.md)
already verifies replicas, reconstructs and relocates damaged bands.

On a mismatch bypass caches, identify the current object and generation
and ask RAID for independently verified reconstruction. Require both
the native checks and the authoritative object CRC. Recheck identity
under the guard before a repair. Prefer native spare-band remap for
shard damage. If repacking verified bytes at filesystem level, use the
ordinary object relocation commit. All views benefit at once. Never
rewrite a checksum to fit suspect bytes. If no unique consistent copy
exists, return an error. Multiple snapshot links give no extra redundancy.
Consider a stronger stored digest later with its own feature and slot
budget. CRCs do not authenticate history.

### Scrub driven by live extents

**Add a fast filesystem pass and retain periodic full native scrub.**
[verify_file](../../src/fs/verify.cpp) already orders live Format 3
intervals by band and LBA and checks them across the volume. Native
[scrub](../durability.md#what-normal-reads-check-and-what-scrub-checks)
also checks metadata copies, journal, indexes, tails, all sealed shards
and parity. It reports errors and does no repair.

Enumerate each retained object once, including snapshot-only and pending
data. Group by current band and stripe, read through the uncached
verifier and include the whole stripe where parity is checked. Check
replicated partial tails separately. A mixed stripe may require reading
dead bytes. Revalidate the root transaction, generation and placement
between slices or restart. Report objects and stripes actually checked.
This pass can skip obsolete stripes but cannot certify the rest of the
array, other volumes or all metadata replicas.

### Incremental send and receive

**Defer until immutable views and their identities are stable.** There
is no shoraFS replication stream. Native migration copies an array and
the offline verifier emits digests. Neither describes a namespace delta.
Pin base and target snapshots. Compare logical trees by inode and offset,
skipping identical shared subtrees within one graph. Send a versioned
stream with filesystem lineage, base and target identities, root
attributes, ordered namespace and attribute changes, removals, sizes,
holes, verified data and optional references to earlier stream data.
A GC move must generate no delta. Exclude local slots, LBAs, padding,
hidden bytes, orphans and queue state.

Require a matching immutable base and stream checksums. Build a private
receive root with local IDs and placement, charging normal credits.
Persist its progress and ownership together. Validate the final logical
digest, then publish the new catalogue entry atomically. An incomplete
receive can resume at a checked frame or drop its private root through
the same FIFO. Never expose a partial target or overwrite the base.

### Compression

**Defer.** The current filesystem stores page-rounded bytes. Proofs
and partial reads assume that logical offsets translate directly to
physical byte positions. Packing writes and sparse holes require no
codec. A later object type could encode independent bounded chunks
before RAID placement, with a codec ID, logical and stored lengths,
checksums over stored and decoded bytes and an uncompressed fallback.
Charge worst-case rounded size before admission and actual padded size
after publication. Verify before copying encoded bytes in GC. Keep
sharing and range offsets in decoded coordinates. Measure partial-read
and small-overwrite amplification, CPU cost, extra slots and space
saved after page and stripe rounding before choosing a chunk size.

## Executable model and limits

Run `shora_tests "shoraFS snapshot model"`. The
[model](../../tests/fs/snapshot_model.hpp) uses three files, up to
eight pages each, and four 32-page zones. One byte represents a page.
A root points to file vectors, whose individual edges address slices
of shared, checksummed, multi-page objects. Short vectors replace AVL
paths. Each of 96 model slots represents a node or a snapshot entry.
The durable image contains the graph, queue, zones and live totals.
The private edit copies the graph to model one atomic index publication.

The [tests](../../tests/fs/snapshot_model_test.cpp) compare all views
against eager byte copies. They recover before publication, after every
possible append prefix and after publication, including single-node
deletion steps and individual GC moves. Logical reset has two outcomes,
before and after release. Some traces continue from an interrupted
image, so unreferenced appends consume model capacity. The audit
independently traces edges and checks counts, queue membership, object
IDs, distinct physical claims, bounds, CRCs, generations and per-zone
totals. Four fixed seeds each drive 1,000 choices among overwrites,
whole and shifted clones, snapshots, deletions, moves and reset.
Retirement steps interleave with these operations.

This tests the ownership algorithm under atomic publication. It does
not test an encoder, AVL rotations, arbitrary byte tails, namespace or
handle lifetimes, actual admission budgets, journal replay, physical
resets, member failures, FUSE or log persistence. Before enabling a
writer, extend the [GC](../../tests/fs/gc_test.cpp) and
[fsck](../../tests/fs/fsck_test.cpp) fault matrices. Cut every member
write and barrier, including recovery and retry. Cross torn and dropped
writes with volatile-cache policies and permitted missing members.
Compare all roots, acknowledged cuts, orphan cleanup, accounting and
zone reuse with an independent history. Hardware power loss requires
separate testing.

## Implementation stages

Each stage can merge behind a disabled feature. Keep ordinary Format 3
creation and mount unchanged throughout.

| Stage | Deliverable and independent exit test |
|---|---|
| 1 | Test-only model and byte oracle. Exercise sharing, partial appends, deletion, GC, reuse and refusal at capacity. |
| 2 | Standalone codecs, graph walk and read-only checker over fixtures. Reject cycles, duplicate private records, invalid slices, count drift, queue damage and distinct overlapping objects. |
| 3 | Native fence and offline shadow conversion for test media. Interrupt every batch and both certifications. Verify retry, identical source bytes and refusal by old filesystem and raw tools. |
| 4 | Private library writer, admission and retirement without GC. Run until full. Cut every path copy, orphan transition and queue edit. Remove fixture snapshots at zero spare slots. |
| 5 | Library snapshot and clone operations with immutable reads. Check divergent views, permissions, sparse ranges, EOF clipping, cache isolation, sync and retry after an uncertain result. |
| 6 | Object relocation, independent reset audit and reuse. Interrupt packs and deferred reset. Interleave deletion, growth and native replacement. Check recovered contents after member loss. |
| 7 | Adapt fsck repair, bounded access and ordered verification. Compare independent scans and inject ambiguous damage. Expose mounted controls only after VM tests of handle lifetime, lookup isolation and clone dispatch. |

## Decisions for the owner

* Accept the v9 array-wide compatibility fence and offline shadow space,
  or require migration to a fresh array only? Which version numbers
  should sharing and RFC 0047 reserve?
* Is the initial trade of path-copy metadata and up to 8 MiB retained
  per small slice acceptable, or should new objects have a lower cap?
* Should the first interface expose read-only views by handle or in a
  separate mount namespace? Is refusing deletion of open views enough?
* Is an explicit two-handle clone operation useful before Linux ioctl
  compatibility, and may very wide range clones fail atomically?
* Should the first writer require HDD-only operation with volatile
  staging disabled, or must admission for T1 or the proposed log be
  proved before release?
