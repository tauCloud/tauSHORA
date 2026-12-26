# RFC 0034 · shoraFS on Linux HM-SMR with optional Optane staging

[The follow-up policy](0035-shorafs-pipeline.md) supersedes the large-area
slot allocation, worker thresholds and sync feedback below. It also adds
a separate opt-in mode for pipelined writes and relocation.

## Scope and ownership

The [mount](../../apps/shorafs/main.cpp) opens either file emulators
or exclusively claimed, labelled Linux zoned members. The latter use
the same native RAID, logical volume lease, checkpoint store and
[format 2 filesystem](0026-shorafs-extents.md). No new HDD metadata
is required. Linux bootstraps and physical write pointers remain the
responsibility of the Linux adapter. File write-pointer emulation,
adjacent host flush merging and early host page writeback do not run
on that path.

The optional clean tier uses the existing record-cache format with
verified reads. The separate [staging area](../../src/fs/staging.cpp)
is volatile, including when implemented on nonvolatile media. Only
an in-memory map knows which 4 KiB slots are live. The application
creates a new exclusive, preallocated regular file and uses direct I/O.
The library caller must supply dedicated disposable storage with an
exclusive writer lease. There is no replay or reuse of old dirty files.
The caller must explicitly sync before dropping the filesystem.

## Admission and publication

1. Accept nonempty overwrites of at most 64 KiB, including partial pages
   and holes within the current length. Limit the rounded range to half
   the area. For areas smaller than 1 MiB, bypass exact 64 KiB
   overwrites to avoid sixteen slot writes and reads. Size classifies each
   FUSE request. Small sequential overwrites can also enter the tier.
2. For a size increase, larger request or insufficient configured capacity,
   first drain this inode. Then append directly through the normal HDD
   path. If capacity is temporarily exhausted, synchronously publish
   runs starting with the oldest dirty page until enough fresh slots exist.
3. Merge unaligned edges with the current visible data. Stage complete
   pages into free slots. Build all replacement entries and list nodes
   before changing the live map. An interrupted multi-page scratch write
   cannot overwrite the previous live slots. Repeated updates keep the
   original queue position and age. Invalidate clean RAM pages and pins.
4. Serve dirty spans from their slots, checking the expected CRC32C held
   in RAM. Fill intervening spans via the ordinary clean reader. Never
   substitute an older HDD page after a dirty read error. Pin or prefetch
   first drains the file. Dropping clean pages cannot discard staged writes.
5. The owner serializes requests and maintenance. A drain reads dirty
   pages of one inode in ascending file order, clips padding at EOF, and
   calls the existing extent publication path. Release slots only after
   successful publication. Until then GC relocates the prior HDD version
   under the existing ownership rules. A rename follows the inode. After
   successful unlink or replacement, free the removed inode's slots.
   A length-changing truncate drains first.

## Scheduling

The maintenance thread wakes every 25 ms at low pressure and every
1 ms under pressure. The pressure threshold is 50% for areas smaller
than 128 KiB and 75% otherwise. A foreground request observing pressure
wakes a sleeping low-pressure worker early. Each tick may drain one run even when
foreground requests keep arriving. Background GC still requires idle
time and yields under staging pressure. A foreground sync or capacity
wait can drain multiple runs. Timers are eligibility thresholds, with
no wall-clock completion guarantee. A foreground call can wait for
a slow run while the worker holds the filesystem mutex.

| Dirty occupancy | Eligible | Maximum consecutive bytes per worker pass |
|---|---|---:|
| Below pressure threshold | Oldest page at least 250 ms old | 64 KiB |
| At threshold but below 75% | Immediately | 256 KiB, reduced to 64 KiB after a drain took at least 10 ms |
| At least 75% | Immediately | 1 MiB |

The worker selects the oldest page and includes adjacent predecessors
within the budget. Explicit drains start at the lowest dirty address
and use a 1 MiB ceiling. Slot metadata and scratch I/O scale with page
count. A different inode always stops the run.

For a staging area of at least 128 KiB, a file whose allocated bytes
cover its size and enough append space for the pass outside the
reserve, a drain may bridge gaps of up to four pages. The selected span
must contain at least eight pages with at least 75% dirty coverage.
Read and verify the underlying range before overlaying all dirty slots.
A failed load leaves the entire batch pending. Count the extra clean
bytes separately in `filled`. At most one extra page is written for
every three dirty pages. This trades some HDD traffic for fewer extent
edits and sync waits.

## Adjacent appends and verification

The optional `--batch-appends` path buffers one inode's aligned EOF
appends in RAM. It accepts requests of at least 128 KiB and less than
1 MiB. At 1 MiB it publishes through the same HDD path as a single large
request. A nonmatching write first publishes the prior batch. When the
last request fills the batch and publication fails, only that request
is removed from the visible pending tail. A staged overwrite and an
append buffer never coexist on the same file. Reads can straddle the
published prefix and pending tail. Idle maintenance, truncate, removal,
rename, pin and prefetch also drain the append buffer. The per-request
durability build refuses this option.

The extent checksum on disk is unchanged. A writable mount derives
running CRC32C states at 4 KiB boundaries from a fully checked extent
or newly written data. Partial reads extend the trusted starting state
over the covering pages and compare the ending state. A suffix split
removes the original prefix contribution at every boundary using the
difference between extending two CRC states over equal zero-filled
pages. This includes padding beyond EOF. Newly created states are
discarded if the 64 MiB per-mount vector budget would be exceeded.
These extents fall back to full verification. Mount, GC and the
read-only checker continue to verify complete extents. Physical reads
still follow the RAID shard granularity.

Each successful sync records drain and final array barrier time as
separate totals and maxima. This includes orderly unmount. Application
latency can also include queueing behind an active worker. Independent
maxima need not occur in the same call.

## Format 3 writeback reservations

A queued update may need new tree records even without a change in
file size. Count eight slots per isolated dirty page and one slot per
page plus seven per contiguous RAM window. The seven cover the extra
retained mapping and proof records for the two edges and a possible
merge with its predecessor. Keep this budget across edits to other
files, including creation and rename. A publishing edit can spend only
the credit for the pages it drains. A failed publication preserves the
window and its credit for retry.

If another deferred update would exceed the available slot count,
drain prior updates and recheck. If it still does not fit, use the
ordinary synchronous edit so that actual allocation and recycling
determine whether to report ENOSPC.

Format 3 checks data headroom separately. With at least four zones,
leave one usable zone for evacuation and charge live data, the append
tail, dirty T1 pages and the incoming page range against the remainder.
Use zone capacity in bytes, excluding any padding between RAID5 zones.
On smaller volumes count already written bytes at the write pointers
and fund any clean gaps copied during packing from the remaining space.
If the request would exceed the budget, settle older writes first,
even for a direct write to another inode. Retry synchronously if the
request still cannot be buffered.

Before submitting a Format 3 data edit, check whether the new paths
would fit in the index after checkpointing its live state. Bound
the number of touched pages from the change count first. For tight
arenas, count shared paths and, if needed, evaluate the edit on copies
of the touched nodes. The test holds no pages and publishes no root.
It prevents an impossible batch from reaching completion after a
member write. A staged drain may halve its byte budget and retry only
on this pre-submission refusal. The unsubmitted suffix stays dirty.
If even one page cannot be published, return ENOSPC. A checkpoint
alone cannot increase the arena. After a clean refusal, the caller
can grow the arena and retry if there is space in the metadata suffix.
Growth itself requires a successful drain.

These checks do not guarantee successful writeback in the presence
of other resource limits or device errors. The on-disk encoding and
the meaning of a successful sync are unchanged.

## Failure contract

File and directory fsync, synchronized writes and orderly unmount drain
both the pending tail and staged data before the native array barrier. A successful sync must
remain recoverable from HDD alone. The per-request durability build
refuses staging. An unrelated internal array flush cannot acknowledge
a filesystem sync. Multiple staged requests may become one extent
transaction, or dirty pages can reach HDD in separate transactions.
A crash can lose unsynced data or preserve only part of it. Staging
does not promise crash atomicity across an unsynced write.

A failed scratch write fails that request. Missing or corrupt dirty bytes
fail the affected read or drain. A worker exception is latched for
subsequent foreground calls. Space, metadata and device errors can
surface during writeback or sync. An application must check sync errors.
Reopen with only the HDDs to recover the committed filesystem. A fresh
attachment cannot recover dirty bytes lost before successful sync.

See [tests](../../tests/fs/staging_test.cpp), [finite-zone GC](../../tests/fs/gc_test.cpp)
the [original hardware comparison](../shorafs-tiers.md) and the
[optimized retest](../shorafs-optimized.md).
