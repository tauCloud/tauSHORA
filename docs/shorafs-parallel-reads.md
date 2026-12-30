# Overlapping random reads on shoraFS

On writable Format 3 and 4 mounts, `--workers 4 --request-stats`
allows queued 4 KiB reads to warm the native cache concurrently.
On ordinary mounts a single outstanding read takes the guard once.
Use `--no-parallel-reads` for a serialized control or `--parallel-reads`
to try a hint even on an isolated miss. Overlap requires multiple
workers, a stripe cache and in-flight budget of at least one shard
each, and no FUSE `--read-ahead`. [Log mounts](#write-log-mounts) also
unlock on the first miss.

A full-shard demand for a single checksum interval can leave the
verified shard at the eviction end of the bounded cache, including
after a hint. On ordinary mounts `--retain-read-hints` requires explicit
`--parallel-reads` and also retains a full-shard hint consumed by a
larger demand.
The unmount report includes `retain_read_hints: 1` only for this flag.

## What can overlap

For an aligned 4 KiB read on an ordinary mount, the daemon checks the
current inode, extent and checksum interval under the filesystem guard.
It skips holes, partial final pages, dirty staging entries, pending
appends on the same inode, potential file-cache hits (including pins
and tier entries) and intervals crossing a shard boundary. Native recovery,
missing members and insufficient cache budget also limit eligibility.
A miss on the ordinary native read path can still reconstruct data.

For eligible reads the daemon drops the guard, attempts to fill one
native cache entry and acquires the guard again. Different shards can
overlap on independent members. The holder of a fill slot rechecks volume
mapping, membership epoch, zone generation, physical band and stripe
bounds before I/O. It pins the band for the transfer and checks the
shard CRC. There are 32 shared slots. A worker seeing the same key waits
on the slot sequence without a filesystem lock, array operation or band
pin. The owner wakes waiters even on an error. A full table or exhausted
byte budget can skip the fill.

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
base file need no fill. An unaligned request can touch two pages.
A packed checksum interval can span several shards.

Under the guard the daemon captures the sealed stripe mapping and
CRCs and pins the physical band in the session allocator. The roster
is fixed while bound. The pin prevents physical reset and reuse through I/O.
No temporary reader or checksum page has to survive a checkpoint.
Fills use separate member queues and share the verified cache and scan
cursors with both readers. A warm point skips native read-ahead to
avoid a second batch under the guard. Cold sequential reads still
train the forward window.

Only the guarded read supplies bytes. It resolves the current inode,
EOF, holes and logged pages again, including edits made during installation.
A sealed cache hit requires the current zone, generation, band, stripe,
shard and expected CRC. The file proof still has to pass. A stale or
failed fill can leave a guarded demand miss. The log commit, checkpoint
verification and recovery rules are unchanged.

## Checking the result

On clean unmount, `parallel_reads` records the enabled policy.
[`request_read_hints`](shorafs-request-stats.md) counts attempts. For the
slowest callback, add its two admissions' combined wait and hold times
to the unlocked hint time. fio also includes delays outside the daemon.
Keep the worker count, request size, queue policy and cache state fixed
for paired runs.

Run `python3 tests/integration/shorafs-reads.py "$bin"` with the
release binary directory. Add `--dispatch` for libfuse over pipes.
The test compares automatic, disabled and forced hints on both formats.
Add `--logged` for a mirrored Format 3 log. The packet test holds a member
read across an `O_DSYNC` overwrite and checks replay after daemon loss.
The mounted test races direct readers with writes and truncate, then
checks collection and a cold remount.

Run `"$bin/shora_tests" "write log reads"` for the
[simulator](../tests/fs/logged_reads_test.cpp).
With four workers and 64 KiB shards, 32 distinct cold pages at depth 32
took 32 commands and 2 MiB before and after. Simultaneous member reads
rose from one to four. For 16 adjacent page pairs, retaining single
shards cut serialized reads from 32 commands and 2 MiB to 16 and 1 MiB.
The [reordered scan](shorafs-read-sequence.md) already used both copies.
With 1 MiB requests at depth 16, both runs read 256 MiB in 140
commands, split 38, 38, 32 and 32 across the four members.

For 32 individually synced 4 KiB overwrites both runs issued 194 writes
(1,056,768 bytes, 128 FUA) and 64 flushes across two log legs.
The new run held a member read open throughout. No foreground write
needed HDD I/O.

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
