# Logged session write-back

[Simulator](../benchmarks/shorafs-logged.cpp) for
[RFC 0047](rfcs/0047-durable-write-back-log.md#budgeted-drain-stage-4-subset).
Enable `--benchmarks=y` in release mode and run `shora_fs_logged`.
The [CSV](evidence/shorafs-logged.csv) includes a baseline using the
same driver and write counters with the merged library at `d542c02`.
Budget 0 drains fully. Both builds also ran 12 and 64-page steps.

## Recovery remap

A direct write to a marked destination retries before spending credits.
The maintenance worker advances the remap even with an empty log. Other
funded requests can run during member I/O. Synchronous drains, including
large zero ranges, truncation and native preparation, can still wait.

`shora_tests 'native recovery remap faults'` counts commands across four
simulated RAID10 members with 4 KiB units and 16 MiB physical zones.
Recovery has one uncommitted stripe beyond 4,095 sealed stripes. Explicit
repair moves all 4,096. Totals include zone management and exclude reports,
metadata and barriers internal to reset.

| Move | Writes | Reads | Data flushes | Zone commands | Total |
|---|---:|---:|---:|---:|---:|
| Recovery, one stripe per command | 16,380 | 65,520 | 16,380 | 68 | 98,348 |
| Recovery, batched | 64 | 192 | 4 | 68 | 328 |
| Full repair, one stripe per command | 16,384 | 65,536 | 16,384 | 8 | 98,312 |
| Full repair, batched | 64 | 192 | 4 | 8 | 268 |

Run `SHORAFS_TEST_DELAY=300 python3 tests/integration/shorafs-log-dispatch.py BINDIR --case remap --bench`.
Kill the daemon during sync after a 2 MiB committed prefix. Restart with
four workers and a mirrored log. With a 1 MiB append outstanding, release
the first member write as the first 4 KiB write to another file arrives.
The longest of 16 such writes took 35,704.380 ms before. Two runs after
gave 0.188 and 0.201 ms. A 16 MiB prefix hit the 60 s timeout before
batching. These libfuse packet runs used shared file storage with 300 µs
added per barrier. They give no mounted latency bound.

Omit `--bench` to hold the copy through writes, reads and sync after
16 and 158 MiB of a usable 160 MiB. Add `--mounted` to exercise the
restarted daemon through the kernel.

## Combined RAID10 loads

Run `shora_fs_log_load MODE 32768 4096` for each mode below.
The [driver](../benchmarks/shorafs-log-load.cpp) uses four sparse RAID10
members, 64 KiB units and one 4 GiB log (4,286,578,688 ring bytes).
[Counts and times](evidence/shorafs-log-load.csv) compare `0b406e5`
with both changes. The table uses the first run of each, including
final drain. The stream
has 16 clients appending 1 MiB apiece. The earlier session splits
each request into 64 KiB frames. The fsync case uses one client and
syncs every MiB. Random writes replace 4 KiB pages in a 4 MiB file.

| Mode | Host rate before / combined | Member model rate before / combined | Commands/GiB before / combined | Flushes/GiB before / combined |
|---|---:|---:|---:|---:|
| stream, MiB/s | 78.3 / 889.8 | 3.36 / 122.09 | 219,757 / 8,345 | 16,390 / 126 |
| random, pages/s | 26,624 / 119,087 | 1,738 / 142,539 | 81,988 / 899 | 16,385 / 128 |
| mixed, MiB/s | 76.5 / 661.5 | 2.95 / 42.97 | 238,102 / 14,918 | 16,424 / 651 |
| fsync, MiB/s | 87.1 / 696.4 | 3.34 / 9.74 | 220,620 / 57,785 | 16,390 / 4,160 |

Host rates and waits use elapsed time on a shared simulator host.
The [member model](../include/tau/shora/device/timed_device.hpp)
excludes CPU and log latency. Commands include flush and FUA.
The stream added 126 FUA commands/GiB. Neither rate predicts mounted
performance. The session test uses zero-filled buffers and bypasses FUSE,
mount pacing and log group gathering.

Mixed adds eight random overwrites and one 4 KiB write followed by
session sync per MiB of stream, on two separate files. Both writers
can lead the stream by 16 MiB. Counts use stream GiB. Random throughput
was 612 / 5,292 pages/s. Synced write p50, p99 and maximum were
0.138 / 47.82 / 647.80 ms before and 0.010 / 31.37 / 72.18 ms combined.
The longest standalone random request took 99.74 / 26.04 ms.

The stream wrote 135 MiB to the log in 505 turns with no packed data.
Its longest turn took 60.64 ms and its longest append took 72.69 ms.
The mixed run still saw a 205.39 ms append. A retry waits for one
turn and can recur. A covering sync can also wait for queued data.

A second combined run gave 904.4 MiB/s streaming, 128,018 random
pages/s (21.07 ms maximum), 674.3 MiB/s mixed and 705.1 MiB/s with
fsync. Mixed synced writes took 0.010 / 30.99 / 74.63 ms. The longest
mixed append took 229.52 ms.

In a separate file-backed packet run (`--case latency --rounds 1`),
100 O_DSYNC samples gave a 702 ms median and 2,361 ms maximum.

The installation and direct-append measurements below come from
the two separate changes.

## Scattered installation

Run `shora_fs_log_scale install 16384` and `shora_fs_log_scale install 1000000`.
Four simulated RAID10 members, 64 KiB units, 256 MiB physical zones,
one 4 GiB log leg. Start with one file of single-page extents separated
by one-page holes. Overwrite 32 pages and drain. Shuffle the offsets
(seed 4701) before each successive burst of distinct 4 KiB overwrites.
Measure after sync through release of the last frame. Force placement
with the old mounted budget of 128 pages at `279b25d` and the current
worker budget after. A burst can take several checkpoints.

[Counts by member](evidence/shorafs-log-install.csv) include total reads,
writes and bytes. Below are commands per member, averaged over four
members. Writes are data / tail / checksums / native map / filesystem
radix / certificate. FUA is included in the certificate count. These
roots fit inline. There were no invalidations, preparations, journal
writes, separate proof writes or checksum lookup reads.

Tree reads are radix leaves / branches for replay and editing. Check
reads are the same paths for changed pairs and reachability after
certification. Readback is CoW comparisons / certificates / tail copies
/ sealed data. Each old certificate was read twice. CoW comparisons
include changed tails. All member reads reconcile with the device
counters. The last column is elapsed time on the four-disk model.

| Extents | Pages | Build | Edits | Writes | Flush/FUA | Tree | Check | Readback | Model ms |
|---|---:|---|---:|---|---|---|---|---|---:|
| 16k | 64 | before | 1 | 1/0/2/1/1/1 | 2/0 | 426/8.5 | 190/7.25 | 4/2/0/2 | 12,580.1 |
| 16k | 64 | after | 1 | 1/0/1/1/1/1 | 1/1 | 0/0 | 0/0 | 3/1/0/1 | 85.4 |
| 16k | 128 | before | 1 | 1/0/1/1/1/1 | 2/0 | 786.5/16.5 | 293/8.25 | 3/2/0/4 | 20,571.3 |
| 16k | 128 | after | 1 | 1/0/1/1/1/1 | 1/1 | 0/0 | 0/0 | 3/1/0/1 | 88.2 |
| 16k | 512 | before | 4 | 4/0/6/4/4/4 | 8/0 | 3271/59 | 1177/35.5 | 14/8/0/16 | 85,504.3 |
| 16k | 512 | after | 1 | 1/0/1/1/2/1 | 1/1 | 0/0 | 0/0 | 4/1/0/1 | 109.6 |
| 16k | 2048 | before | 16 | 16/0/24/16/16/16 | 32/0 | 13407.5/254 | 4920.5/146.5 | 56/32/0/64 | 359,227.4 |
| 16k | 2048 | after | 1 | 2/0/1/1/3/1 | 1/1 | 0/0 | 0/0 | 5/1/0/2 | 148.8 |
| 16k | 8192 | before | 64 | 64/0/70/64/81/64 | 128/0 | 63335.75/1049.25 | 24076/590.75 | 215/128/0/256 | 1,672,867.4 |
| 16k | 8192 | after | 1 | 8/0/1/1/3/1 | 1/1 | 0/0 | 0/0 | 5/1/0/8 | 250.4 |
| 1M | 64 | before | 5 | 2/4/4/5/78/5 | 10/0 | 1285/649.5 | 691.5/342 | 91/10/4/2 | 74,648.6 |
| 1M | 64 | after | 1 | 1/0/1/1/1/1 | 1/1 | 0/0 | 0/0 | 3/1/0/1 | 87.4 |
| 1M | 128 | before | 10 | 4/9/8/10/10/10 | 20/0 | 2654/1396.25 | 1427.75/726.25 | 37/20/9/4 | 154,168.7 |
| 1M | 128 | after | 1 | 1/0/1/1/1/1 | 1/1 | 0/0 | 0/0 | 3/1/0/1 | 92.4 |
| 1M | 512 | before | 40 | 16/38/24/40/40/40 | 80/0 | 10386.25/5358 | 5599.25/2810 | 142/80/38/16 | 597,577.3 |
| 1M | 512 | after | 1 | 1/0/1/1/4/1 | 1/1 | 0/0 | 0/0 | 6/1/0/1 | 142.2 |
| 1M | 2048 | before | 158 | 64/153/96/158/158/158 | 316/0 | 41847.5/21786.75 | 22539/11406 | 565/316/153/64 | 2,408,092.7 |
| 1M | 2048 | after | 1 | 2/0/1/1/10/1 | 1/1 | 0/0 | 0/0 | 12/1/0/2 | 270.0 |
| 1M | 8192 | before | 631 | 256/611/300/631/631/631 | 1262/0 | 167702.75/87359 | 90279/45911.75 | 2173/1262/611/256 | 9,646,751.0 |
| 1M | 8192 | after | 1 | 8/0/1/1/31/1 | 1/1 | 0/0 | 0/0 | 33/1/0/8 | 475.9 |

For 8,192 pages the model gives 4.90 to 32,718 pages/s at 16,384
extents and 0.85 to 17,214 at one million. The old 64-page file index
cache repeatedly evicted paths. At one million extents the old edit
bound also stopped most turns at 13 pages. The new cache holds both
working sets. Each complete singleton rewrite changes its own logical
slot without rotating the tree. A 32 MiB turn still writes 30.4 MiB of
replicated metadata **per member** at one million extents.

Here the old ticket stopped at 1,024 translated pages or 64 checksum
keys, before the worker and index limits. The worker can now use
8,192 pages and 8,208 predecessors. The native ticket charges the
actual checksum paths, queue slots and member buffers. The file
index can exceed 4,096 dirty nodes within the shared 16,384-node
budget. The 65,536-key limit, free CoW space, zone end, 16 copies
and exact segment funding still apply. An 8,192-page burst of mapped
rewrites alone needs 204,800 reserved filesystem slots. The fixtures
allow 12,288 metadata pages plus one per 12 starting extents.

The [model](../include/tau/shora/device/timed_device.hpp) charges
240 MiB/s, 8 ms per seek, 4.2 ms per dirty flush or FUA and 0.1 ms per
command. It excludes CPU, log I/O, admission, open, drive caches and
foreground contention. The ratios depend strongly on cache misses.
The longest observed worker mutex hold was 6.51 ms (5.38 ms on the
million-extent run), measured separately in wall time with a synced
backlog. Pending log commits can hold the mutex longer.

The shared member flush orders data, pointers and checked CoW pages
before certification. The inline certificate needs its own FUA or
durable-write fallback. The log still needs both durable head phases
on every leg after verification. See the
[limits and ordering](rfcs/0047-durable-write-back-log.md#explicit-drain-stage-4-subset).
The pooled native map directory stays at version 2 after detach.
Older readers that require version 1 cannot open it.

Run `python3 tests/integration/shorafs-log-dispatch.py "$bin" --case backlog`.
Queue 2,048 scattered pages behind a held member barrier, then hold
the next checkpoint while replacing 100 selected pages, one write
and sync per request. All completed without a retry or a completed
backlog checkpoint. On file members with one file log, median / p99 /
maximum were 225.6 / 374.1 / 412.5 ms. A control below the cold
threshold cycling through 32 pages took 233.6 / 397.0 / 485.8 ms.
One run checks progress under a stalled barrier. The times include
log I/O, transport and scheduling.

## Direct appends

Full pages of a [large write](rfcs/0047-durable-write-back-log.md#large-writes)
go to the native zone FIFO. The WRITE frame holds the ordered locations
and CRC states. Installation folds adjacent spans into Format 3 mappings
and packs only surviving inline images. A sync covering these references
includes the array checkpoint. Other commits need only the log barriers.

Run `shora_tests "write log direct"` for simulator command counts and
`shora_tests "write log reference cuts"` for the crash matrix. Run
`tests/integration/shorafs-log-dispatch.py BINDIR --case stream` for
32 MiB streams at depth 16 or add `--stream-mib 64`. Use
`tests/integration/shorafs-logged.py BINDIR --stream` for mounted
SIGKILL, restart, drain and detach.

One packet run per size on shared file storage, four RAID10 members,
64 KiB units, 4 MiB per leg. Rates include the final sync in MiB/s.

| Stream | Stage | Single | Mirror |
|---|---:|---:|---:|
| 32 MiB direct | 38.2 | 27.6 | 23.3 |
| 32 MiB buffered | 38.2 | 33.6 | 27.9 |
| 64 MiB direct | 41.6 | 40.3 | 24.2 |
| 64 MiB buffered | 43.6 | 39.0 | 34.1 |

The simulator issued four 512 KiB member writes per MiB in both
modes for 1 MiB requests. Median over three 32 MiB runs through sync
was 176 MiB/s with staging and 270 MiB/s with one log leg.

`--case latency --rounds 1` queues a 4 KiB O_DSYNC overwrite on a
second file after each burst of sixteen 64 KiB buffered writes.
A sync can close a prefix containing both files. On the same file
storage, 100 samples with one leg gave median / p99 of 610 / 3,055 ms
before and 427 / 1,322 ms after. The packet harness uses the maximum
as p99 at this count. These runs do not predict device latency.

## Timed streams

Run [`shora_fs_log_stream 32768`](../benchmarks/shorafs-log-stream.cpp)
with `--benchmarks=y`. The sequencer serves a FIFO of 16 one-MiB
requests, replacing each on completion. One worker turn can accept
another 16 behind its frozen pack. Submit member I/O inline because
the timing model starts a new phase on each decrease in member index.
Rates include final sync. Virtual time excludes CPU, kernel writeback,
FUSE and stage scratch latency.

Four serial disks in parallel, RAID10, 64 KiB units, 256 MiB zones,
130 logical zones. Each disk costs 0.1 ms per command, 250 MiB/s,
10 ms per seek, 14 ms per dirty flush or FUA and an assumed 8.33 ms
extra per zone command. The adapter advertises 16 MiB runs and counts
an extra REPORT per write run. One 4 GiB log leg costs 2 GiB/s and
50 µs per barrier. Counts sum all members before block-layer splitting.

| 32 GiB stream | MiB/s | Mean data write | Commands/MiB | Flushes/MiB | Write p50/p99/max, ms |
|---|---:|---:|---:|---:|---:|
| Stage | 489.8 | 4 MiB | 1.023 | 0.00049 | 32.4/32.6/443.2 |
| Logged direct or buffered at `2ddcde9` | 72.3 | 512 KiB | 16.930 | 0.12512 | 171.7/353.6/353.7 |
| Logged direct or buffered | 466.7 | 4 MiB | 1.052 | 0.00415 | 32.4/58.7/251.8 |

In 4 GiB, raising only the native batch from 1 to 8 MiB took the
logged rate from 72.2 to 160.9 MiB/s. Retaining the band between
batches reached 189.7. All three issued 516 flushes and 516 FUAs in
64 installation turns plus final sync. The larger reference window
and edit took two turns, 24 flushes and 24 FUAs at 458.5 MiB/s.
No direct request retried in these FIFO runs. Removing the extra zone
command cost gave 180.9 MiB/s before and 459.4 MiB/s after.

With a 4 KiB O_DSYNC on another file every 16 completions, 32 GiB
gave 102.5 MiB/s. Stream p50/p99/max was 150.3/359.4/373.6 ms.
O_DSYNC covered new references and took 107.9/121.9/132.1 ms.
A subsequent inline-only sync took 169 µs with no member command.
Use `python3 tests/integration/shorafs-log-stream.py BINDIR --mib 4096`
for mounted file members, a concurrent sync writer and remount checks.

## Cost of one edit

Two-member v9 mirror, 4 KiB stripes, one log leg. Force 1, 1, 8, 32
and 64 scattered pages in successive edits. The first also folds the
pre-bind journal (26 member writes before, 18 now). The second breaks
down as follows. Certificate writes include invalidations.

| Kind | Merged writes | Bytes | Updated writes | Bytes |
|---|---:|---:|---:|---:|
| Data | 2 | 8,192 | 2 | 8,192 |
| Tails | 0 | 0 | 0 | 0 |
| Indexes | 6 | 40,960 | 6 | 40,960 |
| Map | 2 | 8,192 | 2 | 8,192 |
| Journal | 0 | 0 | 0 | 0 |
| Preparations | 2 | 8,192 | 0 | 0 |
| Certificates | 4 | 16,384 | 2 | 8,192 |
| Total | 16 | 81,920 | 12 | 65,536 |

One cold page filled a stripe and could trigger all 14 metadata writes.
Bound edits checkpoint directly. Packing the complete root into each
certificate saves four commands when it fits. Eight pages still cost
12 writes. Both 32 and 64 cost 14. That experiment used 64 pages
(256 KiB) as the budget and cold target. Keep stripe alignment
separate. The 30 s deadline gives a sparse stream time to accumulate
30 pages at one per second and spans the 10 s promotion window. It is a
scheduling choice. Sync already made the writes durable.

A partial floor holds its segment. On the 768 KiB mixed trace with
a 64-page budget and 85% critical pressure, moving from two to four
segments cut 292 member writes to 264. Raising critical pressure to
95% cost eight writes but reduced payload from 176 to 164 pages and
raised the oldest dirty age from 279 to 799 ms. Eight segments at 95%
took 310 writes (304 versus 354 on random). Keep four where they fit.
Cleaning still starts at 70%. A refusal forces service.

## End-to-end counts

Issue 800 writes one simulated millisecond apart. Sync every operation.
The mixed trace repeats four hot overwrites followed by one of 160
scattered writes. Random overwrites a prefilled 1 MiB file uniformly in
4 KiB pages (MT19937 seed 47). Append adds 512 bytes at EOF. The files
trace creates a file then writes 4 KiB once, with separate syncs. Each run
starts fresh. Service once every 40 writes, force service and retry
on space refusal, then charge a final full drain. Verify detached bytes.
Exclude setup, detach and flush commands.

Each pair is **HDD payload pages / member writes**. The last three
columns describe the updated 64-page step. The CSV gives all policies'
commands and bytes by kind, log totals including copies, the copy
subset (including rollover and commit), refusals, pauses and ages.

| Log KiB | Trace | Merged full | Merged 12 | Updated full | Updated 64 | Log writes | Max µs | Oldest ms |
|---:|---|---:|---:|---:|---:|---:|---:|---:|
| 768 | mixed | 240 / 412 | 176 / 430 | 240 / 328 | 164 / 272 | 2576 | 603 | 799 |
| 768 | random | 737 / 482 | 654 / 1348 | 737 / 398 | 706 / 354 | 2632 | 1859 | 297 |
| 768 | append | 100 / 336 | 103 / 268 | 100 / 252 | 100 / 140 | 2616 | 495 | 159 |
| 768 | files | 800 / 486 | 800 / 1442 | 800 / 316 | 800 / 328 | 4946 | 1081 | 60 |
| 4096 | mixed | 240 / 412 | 164 / 430 | 240 / 328 | 164 / 78 | 2417 | 2072 | 799 |
| 4096 | random | 737 / 482 | 407 / 584 | 737 / 398 | 556 / 150 | 2433 | 1820 | 426 |
| 4096 | append | 100 / 336 | 100 / 150 | 100 / 252 | 100 / 50 | 2453 | 2274 | 599 |
| 4096 | files | 800 / 400 | 800 / 1174 | 800 / 316 | 800 / 200 | 4841 | 1291 | 95 |
| 32768 | mixed | 240 / 412 | 164 / 430 | 240 / 328 | 164 / 78 | 2411 | 2091 | 799 |
| 32768 | random | 737 / 482 | 407 / 584 | 737 / 398 | 556 / 150 | 2427 | 1739 | 426 |
| 32768 | append | 100 / 336 | 100 / 38 | 100 / 252 | 100 / 26 | 2405 | 5428 | 799 |
| 32768 | files | 800 / 400 | 800 / 1174 | 800 / 316 | 800 / 200 | 4828 | 1379 | 95 |

Max is the longest synchronous service call including any final drain.
These are sparse simulated devices on a shared host. Age is sampled
before each service from first-dirty timestamps, outside the timer.
799 ms spans the whole trace. No physical latency or RAID+XFS result
follows from these counts.

* The new default reduced member commands and bytes against both
  merged policies on every trace. Random used more pages than merged
  12 at every size. At 32 MiB the updated 12-page control wrote just
  327 pages and 4,399,104 bytes but took 308 commands versus 150.
* New files and appends saved no payload against full drain. At
  768 KiB new files cost one refusal, 12 extra commands and 8,192
  extra bytes against updated full drain. At 32 MiB both retention
  policies deferred all appends to the final drain.
* Keeping hot data can increase log traffic and pauses. The 768 KiB
  mixed run copied 68 pages in 102 extra log writes. At 32 MiB the
  longest append service took 5,428 µs versus 492 µs for merged full.

## Mounted request path over pipes

Build `shorafs_dispatch` and run
`python3 tests/integration/shorafs-log-dispatch.py "$bin" --bench`.
[Three rounds](evidence/shorafs-log-dispatch.csv), alternating which
configuration runs first. Fresh native v9 RAID10 file members and
Format 3 per configuration per round. One FUSE worker. Seed 4701 plus
round number. Compare ordinary write-back with one 4 MiB log file.
Both paths use the same host filesystem. Other tests shared the host
and storage during these runs.

Each row gives the median of the three trial medians in milliseconds
per operation, then the median total seconds for 100 operations
including clean exit and, where bound, explicit drain. Exclude setup
and open. Include pipe round trips and one file sync per operation.

| Workload | Ordinary ms | Logged ms | Ordinary total s | Logged total s |
|---|---:|---:|---:|---:|
| Random aligned 4 KiB overwrite of a 256 KiB file | 106.2 | 361.2 | 23.04 | 60.05 |
| Create, write 4 KiB, sync and release | 65.3 | 308.7 | 10.39 | 50.24 |
| Append 512 bytes at EOF | 60.7 | 235.9 | 8.53 | 34.62 |

The log lost on all three. Even the fastest logged trial had a slower
median than the slowest ordinary trial for each workload. The log
requires multiple persistence barriers on the same storage here.
The largest individual create took 10.35 s. With 100 samples the
reported p99 column is the maximum. These runs preceded the immediate
worker wakeup at 70% ring occupancy. They do not establish performance
with separate Optane and HM-SMR devices or a kernel mount.

## Buffered writes

Run on disposable files with four workers. The second run requires
FUSE. Use a memory-backed temporary directory to measure CPU without
storage latency.

```sh
python3 tests/integration/shorafs-log-dispatch.py "$bin" --buffered --rounds 3
python3 tests/integration/shorafs-log-dispatch.py "$bin" --buffered --mounted --rounds 3
```

Compare two 64 MiB log legs with a 64 MiB file stage. Overwrite a
4 MiB file in four random permutations at depths 1 and 32. Extend a
new file by 32 MiB at depth 1 with 64 KiB packets or 1 MiB mounted
writes. Times are µs per write. Daemon CPU includes all threads.
Sync and packet collection columns are cumulative. Collection drains
and can run GC. Both runs check every byte after read-only reopen.
The mounted run kills the daemon after sync, before unmount.

[Five packet rounds](evidence/shorafs-log-buffered.csv) alternated
the [first overlay build](#logged-open-profile) and the update. A test adapter mapped the scratch files to
Linux memfds, reporting one link for each. Reads, writes and barriers
used the file adapter. Median daemon CPU per write before sync fell
from 62.13 to 49.98 µs at depth 1, from 40.53 to 33.78 µs at depth 32
and from 243.11 to 206.04 µs sequentially. Stage used 15.04, 6.08 and
127.83 µs in the updated runs. These results exclude kernel FUSE.

[Three separate instrumented rounds](evidence/shorafs-log-profile.csv)
count the measured mount through collection and close. CPU columns
use the calling thread clock. Publication includes verification, tree
edits and member append. Write includes mapping and encoding. Step
replay excludes explicit drain. Guard and summed waiter times are
elapsed. Early wakes exclude credit requests and timer polls.
Log counts include both legs and release. Copy bytes count linked
memcpy and memmove calls of at least 4 KiB, excluding inlined and
kernel copies. The write columns restrict counts to admission.

## Real mount with a fast log

FUSE mount on Linux 6.18 (WSL2). Members are regular files on a shared
hard disk with ext4. The log is one 64 MiB file on tmpfs, a stand-in for
a device with very fast barriers. It is not durable and shows only what
the HDD path costs a request. Up to 400 operations, one fdatasync or
fsync each. One run, median / p99 in µs.

| Operation | ext4 on the same disk | Ordinary mount | Log on tmpfs |
|---|---:|---:|---:|
| Random 4 KiB overwrite | 7,755 / 43,912 | 49,084 / 465,593 | 71 / 784,956 |
| Append 512 bytes | 24,638 / 95,762 | 57,800 / 164,950 | 72 / 227 |
| Create and write 4 KiB | 32,604 / 77,880 | 66,181 / 1,051,242 | 204 / 674,281 |

All four members and the ext4 control share that disk, so the ordinary
mount pays for [barriers](shorafs-barriers.md) that separate drives would
run in parallel. It is not a comparison with RAID on four drives.

This run predates concurrent installation. Requests other than covered
syncs could wait up to 2.5 s for the worker. Two alternating rounds of
the same script then compared `ebaa277` with the concurrent worker, 400
operations each and other work on the host. p99 in ms, both rounds:

| Operation | Serialized worker | Concurrent worker |
|---|---:|---:|
| Random 4 KiB overwrite | 767, 422 | 365, 399 |
| Append 512 bytes | 425, 0.19 | 0.25, 0.24 |
| Create and write 4 KiB | 486, 460 | 375, 354 |

Medians stayed below 0.4 ms on both. The largest operations still took
0.3 to 0.6 s with the concurrent worker. It retried 63 operations per
round for lack of log credits, which wait for a batch on the hard disk.

## Concurrent installation over pipes

Build `shorafs_dispatch`, `shorafs` and `shora`. Run
`python3 tests/integration/shorafs-log-dispatch.py "$bin" --delayed --rounds 3`.
Compare `e9269fc` and the concurrent worker on fresh RAID10 file
members and one 4 MiB log, all on the same shared disk. One FUSE
worker. Delay each fsync on one member by 20 ms starting after open.
Begin each burst of 40 requests at the worker's first held barrier
for a separate 64-page file. The worker can finish during the burst.

Time each operation through file sync. Create includes a 4 KiB write
and release. Overwrites are aligned in a 256 KiB file. Append writes
512 bytes at EOF. Verify contents on reopen. Exclude setup, drain and
reopen. One run per version, 120 samples per row. Times in ms.

| Workload | Before p50 | p99 | Max | After p50 | p99 | Max |
|---|---:|---:|---:|---:|---:|---:|
| 4 KiB overwrite | 336.1 | 2,058.2 | 3,027.8 | 376.1 | 5,468.9 | 11,152.0 |
| Create | 616.1 | 6,862.4 | 10,092.3 | 222.1 | 697.7 | 838.9 |
| Append | 395.7 | 2,775.7 | 3,859.7 | 279.6 | 1,144.9 | 3,254.6 |

The member hit 17, 23 and 15 delayed barriers before the change and
18, 18 and 15 after, including drain. The overwrite tail got worse
here but not in the mounted rounds above.
Creates and appends got faster in this run. Builds, tests and parts
of the two runs overlapped. A log commit still needs three barriers
on the shared storage. These timings do not isolate the injected
delay or establish a win over RAID+XFS.

With `--case overlap` the earlier binary timed out on a request at a
held member barrier. The concurrent worker served requests at all
three held barriers and passed restart and detach. This checks lock
independence. Device contention and cold reads still matter.

## Waits for write-back credits

Create 18,000 files over pipes, rename one, remove one and sync a new
4 KiB file. Restart and append one page per request without sync.
RAID10, six 512-page zones, 2,048 metadata pages and two 64 MiB logs.
The original 46.86 s append at page 512 crossed 100 checkpoints. The
batch counter advanced from 15 to 115, the background count from one
to two and installed pages from zero to 512. Foreground retries ran
the other 99 checkpoints under the request mutex.

With 20 ms added per barrier on one member, the single-zone version
took 79.60 s there. It still had 5.9 MB of ring space. F advanced from
6,144 to 18,515 over 101 checkpoints and 210 new barrier notices.
There were 11,859 namespace frames ahead of the data. At 128 frames
per step that took 92 namespace edits, one mixed edit and eight more
data edits. Each placed page spent exactly the space it returned until
the entire zone filled. The old slot charge would also have run out
after 525 pages.

The restart floors differed (4,224 before and 6,273 after), but ring
occupancy just before page 512 was identical at 52,801,536 bytes.
With multi-zone credits that append took 95 µs with no retry or
completed batch. The maximum of the first 1,024 appends was 7.50 ms.
In a separate fill without added delay all 2,559 available pages fit.
Reusing log segments still cost two waits, with a 3.12 s maximum.
Run the `credits` and `segment` packet cases for controlled waits.

Repeating the synced `--delayed --rounds 3` run above, 120 samples
per row, gave the following times in ms. The same shared disk held
members and log. Other tests and builds overlapped, especially after
the change. All three p99s got worse. The counts establish progress
under pressure. These timings give no evidence of faster sync.

| Operation | Single zone p50 | p99 | Max | Multi-zone p50 | p99 | Max |
|---|---:|---:|---:|---:|---:|---:|
| Overwrite | 182.2 | 386.7 | 1,367.1 | 309.0 | 1,539.4 | 1,601.2 |
| Create | 167.4 | 404.5 | 704.2 | 343.7 | 1,312.1 | 1,800.9 |
| Append | 197.9 | 1,389.2 | 1,714.1 | 329.6 | 2,057.8 | 2,157.0 |

## Scale and barrier counts

Build `shora_fs_log_scale` with `--benchmarks=y` on Linux with glibc.
Use sparse simulated RAID10 members, a 64 KiB strip and one 4 GiB
log. The benchmark wraps the actual request mutex. Sum held intervals
and exclude time acquiring it and time unlocked.

### Buffered requests

Run `shora_fs_log_scale buffered 64`. Repeat with 128 and 256.
Force installation after each burst of that many pages. Count log
writes, barriers, edits and pages over 16 MiB. CPU includes installation.
Guard times per request separate foreground calls and worker turns.
The simulator runs them serially.

In three alternating runs, median CPU per random 4 KiB write fell
from 35.82 µs on the first overlay build at 64 pages to 26.09 µs at 128. Log writes
fell from 4,360 to 396 and barriers from 320 to 160. Request guard
time fell from 3.30 to 2.30 µs per write. Worker guard time rose from
2.97 to 5.48 µs. At 256 pages it reached 6.44 µs.

### Synced requests

Run `shora_fs_log_scale sync 1000`. Hold the first member barrier of
a 64-page step. Issue each workload separately from another thread.
Include the edit and sync in one guard interval. Overwrites cycle
through 64 pages. The first 512-byte append fills a partial page.
Create includes a 4 KiB write. This measures the session without FUSE.
Alternate versions for 20 runs. Report medians of run percentiles in µs.

| Operation | Log writes per sync | Log barriers | fa388a1 guard p50 / p99 | Updated p50 / p99 |
|---|---:|---:|---:|---:|
| Overwrite | 3.002 | 3 | 12.8 / 54.2 | 13.3 / 61.9 |
| Create | 4.002 | 3 | 13.6 / 53.1 | 14.2 / 66.6 |
| Append | 3.002 | 3 | 10.1 / 37.7 | 10.2 / 34.0 |

Counts matched exactly. One operation per thousand crossed a segment
and issued two extra writes. Every operation finished with **zero**
waits for member barriers or batches. Each worker used 20 member
barriers in total. Placement can change that count. In a separate
half-stripe test the new allocator sealed the stripe (20 barriers).
The older version started a second tail (16).

Overwrite p99 ranged from 32 to 238 µs before and 44 to 183 µs
after. These shared-host samples cannot separate scheduling
from extra CPU work. The counts exclude extra commit I/O in this test.
They give no bound on an Optane commit or a cold metadata or data read.
Even a funded request can queue behind a read, a log group or an
exclusive native operation. Large ZERO_RANGE and collection drain
under the guard. Credit or ring pressure can require worker turns,
remap or collection. Recovery and explicit drain also wait for members.

Repeat the packet `--delayed --rounds 3` experiment against fa388a1
with 20 ms added to one member. These are end-to-end times in ms for
120 operations per row. Members and log again shared a disk. Other
tests and builds ran concurrently.

| Operation | fa388a1 p50 / p99 / max | Updated p50 / p99 / max | Delayed barriers each, including drain |
|---|---:|---:|---:|
| Overwrite | 188.9 / 1,008.0 / 1,538.2 | 257.0 / 1,457.9 / 1,756.5 | 17 |
| Create | 168.1 / 1,047.8 / 1,063.7 | 419.3 / 2,287.9 / 2,531.4 | 18 |
| Append | 153.2 / 314.1 / 330.7 | 458.4 / 2,250.7 / 3,283.4 | 15 |

All three medians, p99s and maxima worsened. An earlier run
before optimizing the inode switch had medians of 98.5,
104.8 and 110.3 ms. Shared-disk timing cannot isolate the change.
A delayed barrier can overlap a request. The held-barrier runs test
that dependency directly.

### Namespace and extent cost

Compare b4c838f with the updated session. Run `shora_fs_log_scale files N`
with 10,000, 100,000 and 1,000,000 empty files in one directory, then
`shora_fs_log_scale extents 1000000` with alternating 4 KiB mappings
and holes in one file. Each process makes an ordinary filesystem,
restarts, binds and opens a writable logged session. Issue 64 dispersed
4 KiB writes, each followed by sync and a forced one-page background
step. Sync is separate from admission. Each pair is **before / after**.
Use medians of three runs on a shared host, except for maxima over
all three runs. Heap is the change in glibc allocated bytes on open
and the amount freed on close after stepping, in decimal MB. These
estimates exclude most simulated media and temporary validation
storage. The original logged bitmap needed 4 KiB per occupied 128 MiB
interval during open, about 855 MB for 28 TB fully populated.

| Fixture | Logged open ms | First step elapsed ms | Heap on open MB | Heap after steps MB |
|---|---:|---:|---:|---:|
| 10k files | 43.9 / 21.0 | 8.66 / 0.40 | 7.6 / 3.7 | 11.7 / 4.0 |
| 100k files | 554.7 / 294.2 | 271.54 / 1.44 | 69.6 / 31.2 | 108.3 / 31.5 |
| 1M files | 5,225.2 / 2,177.1 | 2,610.84 / 1.76 | 675.4 / 291.4 | 1,060.0 / 292.0 |
| 1M extents | 977.3 / 1,518.3 | 0.98 / 1.14 | 50.8 / 58.9 | 51.0 / 59.1 |

Times in µs. Stats includes stat of the written inode, usage and log stats.

| Fixture | Step guard p50 | Guard max | Admission p50 | Admission max | Stats p50 |
|---|---:|---:|---:|---:|---:|
| 10k files | 7.8 / 6.6 | 52.3 / 142.0 | 9.9 / 7.4 | 112.2 / 54.4 | 0.19 / 0.14 |
| 100k files | 13.9 / 8.1 | 116.1 / 54.3 | 15.6 / 11.3 | 106.1 / 264.3 | 0.28 / 0.18 |
| 1M files | 20.2 / 13.1 | 217.6 / 4,115.1 | 17.2 / 14.5 | 4,084.8 / 840.5 | 0.36 / 0.20 |
| 1M extents | 22.5 / 16.1 | 4,101.9 / 8,057.8 | 112.5 / 87.9 | 4,407.7 / 12,243.5 | 0.56 / 0.25 |

The removed namespace copies ran on open and in first-step setup
outside the guard. Format 3 still follows the inode chain, builds the
name index, checks parents and walks the trees and proofs to establish
ownership and free slots. Separately timing ordinary mount after native
assembly gave 17 / 7, 380 / 250, 3,868 / 1,840 and 722 / 554 ms in row
order. These controls include validation and mount setup. They vary
independently of logged open.

The million-extent logged open was slower and used 8 MB more for
subtree counts. Admitting a truncate to half that file fell from
242.6 to 0.31 ms. Installation still releases each removed mapping
and proof outside the guard.

### Logged open profile

Instrument the `shora_fs_log_scale extents 1000000` driver across
the parent (fdd425b), the first build with the sparse overlay
(`overlay` in the CSVs, never published) and the updated tree walk. Run the three
processes together in [two batches](evidence/shorafs-log-open.csv)
on a shared host. Each time is a median over four fresh opens of
the same clean fixture per process. Split process CPU at fence
open and base reset. Sample PCs and scalar operator new call sites
on a separate open with the session on the stack.

| Per open | fdd425b | Overlay | Updated |
|---|---:|---:|---:|
| Wall ms, batches 1 / 2 | 671 / 411 | 680 / 420 | 552 / 334 |
| Fence CPU ms | 203 / 114 | 192 / 115 | 189 / 111 |
| Base CPU ms | 471 / 300 | 487 / 309 | 361 / 224 |
| Allocations on opening thread | 1,750,543 | 1,752,525 | 752,525 |
| Index hits during reset | 3,967,275 | 3,967,275 | 1,201,647 |
| Subtree block searches | 0 | 1,000,000 | 6,836 |
| Ownership map searches | 0 | 1,000,000 | 1,000,000 |

All three loaded a million nodes, zero proof slots and 32,730
index pages. Of 273 CPU samples on the overlay build, 57 landed in
`decoder::u8` and 21 in hardware CRC.
Both older versions allocated a pair of CRC endpoints per
mapping even when unused. Check the proof requirement directly,
reuse the last verified index leaf and the leased zone reports,
and remember the last subtree block. Keep all 1,954 blocks
(8.08 MB) for range queries. The earlier 541 ms gap did not repeat.

Batch 2 also used the root total at verified EOF. After 64 single-page
steps, half-file truncate admission took 112.1 / 0.132 / 0.077 ms
in column order. Three separate runs of the updated benchmark took
47, 66 and 57 µs. Each visited 20 nodes, down from 40. Check one
page and one inode per step and one search path for this truncate.

Logged open tracks one physical run per occupied 128 MiB interval.
A gap converts the run to exact page bits until the interval fills.
`shora_fs_log_scale ownership 28` feeds the checker 28 decimal TB
in adjacent runs up to 8 MiB. The 208,617 intervals used 16.69 MB
of glibc heap and no bitmap. This excludes the rest of mount.
Simultaneous gaps in every interval can still need 855 MB of
bitmaps plus the interval records.

### Packet wait trace

Run `python3 tests/integration/shorafs-log-dispatch.py "$bin" --delayed
--rounds 1 --wait-trace waits.csv`. Use the same dispatch probes on
both revisions. [Request rows](evidence/shorafs-log-waits.csv) cover
three 40-operation bursts per workload, seed 4701, in parent/child,
child/parent, parent/child order. One leg, 20 ms delay, shared disk.
Each cell gives median / p99 in ms. The remainder subtracts the
callback's log fsyncs and the part of guard acquisition spent behind
worker log fsyncs. It includes transport and scheduling.

| Operation | fdd425b | Overlay | Parent remainder | Child remainder |
|---|---:|---:|---:|---:|
| Overwrite | 176.2 / 727.5 | 169.4 / 1,051.4 | 0.73 / 16.67 | 0.44 / 13.69 |
| Create | 177.4 / 611.0 | 255.6 / 727.3 | 0.65 / 3.86 | 0.68 / 49.71 |
| Append | 170.1 / 556.2 | 271.6 / 1,096.5 | 1.45 / 10.42 | 0.44 / 22.46 |

Log fsyncs accounted for 99.33% / 99.38% of total time. Of 705
requests over 100 ms, 704 spent at least 90% there. In 13 / 23
operations a worker log flush overlapped a guard wait. The longest
create spent 1,690 ms flushing its leg and 778 ms acquiring the guard,
including 684 ms of worker log flushes. A worker can also commit a
write before its sync callback. No request flushed a member or retried
for credits. The trace separates the priority wait after locking
from `retry_ns`, the wait for the worker after a refusal. The
`credits` and `segment` controls check metadata and ring refusals
and handoff after one and two turns respectively.

With `--hold` the first member barrier stayed blocked through all 120
operations on each revision. Every operation completed three log
flushes. Delay overlap is concurrent time. These results point to
shared storage timing variation. They cannot reconstruct the earlier
runs or exclude a smaller CPU or scheduling effect.
