# Format 3 mount memory by file count

For offline inspection and export, the [bounded reader](shorafs-bounded.md)
trades repeated scans for a fixed number of retained inode anchors.
Measurements here cover ordinary mounts. See the
[Format 3 and 4 scale study](shorafs-scale.md) for larger runs,
operation costs and the [on-demand design](rfcs/0050-shorafs-namespace.md).

**Mount memory still grows with the namespace.** With 65,536 empty files
and one 4 KiB payload, writable mount retained 15.30 MiB of extra heap
for short names and 32.42 MiB for 255-byte names in the
[packed name page build](#packed-name-pages). The latter originally needed
73.47 MiB. This experiment isolates file
count from extent count. See the [extent study](shorafs-tree.md) for
the cost of adding mappings to one file.

## Retained heap at mount, MiB

Each row has one additional regular file containing the payload. The
directory column excludes the root. The columns compare
[the original loader](../benchmarks/results/s4-namespace-base.csv) with
[the reduced loader](../benchmarks/results/s4-namespace-tight.csv).
Each value is the heap immediately after mount minus the heap before
mount in the same process.

| Layout | Empty files | Directories | RO original | RO reduced | RW original | RW reduced |
|---|---:|---:|---:|---:|---:|---:|
| Baseline | 0 | 0 | 0.04 | 0.04 | 0.29 | 0.29 |
| Short | 1,024 | 0 | 0.41 | 0.41 | 0.66 | 0.66 |
| Long | 1,024 | 0 | 1.17 | 0.96 | 1.42 | 1.21 |
| Nested | 1,024 | 256 | 0.50 | 0.50 | 0.75 | 0.75 |
| Short | 8,192 | 0 | 3.04 | 3.04 | 3.29 | 3.29 |
| Long | 8,192 | 0 | 9.17 | 7.42 | 9.42 | 7.67 |
| Nested | 8,192 | 2,048 | 3.79 | 3.79 | 4.04 | 4.04 |
| Short | 32,768 | 0 | 12.06 | 12.05 | 12.30 | 12.30 |
| Long | 32,768 | 0 | 36.60 | 29.59 | 36.85 | 29.84 |
| Nested | 32,768 | 8,192 | 15.06 | 15.06 | 15.31 | 15.31 |
| Short | 65,536 | 0 | 24.05 | 24.05 | 24.30 | 24.30 |
| Long | 65,536 | 0 | 73.22 | 59.17 | 73.47 | 59.42 |
| Nested | 65,536 | 16,384 | 30.08 | 30.06 | 30.34 | 30.31 |

Subtracting the fixed baseline in the largest RW rows gives about
384 bytes per short entry, including directories, and 946 bytes per
long entry in this build. These are empirical averages on one ABI.
RW also initializes the write history and file cache. The benchmark's RO
rows use `mode::check` and include a full payload check. Ordinary read-only
and writable mounts verify the payload on access.

The [loader](../src/fs/format.cpp) retains an inode for every live record.
Both loaders above duplicated the name in the parent/name key. Each
inode owns a vector of attribute and continuation slots. The reduced
loader reserves the name length from the one-byte field once, avoiding
excess string capacity after decoding multiple continuation records.
Its temporary connectivity set records only directories. A parent has
to exist and be a directory before it can end a walk. Cycle detection,
name uniqueness, slot ownership, padding, checksums and all extent
checks still run. The encoding and namespace capacity are unchanged.

## One name per inode

The [third run](../benchmarks/results/s4-namespace-shared.csv) uses
the reduced loader with a directory index referencing the file in
the inode map. The name can change its storage when a write publishes
updated file information. The file object stays at the same address.
Comparisons borrow the characters only while comparing keys. Lookup
and directory enumeration copy the visible result for the caller.

Create prepares both nodes before publication. A successful rename
removes the target key before releasing the victim, extracts the
source key, changes its parent and name, and inserts the original
node again. Failure before publication leaves the directory index
unchanged. Format 2 and 3 regressions cover replacement, writes,
truncation, name reuse, earlier directory snapshots and simulated
cache loss on both sides of sync.

| Shape at 65,536 empty files | RO MiB | RW MiB | RW savings from reduced loader |
|---|---:|---:|---:|
| Short | 21.08 | 21.34 | 12.21% |
| Long | 39.26 | 39.51 | 33.51% |
| Nested | 26.38 | 26.64 | 12.13% |

The same GCC procedure recompiled all filesystem objects with the new
private index type. All 26 combinations retained their on-disk slot
and page counts. Run the [archive checks](../benchmarks/test_shorafs_namespace.py)
with `python3 -m unittest discover -s benchmarks -p test_shorafs_namespace.py`.

## Inline name record addresses

The [fourth run](../benchmarks/results/s4-namespace-slots.csv) moves
the addresses of the attribute and continuation records into the
inode. There are 22 name bytes in the base record, up to 47 more in
each continuation, and a one-byte total length. Five addresses cover
the maximum 255 bytes. A sixth address holds the Format 3 attribute
record. Older formats keep this field empty. Upgrading now sets this
address without shifting the continuations or allocating a new vector.

| Shape at 65,536 empty files | RO MiB | RW MiB | RW savings from shared index | RW savings from original |
|---|---:|---:|---:|---:|
| Short | 19.07 | 19.32 | 9.47% | 20.52% |
| Long | 36.24 | 36.49 | 7.65% | 50.34% |
| Nested | 23.90 | 24.15 | 9.33% | 20.40% |

The same GCC rebuild retained the page and slot counts in all 26
cases. Each of the 24 populated cases used less heap. The two
payload-only baselines differed by at most 96 bytes. The migration
tests exercise both sides of every continuation boundary, replacement
and reuse under a fixed metadata budget. Cut tests interrupt the
upgrade with a 255-byte name and check recovery and retry.

## Checking parent chains

The current loader marks each inode as unseen, visiting or connected
during validation. It follows parents iteratively until it finds the
root or a connected directory. A second walk marks just that prefix as
connected. Each newly visited edge is checked for directory type before
reusing a suffix. A visiting node on the same chain means a cycle.
Validation needs constant additional stack space and one state byte
per resident inode. It no longer builds a separate set of connected
directories or a vector as deep as the current path. No marks go to disk.

The [16 runs](../benchmarks/results/s4-namespace-parents.zip) use the
previous GCC build with inline addresses as the control and rebuild the
filesystem with the new walk. In each series, logical CPU 19 ran the
control and new programs in ABBA BAAB order. Each cell below is the
median of four processes with 65,536 empty files under 16,384 directories.
RSS growth is the difference between the readings just before and just
after mount. It depends on allocator reuse. Retained heap changed by at
most 1,088 bytes across all shapes and sizes. The 416 cases kept their
expected slots, used pages, payload verification and access mode.

| Series | Access | RSS growth, KiB, control → new | Wall time, ms, control → new |
|---|---|---:|---:|
| paired | RO | 11,500 → 10,946 | 114.68 → 127.74 |
| paired | RW | 11,760 → 11,242 | 110.56 → 119.76 |
| replicate | RO | 11,422 → 10,948 | 110.90 → 96.72 |
| replicate | RW | 11,746 → 11,248 | 106.11 → 99.60 |

Other processes used CPU and swap on this host. The two series disagree
on the direction of the timing change. The reason for the new walk is
its space bound. A regression moves two early files under a newer chain
of 2,048 directories and checks both cold access modes. Faults with
valid record checksums cover a missing parent, a regular file used as a
parent and cycles of different lengths.

## Packed name pages

The [name index](../src/fs/names.cpp) stores up to 127 pointers in
each sorted leaf. A balanced tree routes a parent/name key to the
first leaf whose largest key covers it. On this ABI each leaf uses
1 KiB plus its tree links and allocator overhead. Creating a file
prepares the inode node and any split before publication. Renaming
reserves one leaf even when the destination currently has space,
because removing the source or victim can change its destination.
A failed publication drops the preparation. After success the code
can detach, split and reinsert leaves without allocating. Sparse
adjacent leaves merge with space for new insertions.

The [directory cursor](shorafs-directory.md) records a stable file
pointer every 64 children. No leaf iterator survives an edit.
The inode owns the name bytes. A Format 3 inode holds its tree root
and never allocates the legacy extent map. Formats 1 and 2 allocate
that map on demand. Migration releases it after the new root commits.
Neither change alters the durable format or the duplicate-name check.

| Shape at 65,536 empty files | RW control MiB | RW packed leaves MiB | RW with lazy legacy map MiB | RW savings | Final RO MiB |
|---|---:|---:|---:|---:|---:|
| Short | 19.32 | 17.30 | 15.30 | 20.78% | 15.05 |
| Long | 36.49 | 34.44 | 32.42 | 11.15% | 32.17 |
| Nested | 24.15 | 21.61 | 19.11 | 20.86% | 18.86 |

The [control](../benchmarks/results/s4-name-pages-base.csv),
[packed leaves](../benchmarks/results/s4-name-pages-names.csv) and
[combined build](../benchmarks/results/s4-name-pages-memory.csv)
used the same Clang 18 release setup and the procedure below. Each
file contains 26 cases. The sample with only the payload cost up to
1,136 bytes more. All 24 populated cases used less retained heap
in each successive build. The nested case has 16,384 extra directory
inodes. The [replay](../benchmarks/test_shorafs_namespace.py)
checks page counts, ownership counts and payload verification. Timings
are single observations on a busy host. The [cursor test](../tests/fs/directory_test.cpp)
also compares 1,500 mixed moves and creates per format to an independent
map, deletes the children and replays the original directory cookies.

## Reproduction and interpretation

Use the [benchmark](../benchmarks/shorafs-namespace.cpp) and
[fixture](../tests/support/fs_namespace.hpp) on Linux with glibc 2.33
or later and procfs. The recorded pair used GCC 13.3, libstdc++, glibc
2.39 and x86-64. Both builds used the d1de4dfa1 release library. The
reduced build replaced its format.cpp object. The benchmark and
replacement were compiled at -O2. Times are individual observations
on a shared host. Use these rows for memory comparisons only.

```sh
xmake f -m release --benchmarks=y --tests=y
xmake -b shora_fs_namespace
xmake -b shora_tests
xmake run shora_tests 'shoraFS extent tree'
MALLOC_ARENA_MAX=1 build/linux/x86_64/release/shora_fs_namespace > namespace.csv
```

Each case formats four sparse v9 RAID10 members, 12 physical zones per
member, 8 logical zones of 4 MiB, a 64 KiB stripe unit and 24,576 arena
pages. A short file is named f followed by its decimal index. Long
names fill 255 bytes and differ in the suffix. Nested files repeat the
same 32 names under separate eight-directory chains. The builder syncs,
checkpoints, closes and drops volatile adapters. Both modes start from
the same durable state with 64 decoded index pages allowed and native
stripe caching disabled. Every sample checks all names by listing and
lookup, inode identity, parent, type, size, allocated bytes, ownership,
permissions, all three timestamps and all file contents.

* `media` and `assembled` bracket native assembly. A fresh child then
  inherits that assembled array with synchronous I/O. Its `before` and
  `mounted` samples bracket only the filesystem constructor. Separate
  children keep the builder and assembly high-water marks out of mount.
  The final `verified` sample includes a complete directory walk and
  content reads. Rows are emitted only after successful verification.
* Heap columns report glibc mallinfo2 allocated and mapped bytes.
  Simulation event strings are released at the boundaries. The raw
  post-mount heap and event count are also reported. In these runs the
  constructor generated no simulator trace entries. The prior heap
  includes the simulated media, reference manifest and assembled array.
  The difference can include changes to native cache occupancy.
* RSS and process high-water marks use VmRSS and VmHWM in KiB. These
  kernel counters can be approximate. The allocator can reuse resident
  pages, so an RSS increase can be much smaller than the allocation.
  For 65,536 short files, RW mount raised the process peak by 27.39 MiB
  originally and 24.58 MiB after the change. Enumerating and verifying
  that directory raised the latter peak by another 20.92 MiB. The
  benchmark calls the library directly. FUSE now uses [paged directory
  views](shorafs-directory.md) to preserve offsets across renames.
* The object counts include the payload file. Each non-root inode has
  one name entry. Short names use two slots and 255-byte names use
  seven. The payload adds a single extent. All runs used a 1 KiB
  overlap bitmap. No physical drives or full-capacity acceptance tests
  are involved.

## A path to bounded namespace memory

A future implementation could keep the current slot chain authoritative
and build two disposable paged indexes during the existing validated
mount walk. Map inode number to slot and parent/name to inode. Budget the
decoded pages and dirty overlay in bytes. Store excess pages in optional
private scratch, with checked pages and roots bound to the validated
mount and transaction. An unavailable or untrusted index must fall back
to scanning the committed chain, including for negative lookups. A cache
miss alone can never establish that a name is free.

First introduce cursors for lookup, predecessor and successor, directory
iteration and GC scans. Test them against the current maps. Then replace
resident inodes with checked slot reads and a bounded cache. Pin only
the current edit. Prepare derived updates before publication, switch
them after success and discard stale roots on failure. Rebuild after
restart. Preserve bounded parent-chain validation and keep
the independent final GC scan before zone reset. Preserve existing
slot ownership and physical overlap checks.

The FUSE cursor shares unchanged views and saves pages before edits.
A pinned view can still accumulate a full set of old names. The C++
list API materializes all children. Neither the namespace nor directory
enumeration has a fixed memory budget.
