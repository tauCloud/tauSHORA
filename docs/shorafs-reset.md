# S4 · Physical reset latency at 95% live occupancy

2026-12-22 · Linux 6.18.40.1-microsoft-standard-WSL2 · [Design](rfcs/0029-shorafs-deferred-reset.md)
· [Window results](../benchmarks/results/s4-reset-windows.csv)
· [Slow requests](../benchmarks/results/s4-reset-tails.csv)
· [Earlier batch GC experiment](shorafs-gc.md)
· [Follow-up on physical grouping and publication](shorafs-schedule.md)

## What bounded the long writes

The small-volume run captured two long foreground writes with synchronous
reclaim. Both occurred during warm-up in uniform seed 51003. One waited
for a physical reset, the other for dirty data to become durable. The
asynchronous run of that seed also captured a slow reset. The initiating
write finished promptly. Its following sync still stalled on publication.

| Reset mode | Window / write | Call | Total ms | Prepare ms | Data flush ms | Journal FUA ms | Inline reset ms | Background service ms |
|---|---|---|---:|---:|---:|---:|---:|---:|
| Inline | 1 / 273 | write | 3841.66 | 0.021 | 8.52 | 11.08 | 3812.28 | 0 |
| Inline | 1 / 963 | write | 3480.71 | 0.017 | 3438.71 | 19.14 | 17.40 | 0 |
| Deferred | 2 / 640 | write | 39.52 | 0.017 | 26.19 | 5.97 | 0 | 2068.87 |
| Deferred | 2 / 640 | sync | 2128.43 | 0.097 | 0.002 | 2128.31 | 0 | 0 |

The last two intervals overlap on the same backing storage. This trace
cannot tell whether the reset delayed FUA or both encountered a host
stall. The previous experiment's 1.16 s write lacks these phase counters
and cannot be assigned a cause retrospectively.

## Workload and controls

- Four regular-file zoned emulators on ext4 under /tmp. RAID10, 4 KiB
  blocks, 64 KiB stripe units, 1 MiB physical zones and 2 MiB logical
  zones. No real disks or FUSE transport in the timed path.
- The small geometry has 40 logical zones, 44 bands per member, 48 MiB
  of metadata per member and 1,024 filesystem index pages. The larger
  geometry has 160 zones, 164 bands, 128 MiB and 4,096 pages. Both retain
  two reserved physical spares. Live data totals 76/80 or 304/320 MiB.
- One verified 2 MiB control file and one writable file. Random aligned
  64 KiB overwrites across the first 4 MiB or the whole writable file.
  Each write is followed by a verified 4 KiB control read. Explicit sync
  every 64 writes. Native stripe cache off, automatic 2 MiB file cache.
  No refused appends. Drop the cache, assemble read-only, replay and
  verify both complete files against the byte oracle after each run.
- Same release binary, foreground commits and threaded device queues in
  both arms. Only the deferred reset limit changes, from zero to eight.
  Earlier S4 tests used the default engine. Their absolute timings cannot
  isolate the effect of deferral. The three-argument benchmark preserves
  the earlier configuration.
- Seeds 51001, 51002 and 51003 alternate pair order. The small-volume
  runs shared the host with regression jobs. Large-volume runs began
  after the suite and sanitizer jobs exited. The virtual disk and host
  remain shared. Compare modes within each volume size.
- Each window measures 1,024 writes (64 MiB), reads, syncs, GC and final
  queue drain. Keep the initial window for every run and exclude it from
  steady summaries. Small runs measure three more windows (192 MiB).
  Large runs measure five more (320 MiB). Throughput is the median of
  per-seed bytes over wall time. Latency is the median of per-window
  nearest-rank quantiles. Maximum is the largest observed across those
  windows. GC p99 covers calls that directly collected. Logical WA is
  one plus relocated bytes divided by user write bytes.

## Larger volume after regression jobs exited

**No second-scale write appeared in either mode on the 320 MiB volume.**
The sample includes 73,728 writes across both modes and both regions,
including warm-up. One synchronous warm-up sync took 3.65 s, of which
3.649 s was the data barrier (hot seed 51001, window 1, write 768).
Across both sizes all 61,440 deferred writes completed in under one second.
The 2.13 s sync on the small volume rules out a general latency guarantee.

| Region | Reset | MiB/s | Write p99 / p99.9 ms | Max ms | Ordinary / GC p99 ms | Sync max ms | Logical WA |
|---|---|---:|---:|---:|---:|---:|---:|
| Hot | Inline | 60.27 | 0.55 / 80.64 | 195.84 | 0.42 / 87.58 | 41.75 | 1.12 |
| Hot | Deferred | 86.39 | 1.80 / 23.83 | 360.23 | 0.45 / 26.37 | 208.59 | 1.12 |
| Uniform | Inline | 7.41 | 75.15 / 87.87 | 363.17 | 0.81 / 87.87 | 75.28 | 11.06 |
| Uniform | Deferred | 10.03 | 59.61 / 68.12 | 211.53 | 1.14 / 68.12 | 113.04 | 11.06 |

Throughput increased in all six pairs. Median throughput rose 43% for hot
and 35% for uniform writes. The larger volume actually exercised batching.
Hot writes triggered 135 batches releasing 540 zones per mode. Each window
had nine GC writes out of 1,024, so the overall p99 misses most GC work.
The second-slowest write in each window (p99.9) improved. Overall p99
and the maximum regressed. The slowest deferred hot write spent 348.17
of 360.23 ms in journal FUA (seed 51002, window 4, write 749).

Uniform writes triggered 1,770 batches releasing 5,310 zones per mode.
The slowest inline write spent 301.76 of 363.17 ms in journal FUA.
The slowest deferred write spent 180.06 of 211.53 ms checkpointing,
including 14.24 ms in checkpoint flushes, plus 5.88 ms waiting for bands
(seed 51002, window 4, write 190). The logical write amplification was
unchanged by deferral. No idle passes contributed to the measured windows.

| Region and mode | Prepare | Data flush | Journal FUA | Checkpoint | Inline reset | Reset wait | Background service |
|---|---:|---:|---:|---:|---:|---:|---:|
| Hot inline | 0.11% | 17.73% | 15.38% | 0% | 50.71% | 0% | 0% |
| Hot deferred | 0.15% | 34.33% | 38.23% | 0% | 0% | 0% | 86.82% |
| Uniform inline | 0.22% | 13.16% | 7.94% | 0.93% | 60.28% | 0% | 0% |
| Uniform deferred | 0.34% | 24.95% | 22.23% | 1.61% | 0% | 21.62% | 98.22% |

Percentages divide measured write and sync phase totals by window wall time.
The final column overlaps the foreground. Window drains are included in
wall time and excluded from foreground waits. The longest measured drain
took 50.26 ms. The deferred uniform run spent 98.22% of wall time servicing
resets. Of 15,360 measured writes, 1,467 waited for physical capacity,
up to 55.74 ms. Peak outstanding work was five bands against a limit of
eight. A deeper FIFO would leave this allocation bottleneck in place.

Next, compare physically batching multiple resets per member on the
emulator, vary spare capacity at fixed logical occupancy and measure
checkpoint publication and FUA contention. Preserve both publication
barriers and repeat under competing I/O before drawing hardware conclusions.

## Small volume under concurrent test load

| Region | Reset | MiB/s | Write p99 / p99.9 ms | Max ms | Ordinary / GC p99 ms | Sync max ms | Logical WA |
|---|---|---:|---:|---:|---:|---:|---:|
| Hot | Inline | 25.27 | 40.20 / 51.65 | 329.96 | 0.68 / 78.32 | 108.82 | 1.57 |
| Hot | Deferred | 35.03 | 24.56 / 33.30 | 90.46 | 1.57 / 36.04 | 101.11 | 1.57 |
| Uniform | Inline | 3.73 | 51.71 / 91.98 | 176.41 | 1.57 / 58.25 | 28.36 | 12.66 |
| Uniform | Deferred | 6.18 | 30.65 / 58.85 | 106.44 | 2.35 / 38.37 | 2128.43 | 12.66 |

Inline physical reset time accounted for 31.0% of hot and 40.7% of
uniform wall time. No measured deferred write waited for a queue slot
or band here. Both arms released 451 hot and 3,647 uniform bands.
Ordinary write p99 rose in both workloads. The long sync above remains
visible to applications requiring durability.

## Recovery and regression checks

The [fault matrix](evidence/s4-reset-cuts.log) adds a two-victim
asynchronous release to the existing mirror tests. It injects a cut
before or after each event, a torn operation and a dropped operation,
then forks four volatile-cache survival policies. Drain after logical
acknowledgement keeps event numbers repeatable. Read every recovered
file on the full mirror and again with either member absent.

| Deferred case | Sites | Images | Degraded reads | Writable resumes |
|---|---:|---:|---:|---:|
| Write-back | 36 | 576 | 1,152 | 104 |
| Per-request durability | 38 | 608 | 1,216 | 112 |

Additional tests freeze the worker before issue, write and flush a new
generation on another band, and recover an independent crash image while
the predecessor is still pinned. Blocking and failing the first command
exercise full-queue and spare-pressure wakeups, close and recovery.
RAID0, RAID10, RAID5 and RAID6 repeat the 95% test with both unlimited
and resource-limited devices. The [QEMU FUSE run](evidence/s4-reset-vm.log)
covers legacy read-only recovery, idle collection and mounted cache loss,
process death and remount. All interruptions are software tests.

## Reproduction

Build the release benchmark target with the benchmarks option enabled.
Pass a new results directory to the [runner](../benchmarks/shorafs-reset.py).
The executable accepts the zone count and depth as two extra arguments.
Its standard output contains windows. Standard error contains the raw
request table on success. The runner verifies timing, queue tickets,
front-end operation order, space accounting and paired work. It keeps
one raw file per run and summarizes the slowest ordinary write, GC write
and sync per window, the write with the largest reset wait, and each
second-scale call or reset service.

```sh
python3 benchmarks/shorafs-reset.py /tmp/reset-study --run "$BIN/shora_fs_steady" --scratch /tmp
python3 benchmarks/shorafs-reset.py benchmarks/results --verify
python3 benchmarks/test_shorafs_steady.py
```

Request times are in microseconds. Phase counters are in nanoseconds.
Preparation, data flush, journal FUA, full checkpoint, inline reset and
foreground wait are disjoint. Checkpoint flush is a subset of checkpoint
time. Other work includes relocation, reads, writes, locks and bookkeeping.
FIFO tickets attribute background queue delay and service back to the
issuing request. Service times sum across its bands. The largest single
band is also reported. These intervals can overlap foreground work.
The reset peak is an array-lifetime high-water mark. Filesystem GC timers
overlap the native phase counters. Never add these two sets together.
