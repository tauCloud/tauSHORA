# shoraFS extent tree measurements

[Format 3](rfcs/0041-shorafs-format3.md) retains an extent root per file
and reads AVL nodes through the native paged index. On writable mount it
checks every reachable metadata record, including CRC checkpoints, then
verifies file bytes on access. The read-only checker also reads every live
data extent. A 4 KiB lookup inside a new large extent checks the enclosing
64 KiB interval. Migrated records with only a full CRC can require up to
1 MiB until split or extended.

[Grouping large appends](shorafs-append-groups.md) describes the optional
Format 3 pipeline window, including its latency cost and recovery checks.
For scattered 4 KiB overwrites, the [packed edit cache](shorafs-t1-service.md)
can reuse decoded ancestors inside one publication.

## Reproduce

Run the [benchmark](../benchmarks/shorafs-tree.cpp) on a Linux host.

```sh
xmake f -m release --benchmarks=y
xmake build shora_fs_tree
xmake run shora_fs_tree
```

The [sample CSV](../benchmarks/results/s4-shorafs-tree.csv) uses GCC 13.3
with `-O3 -DNDEBUG` on a simulated two-member mirror. The six logical
8 MiB zones provide 48 MiB of capacity with 4 KiB blocks, 64 KiB stripes
and a 384-page metadata arena. Dense writes use 1 MiB requests. Sparse
files contain one 4 KiB page per TiB. The largest sparse file therefore
holds only 16 MiB of data despite its roughly 4 PiB logical span. Array
format v8 still limits the physical volume size.

Each case starts with a fresh filesystem, writes and syncs one file,
and takes an array checkpoint. The `synced_tail` cases overwrite the final
page and sync again before discarding volatile state. Both the initial
file size and the final page contents are checked after restart. The
benchmark issues 128 deterministic 4 KiB probes to allocated pages with
the file cache disabled. The underlying array and index caches remain
active. The simulated devices count actual member read bytes separately
for array assembly, writable mount and the probes. The final tail
verification and extent count walk occur outside those measurements.

## Results

| Checkpointed file | Format | Extents | Mount heap delta (KiB) | Member bytes read by mount | Member bytes read by probes |
|---|---:|---:|---:|---:|---:|
| 32 MiB dense | 2 | 32 | 13,472 | 33,554,432 | 8,388,608 |
| 32 MiB dense | 3 | 4 | 256 | 0 | 8,388,608 |
| 1,024 sparse pages | 2 | 1,024 | 4,449 | 4,194,304 | 1,769,472 |
| 1,024 sparse pages | 3 | 1,024 | 256 | 0 | 1,835,008 |
| 4,096 sparse pages | 2 | 4,096 | 13,189 | 17,321,984 | 6,029,312 |
| 4,096 sparse pages | 3 | 4,096 | 256 | 552,960 | 7,213,056 |

Assembly read 4,337,664 member bytes for either checkpointed 32 MiB
file. The same files with a synced tail required 4,378,624 bytes for
format 2 and 4,386,816 for format 3. Zero additional member traffic on
mount means the needed metadata was already in the native cache. The
4,096-page sparse example exceeded that cache and required 540 KiB of
metadata reads during format 3 mount.

The sparse tree reached height 13 at 4,096 extents. Its 128 probes
decoded 1,405 nodes and issued about 20% more member read traffic than
format 2. The extra lookups trade foreground work for lower mount memory.
Host time in the CSV includes simulator and allocator costs. It cannot
predict HC620 latency or Optane performance.

`heap_delta_bytes` samples glibc `mallinfo2` allocated and mapped bytes
before and after mount, including any retained array cache allocations.
`rss_delta_kib` samples Linux process RSS. Allocator reuse often makes the
RSS delta zero. Both are snapshots and omit transient peaks. Unavailable
counters report zero. Physical overlap checking used 1,536 bytes of
bitmap scratch here and caps each 256 GiB window at 8 MiB. The slot
bitmap, namespace, native page cache and transaction overlays have
separate costs.

## Physical overlap on large volumes

During mount, the [structural scan](../src/fs/tree.cpp) checks the
generation, alignment, bounds and write pointer of every extent. Each
validated extent lies entirely in one logical zone. Its physical range
is measured in whole 4 KiB pages, including the last page's padding.
The scan claims the first occupied 256 GiB address window in a bitmap.
All inodes share that bitmap.

For a larger address space, the scan also keeps one exclusive end
position per zone. When the next range starts at or beyond that end,
it cannot overlap any earlier range in that zone. A lower start makes
the zone inconclusive for the remainder of the scan. A later ascending
range cannot clear this condition. Each additional window intersecting
such a zone gets an exact bitmap pass over **all** owners. Clipping to
the current window includes extents crossing its boundary on both passes.
This accepts legitimate out-of-order placement and rejects aliases.

The scan reuses one bitmap of at most 8 MiB. The temporary end positions
take eight bytes per zone, or 413,024 bytes on the 51,628-zone RAID10
volume. Both allocations are released before directory validation.
Disorder throughout the volume can still require one walk per occupied
window. The checker's payload reads, slot ownership and metadata checks
are unchanged.

The [sparse comparison](../benchmarks/shorafs-v9-perf.cpp) uses four
simulated HC620-sized RAID10 members. It writes a single native stripe
to zone `512 * i + 3` in each of 96 windows. The filesystem then appends
eight 4 KiB extents to that tail. Holes of 4 KiB keep the mappings
distinct. The second fixture writes the eight extents of the last
window in reverse file-offset order. Only 3 MiB of file data is live.

| Physical ordering | Previous tree visits | Current tree visits | Current metadata slot loads | Extra walks |
|---|---:|---:|---:|---:|
| Ascending within each zone | 73,728 | 768 | 768 | 0 |
| Reversed in the last window | 73,728 | 1,536 | 1,280 | 1 |

Both the [control](../benchmarks/results/s4-overlap-windows-base.csv)
and [current build](../benchmarks/results/s4-overlap-windows.csv) opened
each fixture in writable, checking and bounded checking modes. Each
recovered the entire 6,287,360-byte file, including holes. Counts in
the table are per open, before the final file comparison. The control
always walked the tree once per occupied window. Slot loads can hit
the native metadata cache. These counts do not measure physical I/O
or predict the duration of the [four-drive reassembly](s6-full-v9.md).

The [multi-file regression](../tests/fs/v9_test.cpp) puts the first
bitmap in window 1 and three other owners in window 0. It checks both
ascending and shuffled addresses. A redirected extent still has the
right data, generation and slot CRC. All three access modes must reject
its overlap. A separate case covers aliases in the first occupied
window at a high LBA on four layouts.

```sh
xmake run shora_fs_v9_perf --overlap
xmake run shora_tests 'shoraFS v9'
python3 -m unittest discover -s benchmarks -p test_shorafs_namespace.py
```

## Cost of a warm extent walk

The [walk benchmark](../benchmarks/shorafs-tree-walk.cpp) times repeated
enumeration of a resident tree. Enable the benchmark targets and run
`xmake run shora_fs_tree_walk`. It fills a 2 GiB Format 3 file on sparse
RAID10 v9 members, issues 32,768 random 4 KiB updates with a sync after
every 1,024, checkpoints and warms the tree once. Each fresh process
checks the node count and absence of additional radix page reads during
18 walks. The [CSV](../benchmarks/results/s6-slot-pair.csv) records two
processes per version in single, pair, pair, single order. The standalone
GCC release experiment used `20579fd` and the same build with paired
slot lookup. CPU time is the process CPU clock. Both times are medians
over 36 walks per version.

| Lookup | Nodes per walk | Radix cache hits | Radix page reads | CPU ms | Wall ms |
|---|---:|---:|---:|---:|---:|
| One path per half | 61,794 | 494,352 | 0 | 78.020 | 77.709 |
| One path per slot | 61,794 | 247,176 | 0 | 58.384 | 58.704 |

CPU time fell 25.17% in this isolated traversal. Physical I/O,
relocation and sync are excluded. A [95% occupancy workload](s6-realzone.md)
exercises those paths. The [index tests](../tests/meta/paged_index_deferred_test.cpp)
cover missing halves, leaf and key limits and outstanding checkpoints.
The [tree tests](../tests/fs/tree_test.cpp) also damage each half while
preserving the entry count.

On top of `ba4ba2f`, both [hot](../benchmarks/results/s6-realzone-pair-hot.csv)
and [uniform](../benchmarks/results/s6-realzone-pair-uniform.csv)
traces matched the earlier run in all 45 non-time, non-memory fields
per batch. Both passed [cache-free verification](../benchmarks/results/s6-realzone-pair.txt).
With concurrent builds the longest sync reached 2,175 ms and 2,049 ms
respectively. The faster isolated lookup does not establish a latency
improvement under contention.

### Avoiding copies during a radix descent

The [follow-up experiment](../benchmarks/results/s6-slot-reference.csv)
uses the same 61,794-extent walk with a Clang 18 release build. The
baseline is `1b4136b`. A lookup now reads each checked cache node
in place while holding the index mutex. It copies out the selected
child reference before accessing another page. The last lookup returns
the payload by value. Even a one-page cache can evict the previous
level on the next access. Recursive updates still copy their nodes,
and strict scrub still reads every member. The assembled 64-byte
slot uses a fixed buffer and validates its address and checksum.

Four paired trials alternated which build ran first, pinned to the
same CPU with one allocator arena. Each process performed 18 walks.
The median of 72 walks per build went from 64.005 to 43.905 ms of
process CPU time (31.4% lower). The wall medians were 63.955 and
43.770 ms. Each walk had 247,176 radix cache hits and zero page I/O.
This comparison measures a warm in-process traversal on a shared host.
Keep it separate from the earlier GCC run and physical device measurements.

### Reducing work per visited node

The [warm walk comparison](../benchmarks/results/s6-audit-walk.csv)
starts from `eb4aa4a` and uses the same 2 GiB benchmark. Each warm walk
read all 61,794 mapping slots, recorded 247,176 radix-cache hits and
required zero radix page reads. GCC 13.3 built each variant with
`-std=c++20 -O2` and libstdc++ on x86-64 Linux. Six independent processes
ran on one pinned CPU in A, B, C, C, B, A order with one allocator arena.
Times are medians of 36 walks per variant.

| Variant | CPU ms | Wall ms | Scalar allocations per walk |
|---|---:|---:|---:|
| A. Baseline | 53.186 | 53.073 | 4,819,932 |
| B. Construct literal diagnostics on failure | 18.738 | 18.811 | 0 |
| C. B plus inline checked mapping reads | 14.891 | 14.938 | 0 |

The separate allocation measurement counted calls to scalar `operator new`
on the calling thread using GNU ld's `--wrap=_Znwm`. It reset the counters
immediately before each `extent_count` and sampled them immediately afterward.
All 18 walks per variant agreed. The baseline requested 92,938,176 bytes
per walk in short-lived allocations, including the diagnostic for every
checked byte. The timing builds omitted the wrapper.

B keeps the dynamic-string overload of `require`. A character-array
overload constructs the same exception on failure without allocating a
string on success. C decodes the fixed-size mapping with the existing
little-endian `byte_reader` and propagates errors through `value_or_throw`.
Slot CRC, owner, padding, field bounds, traversal depth and the original
transaction boundary still apply. GC discovery and the final live-sector
audit traverse the tree independently before a reset. The 72.0% decrease
in CPU time measures traversal with resident radix pages. Device waits,
GC copy costs and foreground stalls under sustained writes need separate
measurements.

## Recovery coverage

[Tree tests](../tests/fs/tree_test.cpp) check large extent GC, sparse
rotations and deletion, slot exhaustion and retry, and corruption with
recomputed outer CRCs. Four simulated 512-byte-sector members exercise
RAID0, RAID10, RAID5 and RAID6 across zone boundaries and at the signed
64-bit file size limit. Each redundant layout reopens with a member
missing. The remaining fixtures use 4 KiB sectors.

Packed writes retain gaps at their original
addresses and re-read the current tree after any placement-time GC.
Each packed publication is limited to 64 dirty ranges, 4 MiB of data
and 256 old extent records. Split boundaries in the same source interval
share a checked read.

The two split scenarios each exercised 20 persistence events with four
fault kinds and three pending-write persistence policies. Across 480
software recovery checks, interrupted publications exposed an old or
new complete file. After sync only the new contents were accepted.
The packed case reopened without its staging device. Physical power loss
and hardware performance are separate acceptance tests.

[Per-walk leaf reuse](shorafs-extent-scan.md) reduces repeated radix lookups and measures both GC discovery and the pre-reset audit.
