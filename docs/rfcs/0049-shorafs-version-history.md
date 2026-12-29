# RFC 0049 — File version history for shoraFS

Accepted. Format 4 on native v9 implements sampled history and file
and directory keeps in the [library](../../include/tau/shora/fs/shora_fs.hpp).
The [ordinary mount and CLI](../shorafs.md#version-history) support
the durable write path, automatic sampling and administrator commands.
Old versions have no entries in the mounted namespace.

## Recommendation

Use sampled undo before [RFC 0048](0048-shorafs-snapshots.md). On a
history volume, record the first displacement after each point by
default. Leave the old data where it is. A reset can make some or all
of it unavailable. Only an explicit **keep** turns recoverable history
into a storage obligation. All versions are strictly read-only.

Use a new filesystem version at mkfs. Keep everything in the leased
`fs/<volume>` index. [index_update](../../include/tau/shora/array/stripe_array.hpp)
has one ID, change set and context. A second index written afterwards
could only be a cache. It would need a continuous sequence through the
recovered filesystem transaction and invalidation on any gap. A gap
during a kept move could lose the only address. Native two-index
publication would work but adds a new commit protocol for no benefit
here. Use the required version check in [load](../../src/fs/format.cpp)
to reject older shoraFS binaries. No upgrade or side index.

The cost is on the writer. Even unlink may have to describe every
displaced run. A whole-volume keep has ordinary read-only snapshot
semantics, but verifying the volume and saving its namespace costs much
more than adding one root in 0048. Prefer 0048 for frequent guaranteed
snapshots or writable clones. Undo is attractive for recovering an
occasional file **without** retaining all overwritten data.

## Points and the first change

Use a monotone u64 filesystem transaction under the maintenance guard.
A point P describes the named state at the end of that transaction.
Use volume identity and P as the version ID. A later keep has its own
ID and still refers to P. Stop before wrap. GC, repair and catalogue
edits advance the transaction without producing file versions.

Start with an hourly sample while active, skipping unchanged intervals.
Record wall time and ID. Use exact IDs for lookup and promotion.
Wall times can repeat or go backwards. Defer time search.
A manual point restarts the interval. A private keep of the head
leaves the sampling clock alone so activity outside its scope cannot
lose a scheduled point. A sample drains pending writes, records the
watermark and cut in a metadata edit and flushes before advertising
its ID. There is no promise of an image for each write, sync, or
short-lived file.

For each inode and logical page, find the **smallest death D greater
than P** covering that page. Use its old mapping, explicit hole or
missing result. Only if there is no such record consult the live tree.
Resolve metadata the same way. This is the result of undoing edits in
decreasing order, without reading intermediate data. For example,

| Event | Read at 10 | Read at 20 |
|---|---|---|
| Point 10 sees A. At 11 write B, at 12 write C | A from 11 | — |
| Point 20 sees C. At 21 write D | A from 11 | C from 21 |
| Reset A's zone | missing from 11 | C from 21 |

Losing C instead would leave A readable. Skipping a dead record or
deleting it on reset could return C or D for A. Even identical contents
at a reused LBA cannot establish continuity.

### Ownership rule

1. Before a logical edit, resolve the affected ranges against the old
   state. A reader means a cached point or a keep whose **original**
   scope and EOF cover that page. Split at changes of mapping, zone and
   set of readers still following the head. For each such piece with at
   least one follower, save exactly one before-image with death equal
   to this edit. Do this once across all ranges of a packed edit.
   Unchanged edges and movement alone need no entry.
2. A write into a hole saves a hole marker wherever an old reader
   needs the hole. Include growth over a formerly sparse range after
   shrink. Check historical EOF even beyond today's EOF. An allocated
   zero page is data. On shrink or deletion visit mapped pieces only.
   An unchanged gap remains a gap, even after deleting the inode.
3. All previous readers with an earlier successor still select it.
   Every follower now selects the new record. No subsequent point can
   select that record, and a past keep can only select a subset of
   an existing view. This proves first-change coalescing by induction.
   Rewriting the same page a million times between points costs at most
   one undo, plus one inode before-image. Disjoint pages can each cost
   one. Never merge across a different selection boundary.
4. A data record is **kept** iff any keep selects it. Equivalently, for
   successive covering deaths B and D, the eligible cuts are in
   `[B,D)`, restricted by inode, scope and EOF. The first lower bound
   can be zero. Derive selection from surviving records. Prune only
   records selected by nobody. Removing one cannot change any current
   selection. This also works when releasing keeps out of order.

[Format 3](0041-shorafs-format3.md) has no birth field. Its tree node
uses 58 of 60 bytes. Adding a u64 directly would overflow it, and
coalescing two live runs born separately would need extra boundaries.
An extra slot per run would cost 131,072 slots for 1 TiB in 8 MiB
runs. Pay for a lookup instead. Build a disposable per-inode interval
index ordered by death from checked records. Split queries at its
endpoints. A cold implementation can scan the list at O(history slots)
per query. Budget RAM for the accelerator or pay that cost explicitly.
A stale or incomplete accelerator cannot prove absence.

This assumes a single lineage and unique physical mappings. No reflink,
relink of old storage, or in-place rollback. Restores allocate new bytes.
A physical page is either live, in one displaced record, or untracked.
Many points can select it. They never own individual copies or counts.

### Splits and checksums

[replace_tree](../../src/fs/tree.cpp) retires the old proof chain,
can recycle its slots immediately and constructs new edge proofs.
Take the displaced slice **before** retirement. Save visible length,
page-aligned start, volume LBA, logical generation and an independent
CRC32C over exactly its page-rounded physical bytes. Keep the live
edges' ordinary private proofs. For history use just the slice CRC,
accepting a full slice read of up to 8 MiB even for one byte.

For a 4 KiB replacement in an 8 MiB run, use the same checked prefix
and CRC rebasing as `extent_tree::slice`. Obtain both endpoint states.
At a non-checkpoint read and verify the enclosing logical 64 KiB
interval, or use page hints validated against its two checkpoints.
Remove the starting state's contribution in page-aligned steps with
`advance`. The last rebased state is the new whole CRC. A whole run can
transfer its CRC directly. For a proofless run up to 1 MiB check the
whole run before deriving an interior cut. Neither the remaining run,
its original proof slots nor a volatile cache participates in later
verification. The model reads the whole source and hashes each split.

A byte shrink is a counterexample to disjoint ownership.
[truncate and punch](../../src/fs/extents.cpp) can keep a prefix in
the **same** physical page. In history mode replace a clipped data
page with a newly appended verified prefix and zero padding. Save the
old entire page once with its old visibility. Likewise merge partial
writes and punch edges into fresh pages. Preserve the exact visible
length, even on subsequent growth. A clipped suffix stays a known
hole, including when the prefix is lost. This costs up to one extra
4 KiB write for a shrink and can make it fail for lack of space.

## Namespace and use

Store a point's next-inode watermark. Start with current inodes and
apply metadata before-images backwards, ignoring IDs at or above that
watermark. Restore type, parent, name, EOF, UID, GID, mode and all three
timestamps. Include root, changed parents and access-time edits.
Use [monotone inode allocation](../../src/fs/shora_fs.cpp), never slot
numbers as identity. A file deleted before P stays absent. A file
created and deleted between points has no sampled name.

* List points, then resolve each component of an old absolute path in
  that point's checked parent/name map. Defer cross-point search.
  Renaming a directory changes one parent edge for its descendants.
  Save both
  victims of exchange, and the replaced target and both parents of a
  rename in the same edit as the name switch. Recreating a name issues
  a different ID. Validate unique names, types, connectivity and cycles.
  [Directory cursors](../../src/fs/directory.cpp) alone survive neither
  close nor recovery.
* As in [0041](0041-shorafs-format3.md#unlinked-files), hide parent-zero
  orphans from new points. Capture the last named metadata on removal.
  Earlier points still following the head may read the orphan's data.
  Its handle writes and final reclaim must run the same displacement
  rule. Charge and move it as live until reclaim commits. On space
  failure leave the hidden inode allocated, report it and retry on
  writable recovery or after release. No cleanup on read-only assembly.
* Open by ID under the same owner. Historical lookup, stat, enumeration
  and reads bind to the point or keep ID as well as the inode. Disable
  atime, speculative reads and [file caching](../../src/fs/cache.cpp)
  for these handles initially.
  Reject every mutator with EROFS, including metadata, range operations
  and writable mappings. Provide no path to open an old extent for
  writing. Placement changes never change file times, ID or bytes.
* Serialize each resolved read through verification and copy under the
  guard. Recheck point, authorization, generation, alignment, capacity
  and the complete padded range below WP, then native verification and
  slice CRC. Generation mismatch means logically lost even before
  physical reset. Matching generation alone is insufficient. CRCs
  detect damage within the [existing fault model](../durability.md),
  without authenticating a mapping. Drain outstanding reads before
  release or reset. A later unlocked reader would need a pin through
  completion and revalidation after relocking.
* Report half-open missing byte ranges clipped to visibility and EOF,
  with reason. A read touching one fails with EIO. Never zero-fill it
  or retry through a newer mapping. Only known holes read as zeros.
  The unit of failure is the independently verifiable slice. A bad
  whole CRC makes its entire visible range unavailable.
  Only a full verification can report a complete file. Empty and
  all-hole files are complete. An evicted point is unavailable as a
  whole (ESTALE). Status is as of the scan. Recheck on every read.
* Copy out to a new file only. Use a private temporary file, verified
  reads, ordinary writes, fsync, rename without replacement and directory
  sync. Recheck the source between chunks. Expiry, release or loss
  can stop a copy before publication. Restore in place is out of scope.

## Keep and release

Keep a named file or a directory with all descendants.
Freeze membership at P. Include ancestor path metadata,
excluding unrelated siblings, and root attributes. Store a private
manifest of these inode images with the keep. It contains no LBAs.
Once a cached point expires a file keep needs no ongoing history for
unrelated files. New children and later movements across the boundary
cannot change the selection.

1. Take the exclusive lease and guard, stop mutations, eviction and GC,
   finish prepared reads, drain and [sync](../../src/fs/shora_fs.cpp).
   For `now` take a fresh cut here. For a past point require its entire
   scope still enumerable. Do not promote guessed, expired or redacted
   names. A keep created now already follows every unchanged live page.
2. Walk all selected files and holes. Verify every selected mapping,
   including live pieces, bypassing filesystem caches. The array
   can serve verified stripes. Return **all** unavailable ranges
   grouped by path, inode and cause, including
   disjoint failures. The library accumulates the report in memory.
   An interrupted scan or untrustworthy namespace raises an error.
   Any failure publishes no keep.
3. Preflight the manifest, newly protected physical union and evacuation
   plan. Publish the descriptor, exact point, manifest links and
   accounting together. For large manifests build unreachable pairs
   in bounded batches under exclusion, preserving the old roots and
   live count while extending high water. Flush and validate them before
   one final link. Interrupted unlinked pairs are reusable. Never allow
   GC or a competing allocator between verification and publication.
4. Flush the HDD array before returning the ID. Every later change
   must retain the old selection or fail before publication. A release
   removes only its descriptor and private manifest, recomputes the
   union, invalidates its handles and flushes before success. Serialize
   with in-flight reads. Revoked handles raise `unavailable`. No data write,
   new slot or free zone is required. Other keeps still hold their
   pieces. A released point can remain cached. After a lost reply list
   IDs before retrying. Releasing an absent ID is harmless. Release
   needs only metadata admission and its barrier, even if ordinary
   writes have stopped. It never needs to build another manifest.

Root is excluded. Creation holds the guard for a full scan of the
selected data. It provides no additional redundancy or promise that
future writes will fit.

## Atomicity and bounds

[edit::publish](../../src/fs/format.cpp) is the boundary. Include
all undo, names, catalogue, allocation counts, roots, policy and
transaction changes in the same edit as the mutation. For one append
use indexed `write_volume` (only the final contiguous FIFO ticket
publishes). For multiple pieces issue data, flush, then one
`index_apply`. Metadata alone needs just the latter. Install RAM state
after publication. Ordinary writes can still be volatile. A cut may
leave garbage append prefixes. Native recovery selects the entire
old or new edit. Never recover metadata by scanning garbage.

Use one required context with the existing identity, transaction,
next inode, head, root attributes and slot accounting plus list heads,
counts and policy. Keep the paired 32-byte values, position-bound
CRC and zero-padded 60-byte bodies. Format 4 uses the following budget.
Links are u32. IDs, offsets, times, generations and transactions are
64 bit. Live inode and tree layouts stay as in 0041.

| Private record | Body | Slots |
|---|---|---:|
| Undo, including hole | tag, inode, offset, death, LBA, generation, u32 visible bytes and CRC, prev/next (57 bytes). Zero physical fields for a hole | 1 |
| Inode before-image or manifest entry | type, inode, size, parent, death or keep ID, prev/next, detail link, u8 name length, 14 name bytes. Detail has tag, owner link, continuation link, 36 attribute bytes and 8 name bytes | 2 plus 1 per additional 47 name bytes |
| Point | tag, cut, time, next inode, prev/next | 1 |
| Keep | tag, ID, cut, scope inode, time, u8 directory flag, manifest head and count, prev/next, u32 manifest CRC | 1 plus manifest |

The framed context starts with the Format 3 fields, version 4. After
root attributes store u64 kept bytes, u32 kept checksum, u32 selected
cache slots, u32 cache limit, u64 period in ns, i64 last sample time
(initially mkfs time), u8 changed, u32 total private slots, then four
(head, count) u32 pairs for points, images, undo and keeps. Null is
UINT32_MAX. Decoders require an exact frame, canonical padding and
disjoint slot claims.
Only creation advances the watermark, once per edit. Mkfs is
transaction 1. A sample cannot share a transaction with a creation.
For a cached point selecting an undo, its inode image must have been
saved after the cut and by the undo's death, even for a now hidden
handle. A keep has its own manifest even after that image expires.

Lists run oldest first. Tags 8, 9 and 10 denote point, data and hole.
A distinct hole tag avoids interpreting a zero address as a hole.
Undo fields follow table order. Holes span whole pages and are clipped
at the sampled EOF. Tags 11 and 12 denote file and directory images,
13 detail, 14 continuation. Detail and continuation owner links name
the image slot. A continuation adds its one-based u32 ordinal after
the next link. The root image is directory 1 with parent 1 and name
`/`. Tag 15 denotes a keep. Tags 16 and 17 denote manifest files
and directories in inode order, using the same detail and continuation
layout. A [CRC32C](../../src/fs/history_keep.cpp) binds each scope to
its ordered inode images. Sum CRC32Cs of distinct protected markers
including holes, deaths and placement modulo 2³². Weight each by the
CRC32C of inode, death and offset with the low bit set. Plain XOR
would miss an exchange of two valid addresses and their data CRCs.
Pair CRCs alone cannot bind the manifest to its scope.

Keep intrusive lists outside the namespace. Derive the payload charges
from reachable records at mount. One global undo list and a metadata
list suffice. With keeps, release may need incremental pruning. Leave
unselected undos on those lists, still charged as metadata.
Remove one at a time by patching at most two
neighbours and the context. Recheck selection under the guard. Scan
again after a crash. No persistent work queue, decrement replay or
GC obligation for dead entries. A whole private manifest can be
detached with its owner. Check its count and prepare the bitmap change
before publication. Freed pairs remain well formed below high water.

* The hard physical limit is 24 slots per configured arena page shared
  with the live graph, at most 402,653,184 slots. Set a smaller hard
  cache budget at mkfs, initially a quarter of the slots for **unkept**
  history. Include names, markers and holes. Count
  records selected by a keep separately against actual arena space.
  Before release evict excess points if the change would exceed the
  cache cap. Unselected pairs awaiting pruning consume real arena
  slots until unlinked. Never refuse release over a cache limit.
  Evict the oldest cached point first, even if part survives in a
  keep. Retry the edit after pruning. If necessary void the remaining
  cache and skip a sample. Never drop individual required markers.
* Preflight actual pairs, including splits, rotations, checksums and
  list links, at two keys per pair. [paged_index](../../include/tau/shora/meta/paged_index.hpp)
  limits a batch to 65,536 keys and context to 32 KiB.
  `index_batch_fits` probes a clean overlay and reserves nothing.
  Serialize admission, checkpoint competing changes and revalidate dirty
  limits, native checksums, journal or checkpoint capacity and CoW
  headroom. Keep a metadata-only publication possible at full allocation.
  Reserve for unlink of a descriptor or one pruning step. For two
  changed pairs and radix depth D allow 2D dirty and 3D free CoW
  pages after dense coverage, plus context and checkpoint budget.
  Recheck that condition on growth and index roster changes.
* A 1 TiB unlink can exceed 32,768 changed pairs. For such edits prepare
  the new undo list prefix like a large manifest, with a fixed final
  death transaction determined from the batch plan. Link it and retire
  the live tree only in the final edit. No reader or writer can observe
  intermediate cuts. This can require space for both sets of metadata.
  Without room, or if the final atomic edit itself cannot fit, refuse
  before changing the file. Never make a wide rename or shrink partly
  visible. Earlier cache evictions, drains and GC may survive.

### Library implementation

The caller serializes the trusted administrator API with all live
operations. Use `mode::format`, version 4 and optional `history_options`.
`sample(now_ns)` takes a manual point. `sample_if_due(now_ns, elapsed_ns)`
uses signed Unix nanoseconds and an optional elapsed interval. The
writable mount checks the persisted wall-time deadline under the
foreground guard. A backwards clock could postpone it indefinitely.
Also allow one period of CLOCK_BOOTTIME since mount or the last point,
including suspend. Skip unchanged intervals and a full arena with no
disposable slots. No catch-up series. A manual cut restarts the period.
A point needs a metadata edit and the array barrier. Neither a timer
check nor a cut walks the namespace or verifies file contents. Stop
scheduling on FUSE DESTROY or loop exit before unmount cleanup.
Deferred file windows are refused. The existing log fence and logged
session require Format 3.

`list_points()` returns ascending volume-local IDs and wall times.
`open_point(id)` borrows the filesystem and checks expiration on
each operation. Use `list`, `lookup` (absolute path), `stat` and
`read`. `missing(ino)` verifies the file and reports half-open ranges
with causes. An expired point raises `unavailable`, a read across
a gap raises `io`. A lookup can return no entry. A read never updates
access time. As for Format 3 the writable owner calls `reclaim` on
orphans after the last reference or during writable recovery.

[`keep(point, ino)`](../../src/fs/history_keep.cpp) returns either a
descriptor or all missing ranges grouped by absolute path and inode.
Zero selects the current head and uses the publication transaction as
a private cut. No point is added. `list_keeps()` returns ascending IDs.
`open_keep(id)` offers the same read-only operations, including the
ancestor path. Neither expiry of the source nor later changes to
membership affect it. `release(id)` detaches the manifest and removes
its protection in one durable edit. Keep and release can scan the
retained union. One edit records undos for one inode, so
`reclaim_batch` takes a single orphan here.

The [writer](../../src/fs/history.cpp) stages new nodes, removed keys,
link patches and counters privately. Install them without allocation
only after publication. The [indexes](../../src/fs/history_index.cpp)
use ordered keys by inode. Follow at most 29 jumps to find a covering
EOF and probe 12 aligned block sizes for a covering death. Split at
reader and mapping boundaries. Tree searches are logarithmic. Open
reverses namespace changes once and sweeps deaths and cut events in
order. Statistics use per-zone generation and byte totals.

FIFO eviction subtracts each point's last-reader charge. Retire up
to 32 unselected records per ordinary edit plus slots actually needed.
Rebuild pending work from the chains after a crash. On a tight index
retry a live batch without optional pruning and disposable captures
before issuing data. More than 256 new undo or manifest pairs with
space to spare use unreachable batches of at most 128. A shadow undo
batch spans at most four aligned radix leaves so scattered free slots
cannot exhaust a small overlay. A refused final edit can leave reusable
pairs and advance the transaction. Live and protected changes must
still fit the native overlay.

`stats().used` includes live and distinct displaced kept bytes.
`kept_history` reports the latter. `reclaimable_history` includes
current-generation unprotected payload pending pruning. The collector
uses least-live selection with kept bytes included and no reserve loans.
It packs separate markers by file and offset, flushes and reads back
each pack containing kept data before publishing the new locations.
Before reset it resolves the manifests again through the reader.

A writable open checks the placement of kept data but does not read
it, so its cost does not grow with the bytes kept. Reads of the keep,
relocation and the checker verify the contents.
[Checking](../../src/fs/history_format.cpp) counts stale and
unreadable cache records separately. Neither pins a zone. Missing
kept data, invalid metadata or conflicting ownership fail the check.
Format 4 refuses repair, bounded and ordered readers, growth and
upgrade. No optional quota or background compactor is implemented.

### Sizes and write cost

A 4 KiB radix leaf holds 32 pairs, but the
[arena](../../include/tau/shora/fs/shora_fs.hpp) budgets **24 slots per
page** including radix and CoW space. S slots require at least
ceil(S / 24) configured pages per member, subject to publication
headroom. A slot costs 64 value bytes and about 171 arena bytes.
These are layout calculations for one cached point followed by one
complete rewrite, short names, unchanged parents and the same live
fragmentation. Include two slots per changed inode and one point.
The history column excludes the live tree. These are physical minima.
For a quarter-arena cache, also require four times the history slots
in total arena capacity or expect earlier eviction.

| Workload | Live slots | Extra history slots | Extra pages per member | Combined pages |
|---|---:|---:|---:|---:|
| 1 TiB in 131,072 aligned 8 MiB runs | 1,572,866 | 131,075 | 5,462 | 70,998 |
| 1 GiB in 262,144 isolated 4 KiB rewrites | 262,146 | 262,147 | 10,923 | 21,846 |
| 1,000,000 one-page files | 3,000,000 | 3,000,001 | 125,001 | 250,001 |

An aligned 8 MiB live run has 127 interior CRCs, 12 per proof slot,
hence 11 proof slots plus the node. Each displaced whole run needs
one slot. A scattered 4 KiB undo costs about 4.17% of a page of data
in arena capacity. One million short empty files deleted from one
parent need 2,000,003 history slots including parent and point.
A keep adds one descriptor and two slots per short manifest entry,
including root. A million such entries plus root cost 2,000,003 slots
with the descriptor. A hole marker costs one slot with no payload.
The [default](../../src/fs/format.cpp) 131,072 arena pages on 1 TiB of
volume capacity cannot even hold the combined small-file example.
Size the arena and cache for actual fragmentation. A full 1 TiB file
would itself leave no evacuation space on that volume.

No ordinary extra data copy for an aligned overwrite. One isolated
first rewrite also changing mtime can add three new pairs (192 value
bytes) plus list edits. Splitting, pruning and eviction add metadata
traffic and may trigger earlier checkpoints. These numbers are not
physical write amplification. A sync still drains pending writes and
waits for the HDD barrier. There is no second history flush in the
ordinary one-append path. Boundary reads, GC, guard waits, overlay
pressure and wide preparations can all lengthen fsync. No latency
measurement or upper bound is claimed.

### Space visible to users

Use logical RAID bytes before replication or parity, rounded per
physical allocation. Reconstruct the following disjoint classes from
current mappings and native zone reports.

* W is the sum of written prefixes, L live data including orphans,
  K the distinct displaced bytes selected by one or more keeps.
  B is still-present unprotected history including pending pruning.
  Count a page shared with the head in L once. Count overlapping keeps once.
  Never charge a hole, a stale generation or an abandoned append as K.
* `df` used is L + K. Compute [statfs](../../apps/shorafs/main.cpp)
  free blocks as (capacity − L − K) / 4096. Bound available blocks by
  feasible append space after reserve and credits. Report L, **kept
  history K**, **reclaimable history B**, remaining garbage W − L − K − B,
  free tails, reserve and metadata slots separately. B is a subset of
  reclaimable space, never a promise of immediate reuse. Update free
  inode estimates for shared arena consumption. Show logical totals
  per keep as non-additive.
* Default to **no quota**. An optional K limit tests the resulting union
  on promotion and on displacement. Reject excess with ENOSPC.
  Protect the [evacuation reserve](../../src/fs/gc.cpp) even with no
  quota. Start with at least four zones, no loans and at least one
  full independent destination. Use actual capacity minus written
  prefix in sectors converted to bytes. Charge stranded tails, open
  and active limits, tail slots, checksum index and remap spares.
  Check the entire incoming append before relying on any frees.
* A past keep can make a nearly empty victim full of owners even
  without writing data. Recompute live plus kept fit, including any
  outstanding evacuation and credits, before accepting it. A present
  keep gives no future overwrite credit. If no safe destination or
  publication fits after bounded pruning and collection, return
  ENOSPC. Keeping everything can stop writes indefinitely. Never
  release a keep automatically or steal the last evacuation space.
  If an interrupted append strands the last tail, recover from W,
  permit metadata-only release, and require safe GC or growth before
  further allocations. Release does not instantly empty a zone.

Initially disable deferred file windows on history volumes.
[staging](../../src/fs/staging.cpp) reserves for live edits only.
Require worst-case undo, tail rewrite, kept-space and publication
credits before enabling them. Coalesced volatile replacements never
published have no history. A sampled cut drains pending work.

## GC and compaction

1. Substitute L + K everywhere [evacuate](../../src/fs/gc.cpp),
   [sliced collection](0036-shorafs-gc-slices.md) and
   [admission](0039-shorafs-admission.md) use live sectors. Before
   each turn find a distinct contiguous tail fitting **all** remaining
   owners, charging a writable source's remaining tail too. Do not
   spend an in-progress evacuation's fit. Recheck after every unlock,
   especially after a new keep. Hints carry no authority.
2. Enumerate live runs and selected undo **records**, once each.
   Check identity, generation, bounds, padded data and CRC. Group
   kept pieces by file and logical offset. Within the existing pack
   and key limits append each once and publish all new LBAs and
   generations, live and kept together, in the one pack edit. Only
   placement and space accounting change. A crash may waste a prefix
   and require a retry, never two published owners for a piece.
3. Pack contiguous bytes in the destination even when records must
   stay distinct. Merge adjacent entries only for the same file,
   death, selected views and contiguous logical coverage with no
   interior padding or holes. Recompute the whole CRC over verified
   bytes, keep the size and single-zone limits and switch links in
   that edit. Prefer GC packing, which adds zero payload writes over
   necessary moves. Optional idle compaction of X padded bytes writes
   another X plus metadata and can cause later GC. Disable it under
   pressure. Never rewrite a version through a file handle.
4. Before **every** reset, including dead-only and grouped victims,
   independently walk the namespace, hidden files, manifests and
   undo lists. Recompute selections, check unique physical claims
   and compare per-zone totals. Require zero live and kept claims and
   no outstanding reads or reservations. Restart an interrupted audit
   on transaction, generation or geometry change. Hold the guard through
   [reset_volume_zones](../../src/array/stripe_io.cpp).
5. Its durable commit can cover the last moves and generation advances.
   Until then B1 protects old bands. After it only new locations count.
   Old cache records become missing without an edit. Physical erase
   follows [0029](0029-shorafs-deferred-reset.md), with retired bands
   pinned to completion. On verification, commit, barrier or worker
   failure stop and fence uncertain mutations. Reassemble before retry.

### Cost of a soft preference

Among safe eligible victims prefer those with no recent cache records,
then lower live cost and zone number. Try a 24-hour window. Under
pressure or clock uncertainty ignore age. Boundaries are policy,
never retention promises.

[simulate](../../tests/fs/history_model_test.cpp) fills two eight-page
files in five 16-page zones. Seed 49 drives 1,024 uniform one-page
rewrites. Mark every four writes and retain three markers (eight
simulated hours each). At a full tail collect one sealed victim when
the specified number of empty zones remains. Count distinct recent
pages invalidated by reset. Payload WA = (1,024 + copied) / 1,024,
excluding initial fill, metadata and RAID.

| Empty zones at trigger | Policy | Copies | Resets | Recent pages lost | WA |
|---:|---|---:|---:|---:|---:|
| 2 | Least live | 111 | 69 | 118 | 1.1084 |
| 2 | Prefer no recent history | 132 | 71 | 112 | 1.1289 |
| 1 | Either, pressure override | 17 | 63 | 57 | 1.0166 |

The preference saved six recent pages at 21 extra page writes
(+0.0205 WA). This tiny trace has no keeps. It gives little reason to
enable early cleaning to protect history. Test the tie-break on real
traces before enabling it by default.

## Recovery, policy and operations

**Privacy.** Deleted content can remain readable. Warn at mkfs
and expose history accounting on mount. Require UID 0 for the offline
reader and every [history ioctl](../../include/tau/shora/fs/control.hpp)
on the mount root. File ownership confers no access. One reply carries
up to 12 KiB. Revalidate each read under the guard. A second oversized
report supersedes an unfinished report and its cursor returns ESTALE.
Keep history outside the live name tree.

The following privacy controls are future work.

* A persistent volume switch stops sampling and new keeps. Existing
  keeps remain protected until released. A per-inode exclusion
  follows renames. Refuse conflicts with a keep, including tree and
  volume keeps. Block new keeps spanning exclusions and report the
  exclusions. Suppress excluded payload even when it could be read
  from the head. Retain structural metadata for path validation under
  administrator access only and redact excluded entries in results.
* Persist a denial through the last excluded point when re-enabling,
  including after unlink. Consult it before lookup or fallback.
  Discard it only once affected points expire. Charge policy slots.
  Never manufacture a complete file from suppressed ranges.
* Provide an explicit volume purge. Require all keeps released first.
  Stop sampling under the guard, revoke handles, drain reads, invalidate
  caches, unlink the point and undo lists together and flush. Rebuild
  free slots.
  Do not scan stale pairs for recovery. This removes logical access.
  It cannot sanitize old slots, replicas, cache devices or mixed bands.

**Recovery and fsck.** Select certified native state and replay complete
transactions first. Reject journal loss or unsupported context. Extend
[0044](0044-shorafs-fsck.md) with exact counts, paired CRCs, list
connectivity and unique slot ownership, cut ordering, scope and EOF,
per-cut logical non-overlap and full namespace checks. Validate the
first successor even for holes and missing pieces. Check physical
overlap in windows across all current-generation records and live
data. Verify all live and retained data on check and read-only open.
Report stale or unreadable cache ranges separately. Unreadable cache
payload alone cannot veto a reset. Missing kept bytes, ambiguous
ownership, invalid links or mismatched accounting block mutation and
reset. Never repair a gap by dropping a keep, relinking stale slots
or replacing an authoritative checksum. Retain bounded atomic repair,
flush and strict recheck for independently derivable fields only.
Refuse unadapted bounded and ordered readers.

**Administration.** [Growth](../../src/fs/upgrade.cpp) quiesces and
syncs, preserves zone ordinals and slot IDs, rechecks index budgets,
extends counters and invalidates audits and hints. Drain sync and
resets before [replacement](../../src/fs/jobs.cpp). Freeze all edits
through enrollment. Revalidate context and writable filesystem and
native checksum indexes before resuming. Degraded access stays
read-only. Native rebuild, remap and [repair](0043-native-repair.md)
preserve volume LBA and logical generation. Require verified sources
and revalidate placement before moving. A filesystem scrub checks
live and kept CRCs once per owner and can survey cached data. Retain
[full native scrub](../durability.md#what-normal-reads-check-and-what-scrub-checks)
for metadata replicas, tails, all stripes and parity.

**Write-back log.** [0047](0047-durable-write-back-log.md) implements
media and the empty binding fence. Keep binding and history exclusive
initially. A future combined mode must recover HDD base H plus log
(H,D] with H ≤ R ≤ D ≤ V. CARRY can hide an older base page. A log
sync alone is no history point. Intermediate versions absorbed in
the log get no HDD history, even when synced. Never record a ring
address. Permit points and keeps only at a quiescent verified drain
without CARRY, H = R = D = V, with log sequencing and both durability
barriers specified. Refuse conflicting dirty pins or missing legs.
Every intervening HDD install must preserve older selections in its
base edit. Protect hidden base data, replay references, in-flight
appends and readers in addition to L + K. Reprove credits, replay,
ring reuse and detach before combining the modes.

## Evidence and next steps

Run `shora_tests "shoraFS version history model"`. The model has one
four-byte page per undo, multi-page live runs, five zones, 40 history
slots, one-level directories and private keep manifests. It prunes
within an edit. No durable reclamation queue is needed. The oracle
copies each sampled file eagerly, stamps every written page, tracks
its zone independently and recounts distinct serials. It checks exact
bytes **and exact missing positions**, names, mode, mtime, EOF, IDs,
all three space classes, written prefixes and generations.

Four seeds (49, 1027, 4119, 65537) drive 4,000 choices. Check before
publication, after every page prefix and after the atomic switch.
Exercise both sides of reset and continue from selected interrupted
images. The traces checked 13,815 images including 4,008 prefixes,
687 completed resets and 227 successful keeps. Directed cases cover
overlapping scopes, clipped tails, identical reuse, multiple gaps,
promotion across a missing intermediate version, mixed GC, eviction
and release at full allocation. Negative fixtures
include a false zero kept charge, stale generation, corrupt source,
lost keep and exchanged placements with valid CRCs.

The tests also rejected all 12 temporary algorithm mutations tried
during review. These skipped the generation check, CRC check, hole
marker, keep-only capture, kept move, keep protection during eviction,
reserve check or undo lookup, returned zeros on loss, reused the
parent CRC, accepted incomplete promotion or copied twice during GC.

The model assumes atomic publication. It omits codecs, real barriers,
large shadow builds, proof rebasing, concurrent readers, deep trees,
orphan handles, device failure and physical power cuts.

Run `shora_tests "shoraFS history"` for Format 4. The
[byte oracle](../../tests/fs/history_trace_test.cpp) checks four seeds
and 1,000 cold recoveries with a 40-slot cache. Isolated pages allow
independent slot counting. Another 96 reset rounds track lost bytes
by generation. A separate test replaces each of the 2,048 pages in
one 8 MiB extent. Another 1,000 cold steps exercise file and directory
keeps with an independent bill by written page identity. These include
102 promotions, 6 refusals, 85 releases, 115 point expirations and 55
zone resets. The [cut matrix](../../tests/fs/history_cut_test.cpp)
crosses 131 sites in 25 cases with four faults and four cache policies
(2,096 recoveries), including manifest batches, release, pruning and
mixed relocation. Index publication in RAM has only two sides.
Member writes exercise tears and drops. The
[fixtures](../../tests/fs/history_test.cpp) include damaged metadata
with valid pair CRCs, a full arena and Format 3 encoding checks.

On a simulated v9 mirror, 16 KiB stripe unit, 384 arena pages, one
short name and a single 4 KiB page, the first operation after a point
added the following history slots. Each row starts fresh and includes
one sync. The point itself costs one slot and a separate barrier.

| Operation | Extra slots | Extra member commands |
|---|---:|---:|
| Aligned overwrite | 3 | 0 |
| Aligned append | 2 | 0 |
| Same-parent rename | 4 | 0 |
| Unlink | 5 | 0 |

Each operation used two commands in Format 3 and in Format 4 with
or without a point. Without a point no history slots were allocated.
Format 4 adds 73 context bytes. This warm tail-only case says nothing
about boundary reads, media bytes, wide edits or checkpoint frequency.

The same [records test](../../tests/fs/history_test.cpp) times the
first edit of 256 short names on a fresh simulated v9 mirror per row
and column. It uses 384 arena pages, a 16 KiB stripe unit and aligned
4 KiB writes. Create starts empty. The other rows start with one page
per file. Times in µs are medians of five release run medians on a
shared host. Exclude setup, sampling and sync.

| Operation | Format 3 | Format 4, no point | Format 4, one point |
|---|---:|---:|---:|
| Create | 1.556 | 1.387 | 1.380 |
| Overwrite | 4.381 | 4.661 | 8.046 |
| Append | 4.641 | 5.144 | 6.790 |
| Unlink | 1.317 | 1.569 | 4.314 |

The 256 creates share a single prior parent image. Unlink after a
point also retains the old file metadata and mapping for each name.
These library times exclude FUSE and physical media.

A separate measurement in the records test times the first
aligned 4 KiB overwrite on each of 256 different files. Use 1,000
files on a simulated v9 mirror, 16 KiB stripe unit, 2,048 arena pages
and a 32,000-slot cache. Each round starts at the stated slot count,
then adds three samples and overwrites 999 files. Exclude sampling
and sync. These are medians of three release run medians in µs on a
shared host. The Format 3 control measured 4.176 before and 5.525 after.

| Prior Format 4 slots | Catalogue copy | Indexed delta |
|---:|---:|---:|
| 0 | 10.685 | 10.149 |
| 3,000 | 39.758 | 8.467 |
| 9,000 | 107.990 | 13.138 |
| 24,000 | 387.696 | 15.033 |

The regression checks work independently of time. At each of nine
levels the 999 overwrites average exactly 14 probes of the image
and covering-death indexes and at most four list records per edit.
The counts exclude comparisons within ordered indexes, allocation,
the live tree and device work. They imply no latency bound.

Run `python3 tests/integration/shorafs-version-history.py BIN` with
`shora`, `shorafs` and `shora_test_history` in BIN. The
[fixture](../../tests/integration/shorafs-version-history.py) checks
keeps, restart, checker and option refusals on disposable members.
Use UID 0 for both mounted formats, concurrent points, four random
daemon kills and disk exhaustion with and without a keep. Compare every
surviving cut against independent copies bounded by the writes racing
its request. Use `--offline` for the library and CLI only or `--dispatch`
with `shorafs_dispatch` to send libfuse packets without mounting.

| Stage | Exit test |
|---|---|
| 1. Model and byte oracle | Repeat traces, deliberate faults and both victim policies. |
| 2. New mkfs context, records and read-only checker | Reject broken chains, duplicate claims, invalid scopes and lost keeps. Round-trip dense and sparse fixtures. |
| 3. Sample and undo on a private library writer | Cut every split, metadata edit, orphan transition, shadow batch and eviction. Compare path and data after recovery. |
| 4. Keep, release and accounting | Cut before and after acknowledgements. Exercise partial promotion, exhaustion, optional quota and release with zero free slots. |
| 5. GC and administration | Extend GC and fsck fault matrices through packed moves, audit restart, reset, reuse, growth, member loss and repair. Cross torn and dropped writes with volatile-cache policies. |
| 6. Mount and administrator commands | Race reads against reset and release. Test EROFS, EPERM, exact EIO, copy-out and crash recovery. Measure metadata traffic and sync tails against history off. |

### Owner decisions

* Sample once per active hour by default. Persist the period per
  volume. Skip unchanged intervals. Manual cuts are always available.
  Start with a quarter of arena slots for the disposable cache.
* Implement keep and release for a file or a directory and descendants
  first. Defer whole-volume keep because it scans under the writer lock.
* Historical reads, enumeration, points, keeps and policy are initially
  administrator-only. Old versions are strictly read-only.
* Retain least-live victim selection and no default quota. Charge kept
  history as used space. Show best-effort history as reclaimable.
* Select a new format at mkfs. No compatibility with previous media or
  binaries and no upgrade path. Ordinary Format 3 keeps its encoding.
