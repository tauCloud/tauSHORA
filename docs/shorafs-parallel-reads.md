# Overlapping random reads on shoraFS

On writable Format 3 and 4 mounts, use `--parallel-reads --request-stats`
to try a native cache fill on each eligible 4 KiB miss. This selects
32 workers. Each fill occupies one callback, so an explicit `--workers 4`
still limits overlap to four callbacks.

With multiple workers and no policy flag, only queued requests try a
fill on ordinary mounts. An isolated read takes the guard once. Use
`--no-parallel-reads` for a serialized control. Overlap requires cache
and in-flight budgets large enough for the shards covering the interval
and no FUSE `--read-ahead`. [Log mounts](#write-log-mounts) also unlock
on the first miss.

A demand of up to 64 KiB retains partial shards on the normal LRU
and full shards at the eviction end, including after a hint. On ordinary
mounts `--retain-read-hints` requires explicit `--parallel-reads`
and also retains a full-shard hint consumed by a larger demand.
The unmount report includes `retain_read_hints: 1` only for this flag.

## What can overlap

For an aligned 4 KiB read on an ordinary mount, the daemon checks the
current inode, extent and checksum interval under the filesystem guard.
It skips holes, partial final pages, dirty staging entries, a pending
append on the same inode, potential file-cache hits (including pins and
tier entries) and intervals extending past sealed data. Native recovery,
missing members and insufficient cache budget also limit eligibility.
A miss on the ordinary native read path can still reconstruct data.

After dropping the guard the worker claims missing shards together.
It rechecks the volume mapping, membership epoch, zone generation,
physical band and stripe bounds. It pins the band, charges the full
shard sizes, issues one batch and checks each shard CRC. There
are 128 shared slots. A worker finishes its own fills before waiting
on any shared keys, without a filesystem lock, array operation or band
pin. Errors also wake waiters. A full table or exhausted budget can
skip the fill.

The thread backend grows to eight concurrent reads per capable zoned
device, subject to engine depth. A write, flush or zone operation waits
for earlier reads and excludes later reads until it finishes.

No inode reference, open handle or cache entry is carried across the
unlocked interval. The fill returns no file data. After reacquiring the
guard, the callback resolves the file again and uses the ordinary read
path, including current overlays, checksum proofs, access timestamps and
error handling. A changed mapping, failed fill or eviction can cost an
additional read. A hint that found a cached shard can also waste a
second admission. Small hot workloads can slow down.

Format 4 uses the live extent tree for these reads. Historical point
and keep reads stay under the guard for version selection, undo and
loss checks. They never use a live mapping as a substitute. Large
reads and reads through the frontend window also keep the guard.

## Write-log mounts

On writable Format 3 with `--write-log`, the first cold 4 KiB read
also releases the guard so a following sync can commit. The default
and `--parallel-reads` use the same policy. `--no-parallel-reads` keeps
the guard. File-cache hits, dirty pages, holes and bytes beyond the
base file need no base data fill. An unaligned request can touch two pages.
A packed checksum interval can span several shards.

On either writable or read-only log mounts a whole aligned inline
page can hold an immutable image across unlock. On a miss the callback
reads the aligned log range and tries the other leg on error or CRC
mismatch. After reacquiring the guard it checks the current mapping,
LSN and absolute byte position before accepting either data or failure.
A stale result falls back to the current view. The reply copies from
the held image outside the guard.

The daemon probes the live extent path, the file proof chain and the
native checksums under the guard. On a missing clean page it saves the
member handles, address, generation, CRC and radix path. The callback
drops the guard and all index locks, reads 4 KiB and checks the CRC.
A 128-entry table lets concurrent misses share a read. Collisions only
lose sharing. No waiter holds the guard or depends on the first callback
running its hint.

After each page the callback takes the guard and starts again from the
visible inode. Only a matching reference reached from the current root
can admit the page. Normal decoding checks the incarnation, index, slot,
generation, CRC, level and prefix. The installer can retire a temporary
reader and reuse the slot during I/O. After 16 metadata rounds or a failed
hint the guarded read makes progress. The library needs the request mutex
registered with `enable_pipeline` for these retries.

Once the checksums are resident the daemon freezes them and pins the
physical band through unlocked data I/O. Both readers share the verified
shard cache and scan cursors. A warm point skips native read-ahead.
Sequential reads still train the forward window.

The default limits are 8,192 native checksum pages from assembly and
131,072 file index pages from filesystem open. On four-member RAID10
with 64 KiB units, a 64-key leaf covers 8 MiB. A dense 32 GiB file needs
4,096 leaves plus ancestors, about 15 MiB decoded. At the [measured
cost per page](shorafs-v9-index-cache.md#memory-and-lookup-cost) the
limits correspond to about 29 and 468 MiB. Both grow on demand. Temporary readers
share immutable images and can cache additional misses independently.

Full checksum coverage would cost about 476 MiB per TiB of dense data.
Keep the limits independent of volume size. Use `--index-cache-pages N`
to set both limits to N, up to 65,536 per tree. A small value also evicts
file mappings and proofs. A hint holds one pending page per path plus
member handles. An unaligned request can prepare two paths.

With parallel reads enabled, logged read callbacks of at least 128 KiB
queue in arrival order among themselves. A reader finishing a synchronous
refill can otherwise retake the guard ahead of older reads. An explicit
`--fair-requests` or `--adaptive-requests` still selects the shared queue.

Only the guarded read supplies bytes. It resolves the current inode,
EOF, holes and logged pages again, including edits made during installation.
A sealed cache hit requires the current zone, generation, band, stripe,
shard and expected CRC. The file proof still has to pass. A stale or
failed fill can leave a guarded demand miss. The log commit, checkpoint
verification and recovery rules are unchanged.

## Timed logged reads

With `--benchmarks=y`, build `xmake -P . -j 4 shora_fs_logged_reads`
and run `"$bin/shora_fs_logged_reads"`. The [probe](../benchmarks/shorafs-logged-reads.cpp)
reopens the same installed 32 GiB Format 3 file on four HC620 simulators
with 64 KiB RAID10 units and 130 logical zones. Stage has 8,192 pages per
index. Log has one 4 GiB leg. Before each random run it reads one shard per
checksum leaf, then times distinct other shards. Setup and FUSE are excluded.

Each drive serializes conventional and zoned reads together at 250 MiB/s
with 0.1 ms per command and 10 ms per discontinuity or region switch.
The [shared model](../benchmarks/log-timing.hpp) charges 14 ms per
flush. No flush occurs during these reads.
The model omits drive reordering. One run gave the following counts.

| 4 KiB job | IOPS | 64 KiB data reads | 4 KiB checksum reads | Peak outstanding data reads |
|---|---:|---:|---:|---:|
| Depth 1, old log | 41.89 | 128 | 162 | 1 |
| Depth 1, log | 93.64 | 128 | 0 | 1 |
| Depth 1, stage | 93.52 | 128 | 0 | 1 |
| Depth 32, old log | 74.11 | 512 | 518 | 3 |
| Depth 32, log | 368.98 | 512 | 0 | 30 |
| Depth 32, stage | 368.92 | 512 | 0 | 30 |

At depth 32 the logged data reads split 123, 133, 122 and 134.
Previously assembly kept 64 pages. Raising the limit to 512 after the
walk left most pages on disk. Holding the first checksum read blocked
the guard.

The 1 GiB scan used 1 MiB requests at depth 16. The old log took 133
checksum reads. The new run took none. With ordinary admission the slowest
request spent 1,864 of 1,867 ms waiting for the guard. FIFO reduced the
maximum to 92 ms at 517 MiB/s, down from 549 (stage 530). Both mirrors
participated in 520 data reads with 84 seeks. Synchronous refills still
hold the guard. Combined drive service was 4.99 seconds over 1.98 seconds,
63% utilization. Host load and request order affect these timings.

### Working sets larger than the cache

`--cold` caps the checksum tree at 256 pages for 4,096 leaves. `--both`
also caps the file tree at 256. The same caps apply to stage and to both
earlier log builds before warmup. Each request read one 64 KiB shard.
The last two columns count additional 4 KiB commands for 512 requests.

| Probe | Mode | Depth 1 IOPS | Depth 32 IOPS | Checksum | Other metadata |
|---|---|---:|---:|---:|---:|
| `--cold` | Original log | 40.13 | 69.90 | 562 | 0 |
| | Cache-only change | 39.99 | 71.56 | 559 | 0 |
| | Unlocked misses | 40.30 | 182.60 | 557 | 0 |
| | Stage | 40.57 | 70.91 | 562 | 0 |
| `--both` | Original log | 15.28 | 16.58 | 569 | 2,295 |
| | Cache-only change | 15.25 | 15.84 | 560 | 2,472 |
| | Unlocked misses | 15.27 | 65.46 | 560 | 1,637 |
| | Stage | 15.52 | 17.14 | 562 | 2,432 |

One seek per command gives 10.35 ms for data and 10.116 ms for a page.
Four drives allow 195.45 pairs/s. With `--cold` the log reached 93% of
that rate. Peak outstanding metadata reads rose from 1 to 28, with 32
total reads outstanding. None of the 557 pages needed guarded demand.
With `--both` there were 5.29 commands per request. One of 2,197 metadata
reads ran under the outer guard. Total drive service was 27.52 seconds
in 7.82 seconds elapsed, 88% utilization. File index misses can dominate
even with parallel I/O.

## Checking the result

On clean unmount, `parallel_reads` records the enabled policy.
[`request_read_hints`](shorafs-request-stats.md) counts attempts. For the
slowest callback, add its two admissions' combined wait and hold times
to the hint time. fio also includes delays outside the daemon.
Keep the worker count, request size, queue policy and cache state fixed
for paired runs.

Run `python3 tests/integration/shorafs-reads.py "$bin"` with the
release binary directory. Add `--dispatch` for libfuse over pipes.
The test compares automatic, disabled and forced hints on both formats.
Add `--logged` for a mirrored Format 3 log. The packet test holds a member
read across an `O_DSYNC` overwrite and checks replay after daemon loss.
The mounted test races direct readers with writes and truncate, then
checks collection and a cold remount. Combine `--logged --scans raid10`
for 160 direct page reads in 80 shards of a 640 MiB file at depths 1
and 32, then a 1 MiB scan at depth 16. This uses 16 pages per index.
With `--dispatch` it also holds a metadata read across another read,
an unrelated `O_DSYNC` overwrite, fsync and a conflicting overwrite.

Run `"$bin/shora_tests" "write log reads"` for the
[simulator](../tests/fs/logged_reads_test.cpp).
On remount the test holds the first device read and requires a data
command with the guard free. With a small cache it holds eight checksum
reads per member across writes, sync, installation and truncate. Separate
races cover GC and reuse of a file index slot. With the default limits
and 32 workers it holds 28 data calls before any complete.
The 32 cold points take 32 commands and 2 MiB. The 16 adjacent pairs
take 16 commands and 1 MiB.
The [reordered scan](shorafs-read-sequence.md) already used both copies.
With 1 MiB requests at depth 16 the test read 256 MiB in 140
commands, split 37, 37, 33 and 33 across the four members.

The test holds a member read across 32 individually synced 4 KiB
overwrites. With 512-byte frames they issued 194 writes (368,640 bytes,
190 FUA) and two flushes across two log legs. Only the first body included
a segment header. No foreground write needed HDD I/O.

The test also covers shifted long runs and short runs crossing two
shards, including the next page of each interval.

Run `shora_fs_parallel_reads --queues` for 256 cold page reads on four
simulated RAID10 members with 64 KiB units and 8 ms per command. The
staged file uses 48 MiB of data written in 1 MiB requests. A 4 KiB
prefix shifts the sequential file or the separate 64 KiB runs.
`--serial` queues the same calls but services one at a time per member.
Peaks count outstanding member calls. The baseline used four workers.

| Layout | Commands per page, before → after | Peak at depth 1, before → after | Peak at depth 32, before / after with 4 workers / after with 32 |
|---|---:|---:|---:|
| Aligned | 1 → 1 | 1 → 1 | 4 / 4 / 32 |
| Shifted | 2 → 1 | 2 → 1 | 2 / 4 / 32 |
| Short crossing runs | 2 → 2 | 2 → 2 | 2 / 8 / 32 |

At depth 32 on the shifted file, 4, 8, 16 and 32 workers gave 448,
875, 1575 and 2910 reads/s with independent delays. With serial service
the medians were 433, 479, 475 and 479 reads/s. P99 rose from 76 ms at
8 workers to 124 ms at 32 with serial service. These are medians of
three simulator runs. Neither model predicts seek scheduling on a drive.

The [unit cases](../tests/fs/read_hint_test.cpp) cover overlays, damaged
shards, a rejected file proof, maintenance and GC races, and coalesced
readers during success, errors and shutdown. The [file-backed
mount](../tests/integration/shorafs.py) and [Linux zoned
mount](../tests/integration/linux-zoned.py) exercise the FUSE callbacks.
The [HC620 matrix](s6-hardware.md) pins an earlier daemon and does not
measure this option.

The [simulated comparison](shorafs-parallel-reads.zh-CN.md) uses a fixed
2 ms member delay. With T1 and depth 32, cold read P99 fell from 73.11 to
18.56 ms. For packed reads, joining reduced physical requests from 58 to
16 and cost about 5% throughput. Independent seeks, member queues and
firmware latencies can change both results on hardware.
