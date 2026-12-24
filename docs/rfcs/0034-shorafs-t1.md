# RFC 0034 · shoraFS on Linux HM-SMR with optional Optane staging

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
   the area. Size, rather than a sequentiality predictor, classifies each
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
5. The owner serializes requests and maintenance. A drain reads adjacent
   pages of one inode in ascending file order, clips padding at EOF, and
   calls the existing extent publication path. Release slots only after
   successful publication. Until then GC relocates the prior HDD version
   under the existing ownership rules. A rename follows the inode. After
   successful unlink or replacement, free the removed inode's slots.
   A length-changing truncate drains first.

## Scheduling

The maintenance thread wakes every 25 ms at low pressure and every
1 ms at half capacity or above. Each tick may drain one run even when
foreground requests keep arriving. Background GC still requires idle
time and yields under staging pressure. A foreground sync or capacity
wait can drain multiple runs. Timers are eligibility thresholds, with
no wall-clock completion guarantee. A foreground call can wait for
a slow run while the worker holds the filesystem mutex.

| Dirty occupancy | Eligible | Maximum consecutive bytes per worker pass |
|---|---|---:|
| Below 50% | Oldest page at least 250 ms old | 64 KiB |
| 50% to below 75% | Immediately | 256 KiB, reduced to 64 KiB after a drain took at least 10 ms |
| At least 75% | Immediately | 1 MiB |

The first address is selected by age. A gap or a different inode stops
the run. Explicit drains start at the lowest dirty address and use a
1 MiB ceiling. Slot metadata and scratch I/O scale with page count.

## Failure contract

File and directory fsync, synchronized writes and orderly unmount drain
all staged data before the native array barrier. A successful sync must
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
and the [hardware comparison](../shorafs-tiers.md).
