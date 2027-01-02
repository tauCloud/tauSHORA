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

For an aligned 4 KiB inline image in RAM, the callback checks the CRC
and mapping in the first admission. On a miss the callback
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
hint the request proceeds to demand. The library needs the request
mutex registered with `enable_pipeline` for these retries.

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
queue in arrival order among themselves, including when they return
from a fill. An explicit `--fair-requests` or `--adaptive-requests`
still selects the shared queue.

### Cold demand

On writable parallel log mounts, a miss after the optional point or
stream hint takes the same route as an uncovered read. This works on
all layouts. The old page of a partial WRITE uses the same path before
submitting the transaction. Complete inline pages keep the image path.

The request passes one `logged_session::demand` to each attempt. A miss
unwinds to the callback boundary. Release the guard, call `fetch()` and
repeat admission. Fetch batches missing file and native index pages
separately. The next walk decodes them only against matching references
from the current roots. Data reads pin the physical band and use frozen
checksums. They join overlapping refills outside the guard and populate
the existing verified shard cache. The read budget covers retained raw
pages and the largest transfer. A worker releases its reservations before
waiting for credit.

Only a complete guarded walk supplies bytes. It resolves the handle,
current inode, EOF, holes and logged pages again, including edits made
during installation. A sealed cache hit requires the current zone,
generation, band, stripe, shard and expected CRC. File proofs still have
to pass. No partial reply or prepared transaction survives a miss.

The request also keeps its own verified ranges until it is done. On a
fragmented file each 4 KiB page can pull in a whole shard, so a few
large reads exceed the shared cache and would evict one another on every
retry. Each request keeps up to 4 MiB. Anything beyond that is charged
to the read budget if there is room, and dropped before the request
waits for credit. A kept range needs the same zone, band, generation
and checksums as the current walk.

Four data fills without progress or four failures to fetch or fit a
batch lead to a guarded demand. The overall limit is 320 rounds for
a request, allowing for separate file-cache runs and tree descents.
Only the current mapping can establish a terminal read error. Log commit,
checkpoint verification and recovery rules are unchanged. Request stats
report unlocked demand time in `request_read_fetch_ns` and
`request_write_fetch_ns`, separately from hint and guard time.
`guarded_reads` counts the requests that gave up on unlocked I/O.

## Installed pages

On a writable log mount with automatic caching, retiring the current
inline page records its inode, offset, absolute log position and CRC32C.
For a whole aligned 4 KiB request try the dirty overlay first, then the
installed RAM image, then the log device. A log hit promotes the page
into the existing image cache. Use request size as the scan test. A
larger read can merge native shards instead of issuing one log read
per page. A stream of separate 4 KiB requests still takes the point path.

Let E be the exclusive end reserved by append and P the first image
byte. Require `4096 <= E - P <= segments * segment_bytes` under the
guard, before and after fetching. E includes segment headers, PAD,
staged writes, a publishing group and any appends behind it on either
leg. Read aligned sectors outside the guard, verify the page CRC and
try the other leg on error. Recheck the key, position, CRC, linked inode
and EOF. A new inline page immediately shadows the old hint, including
for a fetch already in progress. Replace the hint at retirement. Direct
writes, punch and shrink erase covered keys. Inode numbers are never
reused. A failed check returns to the ordinary read of the current file.
No hint holds back reuse, changes the floor or survives a session reset.

On x86-64 allow one 48-byte RAM hint per 4 KiB of `--cache-bytes`,
capped at the image limit. The FIFO index has one slot per 4 KiB of ring,
rounded up to a power of two and capped at 1,048,576 slots. A slot
costs 32 bytes plus 4 bytes for the hash table, at most 36 MiB
plus a 32-byte sentinel. `--cache-bytes 0` or `--manual-only` disables both.

Five alternating dispatch pairs against 3517b932 used 32 workers,
RAID10 file members and one buffered 4 GiB log file with 512-byte
sectors. Write 16,384 distinct 4 KiB pages in a fixed permutation,
rewrite them and read them in the same order. Sync and wait for
installation between passes, outside the timings. Medians on a shared
host include pipe overhead and can hit the host page cache.

| Pass | Depth | Old IOPS | New IOPS | Old p99 µs | New p99 µs |
|---|---:|---:|---:|---:|---:|
| Write | 1 | 16,780 | 21,068 | 79 | 66 |
| Write | 32 | 19,628 | 21,606 | 4,567 | 4,059 |
| Rewrite | 1 | 21,196 | 21,218 | 60 | 77 |
| Rewrite | 32 | 19,631 | 22,908 | 6,742 | 3,856 |
| Read | 1 | 31,414 | 50,512 | 171 | 69 |
| Read | 32 | 32,231 | 50,479 | 4,663 | 4,874 |

All 163,840 readbacks hit the log. Median member reads fell from
1,024 to zero at each depth. Depth-one rewrites varied from 17,322
to 25,956/s before and 20,479 to 24,292/s after. Device latency and
mounted throughput need separate measurement.

Use the same C++ client for both dispatch binaries. The mounted check
uses disposable file members, waits for zero dirty bytes and compares
each page through direct I/O.

```sh
probe=tests/integration/shorafs-installed.py
python3 -B "$probe" "$bin"
python3 -B "$probe" "$bin" --direct
python3 -B "$probe" "$bin" --bench --before "$old_bin" --mib 64 --runs 5
python3 -B "$probe" "$bin" --mounted --mib 64
```

## Fragmented scans

On writable logged RAID10 with parallel reads, track two streams by
inode, request size and file position. Aligned requests of 128 KiB to
1 MiB must advance and cover four of the last eight positions or 12
of 32. Sample 1 MiB for at least eight physical runs. Long extents
keep the native window. Fragmented scans start at 64 MiB and double
up to 256 MiB. After a cold mapping walk, grow directly to 256 MiB
if that fits at the last window's ratio of logical bytes to shard
bytes. Limit growth to the estimated fit. Two active streams target
at most 128 MiB each and split the shard allowance. With dirty pages
and at least eight new edits since the last window, use 64 MiB
to limit lookahead and time to the next reply.

Probe one extent first. Count runs while walking 32 KiB per request
guard acquisition. Deduplicate whole shards including proof edges.
Collect checksums for up to eight sorted addresses per acquisition.
Collect misses across slices, sort by slot and fetch unique pages
outside the guard in runs up to 1 MiB, at most 4 MiB per batch.
Retry failed reads or bad CRCs through the normal replica path.
Rewalk only unresolved slices or addresses from the current root.
Verify the page reference, incarnation and tree path before admission.
Carry no reader pointers or pins across retries.

Hold up to 1,024 raw pages per fill. Split the unresolved work when
it would overflow this buffer, even if the decoded cache is tiny.
When addresses or shard bytes overflow, retain the accepted prefix
and bisect the rest to MiB precision. Resume at the actual end.
Sort by member and offset, balance short runs across copies and split
long ones once. Issue up to 2 MiB per drive per batch within a band.

Each slice and batch resolves the current reader and checks EOF.
Before each batch check the zone, generation, band and sealed range,
then pin each participating band through I/O. Readers in the same
window share the fill. A log waiter cancels between batches. Demand
handles missed shards and reports damage. Close rejects a live fill.
The mount joins callbacks before closing the session.

The extra shard budget is 512 MiB per session, also capped at one
eighth of Linux MemAvailable rounded down to a power of two at fill
time. Below 128 MiB of budget skip the fill. Displaced, idle and
clean streams release their allowance. A separate LRU protects the
native cache. On shrink a refill worker unlinks at most eight shards
per lock acquisition and frees them outside the lock. Add the native
LRU (64 MiB default), up to 8 MiB per four-drive batch charged to the existing
in-flight limit, and planning space. Each job holds at most 131,072
address pairs (2 MiB), plus shard and command tables and one pin per drive.
`--path-stats` reports `fragment_windows` (entered data phase) and
`fragment_peak_bytes` (largest planned shard set, including cache hits).

Logged mount shutdown and `shorafs cache stats FILE` report session totals.
Compare `fragment_started` with `fragment_filled` (finished issuing
the plan). Demand still verifies the current data and handles any
missing or damaged shards. Other outcomes use the same prefix and
the suffixes `clean`, `cancelled`, `changed` (reader or file state),
`metadata`, `addresses`, `budget`, `inflight` and `error`.
`fragment_metadata_pages` counts requested pages after deduplication.
`fragment_metadata_splits`, `fragment_address_splits` and
`fragment_budget_splits` count reductions, including successful retries.

### Installed turns with a cold index

With benchmarks enabled, build `xmake -P . -j 3 shora_fs_scan_turns`
and run `"$bin/shora_fs_scan_turns"`. The [fixture](../benchmarks/shorafs-scan-turns.cpp)
writes 2 GiB on four simulated RAID10 members with 64 KiB units.
Each turn installs 1,024 distinct random 4 KiB pages in offset order
(seed 620). This averages 32 pages per turn per 64 MiB, matching
16,384 pages per turn on 32 GiB. At each milestone drain the log,
fold the in-memory suffix and reopen with 8,192 decoded file pages
and 512 checksum pages, one sixteenth of the defaults.

The fixture checks every 1 MiB reply in order. Count both metadata
and data reads and model each member using [HC620 service](../benchmarks/log-timing.hpp).
Overlap members within each phase, synchronizing at changes of region
and after each hint and demand. Rates omit CPU, reopen, FUSE and
concurrent traffic. The packet test below exercises queued requests.

Before batching, all 30 abandoned windows stopped at the 1,025th
mapping miss. The independent checksum limit did not fire. With
`--cold` (1,024 decoded file pages) at 305 turns, 194 consecutive
failed probes deferred the first fill from 3 to 779 MiB. The 4 MiB
retry interval amplified the effect of the per-window cutoff. The
smaller cache gave 14 fills in 214 attempts before the change and
9 in 9 after, with the first at 3 MiB. Throughput rose from 2.06
to 9.00 MiB/s and amplification from 2.32 to 5.66.

Before → after, with the proportional caches. Windows are starts,
completed fills and abandoned attempts. Amplification divides bytes
read across all members by bytes delivered.

| Turns | Windows | Commands | KiB/command | Amplification | MiB/s |
|---:|---:|---:|---:|---:|---:|
| 100 | 10/10/0 → 10/10/0 | 3033 → 3033 | 826.58 → 826.58 | 1.20 → 1.20 | 243.55 → 243.55 |
| 200 | 12/11/1 → 9/9/0 | 10289 → 5778 | 286.17 → 608.25 | 1.40 → 1.68 | 69.62 → 113.76 |
| 277 | 21/15/6 → 9/9/0 | 22236 → 8194 | 152.60 → 539.54 | 1.62 → 2.11 | 31.20 → 78.63 |
| 305 | 25/17/8 → 9/9/0 | 27561 → 8978 | 129.67 → 525.55 | 1.70 → 2.25 | 24.98 → 71.85 |
| 400 | 38/23/15 → 9/9/0 | 46341 → 15490 | 90.94 → 378.43 | 2.01 → 2.80 | 14.94 → 38.95 |

At 305 turns, starting immediately at a fixed target gives the following rates.

| Target MiB | Peak shard MiB | Data commands | Metadata commands | MiB/s |
|---:|---:|---:|---:|---:|
| 64 | 120.62 | 19233 | 4238 | 30.22 |
| 128 | 223.00 | 11029 | 3205 | 48.44 |
| 256 | 427.88 | 6146 | 2318 | 76.38 |
| 384 | 511.94 | 5541 | 8192 | 43.23 |

The 384 MiB target hit the shard budget. It saved 605 data commands
over 256 MiB but issued 5,874 extra metadata commands. Starting at
64 MiB keeps the first fill short. Jumping to 256 MiB after that
first cold walk improved the 305-turn rate from 65.99 MiB/s with
doubling to 71.85 MiB/s. At 400 turns, doubling was faster at 41.48
versus 38.95 MiB/s. Bridging metadata gaps trades more bytes for fewer seeks.

### Pack count and disk time

`logged_session::state::publish` walks ordered `touched` inodes, then
each inode's ordered pages. Both ordinary and grouped inline installs
append in this order even with `sort_writes` off in selection. Direct
references already have addresses. Later replacements can leave gaps
in a pack. The [placement test](../tests/fs/logged_reads_test.cpp)
checks the physical bytes of an 8,448-page group with two inodes.

Build `xmake -P . -j 3 shora_fs_fragmented` with benchmarks enabled.
Run `"$bin/shora_fs_fragmented"`. The [model](../benchmarks/shorafs-fragmented.cpp)
draws 3,600,000 uniform 4 KiB overwrites of a dense 32 GiB file
(seed 620, 2,928,020 distinct pages). Deduplicate within each turn
and append in order. At 16,384 inputs per turn this gives 220 packs.
An 8 MiB range touches 200–219 of them, 32 MiB touches 219–220
and every larger range touches all 220. The original trace has no
turn sizes. At 4,096 and 2,560 inputs there are 879 and 1,407 packs
and the fixed model gives only 51.94 and 34.37 MiB/s at 256 MiB.

Four members, 64 KiB shards, independent cold windows. Seeks are mean
discontinuities per window across all members. Payload is mean / peak
MiB of whole shards. Rates are useful MiB/s. The ceiling divides
[fixed service](shorafs-random-writes.md#member-service) by four with
perfect overlap for these commands. Fixed and forward wait after each
batch. Both use 250 MiB/s and 100 µs per command. Fixed charges 10 ms
per discontinuity. [Forward](../tests/support/read_timing.hpp) uses
the cheaper of streaming a forward gap and 6.17 ms, 8 ms backwards.

| Window MiB | Seeks | Payload MiB | Fixed ceiling | Fixed | Forward |
|---:|---:|---:|---:|---:|---:|
| 8 | 251 | 23.41 / 24.88 | 12.19 | 11.64 | 18.29 |
| 32 | 409 | 58.18 / 59.62 | 29.31 | 28.84 | 44.85 |
| 64 | 444 | 103.90 / 105.69 | 52.22 | 51.62 | 78.43 |
| 128 | 444 | 195.34 / 197.19 | 97.12 | 96.13 | 140.98 |
| 256 | 444 | 378.19 / 380.19 | 170.40 | 168.85 | 234.32 |

This models installed data only. It omits metadata, CPU, zone
boundaries, hot retention, collection, log hits and competing I/O.
The 8 MiB row also sorts physically. It is no measurement of the old
demand path.

### Paired scans

Run with two compatible release directories. Omit `--before "$old"`
for regression checks alone. Repeat with `--mib 256` for the short file.

```sh
SHORA_SCAN_TRACE=1 SHORA_LOG_TRACE=1 python3 tests/integration/shorafs-fragmented.py \
    "$bin" --before "$old" --mib 512 --control
```

The [test](../tests/integration/shorafs-fragmented.py)
uses disposable file members, one 4 GiB log with 512-byte alignment,
`--kernel-cache --no-open --workers 32 --parallel-reads` and 1 MiB
direct reads at depth 16. It drains after each set of distinct random
overwrites, reopens for each trial and checks every reply. Add
`--dispatch` for libfuse packets and shutdown during a blocked scan.
This bypasses the kernel. Remounting clears daemon caches. The host
page cache can stay warm. The mounted driver uses threaded direct I/O.

For the full scan on a mounted, already prepared 32 GiB file, repeat
on each build after remount with the same drained image.

```sh
fio --name=scan --filename="$mnt/base" --readonly --allow_file_create=0 \
    --ioengine=libaio --direct=1 --rw=read --bs=1m --iodepth=16 --size=32g
```

One 512 MiB packet run on a shared host. Before is the merged
fragmented reader with paired log heads and wide write-back. Commands
include speculation. Rates include pipe transfers and reply checks.
Two readers scan disjoint halves. Side reads sample the whole file.
Side writes replace identical bytes in the second half. Each mixed
run pairs one 4 KiB operation with each 1 MiB read at total depth 32.

| Rewritten | Readers | Member reads before → after | Scan MiB/s before → after |
|---:|---|---:|---:|
| 0% | One | 262 → 262 | 234 → 271 |
| 5% | One | 333 → 331 | 159 → 174 |
| 35% | One | 422 → 422 | 153 → 170 |
| 70% | One | 619 → 618 | 129 → 145 |
| 35% | Two | 557 → 591 | 168 → 155 |
| 35% | With random reads | 774 → 858 | 141 → 138 |
| 35% | Writes, stop halfway | 388 → 246 | 115 → 156 |
| 35% | Writes, read to EOF | 433 → 448 | 141 → 142 |

Side p99 was 88 → 102 ms for reads and 266 → 160 ms for the short
write mix, 232 → 197 ms to EOF. Alone, 4,096 random reads trained no
windows and ran at 6,124 → 7,579 IOPS. In the simulator a second file
kept all 256 warm page hits during a blocked fill and after two fills.

Before, the third window extended about 195 MiB past the halfway
stop. The short mix fetched 610 → 350 MiB. The longest
wait for a fill fell from 557 to 154 ms. To EOF both fetched about
694 MiB. With `--control` the extra run disables parallel reads,
including the large-read FIFO, and got 140 and 132 MiB/s respectively.
No mixed window was cancelled. There were no log retries and the few
hundred page writes did not reach the half-full trigger. These runs
cannot establish HDD rates or writer latency under log pressure.

On a 256 MiB file, medians of three packet runs with side writes
were 125 → 111 MiB/s halfway and 132 → 130 MiB/s to EOF. The short
mix fetched 266 → 181 MiB, with a maximum hint time of 304 → 175 ms
(median). The extra reads explain wasted I/O. Reducing them did
not consistently improve throughput.

### Request guard

`SHORA_SCAN_TRACE=1` reports each window's holds in ns, including the
initial probe, cold retries, budget changes and completion. Exclude
lock acquisition, unlocked I/O and the final demand read. Same packet
run, one full window per row. The earlier build had the same elapsed
timers added. With only 21 and 69 samples its nearest-rank p99.9 is
the maximum. All times below are µs.

| Rewritten | MiB | Before p99.9 / max | After holds | After p99.9 / max | After thread CPU p99.9 / max |
|---:|---:|---:|---:|---:|---:|
| 35% | 64 | 308 / 308 | 2,235 | 4,433 / 7,794 | 32 / 48 |
| 35% | 256 | 2,671 / 2,671 | 8,931 | 4,126 / 9,552 | 45 / 151 |
| 70% | 64 | 461 / 461 | 2,285 | 152 / 5,293 | 50 / 153 |
| 70% | 256 | 3,248 / 3,248 | 9,131 | 4,228 / 5,916 | 41 / 810 |

The 100 µs elapsed target was missed. At the four longest holds
the thread used 33, 42, 36 and 36 µs of CPU respectively. The cap on
work per slice cannot bound time off CPU. Trace storage adds up to
4 MiB per active job.

### Relocation after a scan

Design only. Record costly ranges across repeated scans. Relocate
only if expected future seeks saved exceed append, verification,
checkpoint and eventual collection time. Require an idle installer,
no waiters or backlog and enough space above reserves. Use ordinary
collection with fresh verified reads in file order. Recheck the inode,
extents, generations, proofs and absence of dirty overlays before
copying and before publication. Abandon on change or foreground work.
Preserve holes, timestamps and log recovery points. Release old storage
only after checkpoint verification. A scan alone cannot authorize a
write or prove that the file remained unchanged.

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
The fragmented scan crosses more checksum leaves than the four-page
test cache holds. An interrupted member command leaves a miss for
demand. With a damaged primary, demand reads the mirror and queues
one repair. Scrub and copy confirm the finding, with one band repaired.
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
overwrites. With paired 512-byte heads they issued 130 writes (368,640 bytes,
126 FUA) and two flushes across two log legs. Only the first body included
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
