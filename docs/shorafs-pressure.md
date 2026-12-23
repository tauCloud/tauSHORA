# S4 · Sustained 95% occupancy with competing I/O

[Barrier design](rfcs/0031-shorafs-adjacent-flush.md)
· [Windows](../benchmarks/results/s4-pressure-windows.csv)
· [Request tails](../benchmarks/results/s4-pressure-tails.csv)
· [Checkpoint members](../benchmarks/results/s4-pressure-members.csv)
· [Previous study](shorafs-schedule.md)
· [Early writeback retest](shorafs-writeback.md)

**Second-scale stalls recurred.** The eight runs completed 180,224 writes,
180,224 verified reads and 2,816 explicit syncs. There were 49 writes and
four syncs of at least one second. None of those calls ran a checkpoint.
Data barriers consumed at least half the call time in 41 of the 53 cases.
The evidence supports keeping `--merge-flushes` opt-in.

## Results

Each row shows the actual competing rate in MiB/s. Zero means the
competing writer was off. Stalls count writes and syncs separately.
All times in the tables are milliseconds.

| Region | Merge | Competing MiB/s | Write MiB/s | Write p99 / p99.9 | Write max | Sync max | Stalls W / S |
|---|---|---:|---:|---:|---:|---:|---:|
| Uniform | Off | 0 | 12.63 | 34.22 / 113.95 | 1,749.51 | 1,084.75 | 8 / 1 |
| Uniform | On | 0 | 9.58 | 107.00 / 456.60 | 2,515.76 | 694.45 | 10 / 0 |
| Uniform | Off | 23.72 | 6.42 | 146.18 / 263.10 | 2,987.23 | 517.99 | 10 / 0 |
| Uniform | On | 21.52 | 8.24 | 95.14 / 445.87 | 3,956.26 | 2,301.65 | 21 / 2 |
| Hot | Off | 0 | 48.78 | 0.66 / 67.31 | 178.00 | 1,253.75 | 0 / 1 |
| Hot | On | 0 | 67.14 | 0.61 / 61.74 | 757.34 | 297.14 | 0 / 0 |
| Hot | Off | 26.18 | 63.33 | 0.92 / 59.75 | 283.57 | 283.09 | 0 / 0 |
| Hot | On | 23.20 | 49.19 | 0.63 / 105.81 | 242.27 | 429.86 | 0 / 0 |

Under competing uniform traffic the median window p99 improved, but
p99.9 deteriorated and more writes stalled for a second. Hot runs had
only 89 steady GC writes per arm in 11,264 writes, so overall p99
often misses collection entirely. Hot GC p99 under load rose from
78.63 to 123.80 ms. Competitor rates also changed between runs. These
samples cannot establish causality for the throughput differences.

| Uniform steady totals | Off | On | Off with load | On with load |
|---|---:|---:|---:|---:|
| Whole-file fsyncs | 45,360 | 26,269 | 48,060 | 26,102 |
| Adjacent requests covered | 0 | 11,627 | 0 | 11,678 |
| GC groups | 3,616 | 2,994 | 3,843 | 2,982 |
| Data barrier seconds | 71.66 | 103.58 | 167.07 | 134.48 |
| Journal FUA seconds | 25.67 | 34.06 | 66.84 | 35.25 |
| Reset wait excluding drain, seconds | 5.24 | 15.34 | 10.70 | 16.63 |
| Checkpoint seconds | 0.78 | 0.93 | 1.11 | 0.87 |

The merge counter measures actual reuse on that run. Differences in
total fsyncs also reflect different group sizes and journal counts.
Each steady hot run released 356 bands in 89 groups. The merged arms
saved exactly 356 whole-file flushes each, falling from 1,460 to 1,104.

### Checkpoint timing

All 55 checkpoints occurred on sync in the uniform workload. The
longest checkpoint took 214.74 ms. Each column below shows the
maximum for that member, possibly from different calls. The 220
samples here took the short synchronous member path. Fragmented
queued checkpoint transfers have separate regression coverage.

| Slot | Queue | Invalidate | Write | Flush | Verify | Certify |
|---:|---:|---:|---:|---:|---:|---:|
| 0 | 0.70 | 130.48 | 2.24 | 168.61 | 2.88 | 26.92 |
| 1 | 7.89 | 130.51 | 1.65 | 140.58 | 1.31 | 72.82 |
| 2 | 7.73 | 130.42 | 0.92 | 102.48 | 2.85 | 17.05 |
| 3 | 9.31 | 130.40 | 0.85 | 102.47 | 0.91 | 71.20 |

## Workload

Linux 6.18.40.1-microsoft-standard-WSL2, regular-file zoned emulators
on ext4 in /tmp. A single C++ filesystem writer uses four-member RAID10
with 4 KiB blocks, 64 KiB stripe units, 1 MiB physical zones and 320
logical zones of 2 MiB. Each member has 324 bands, two remap spares
and a 256 MiB conventional area. The filesystem index has 8,192 pages.
Live contents occupy 608 of 640 MiB. All four members share host
storage. The timed path excludes FUSE and physical HC620 devices.

Each window writes 64 MiB in 1,024 aligned 64 KiB overwrites and verifies
a random 4 KiB page of a separate 2 MiB file after every write. The
write region is the entire 606 MiB data file or the first 4 MiB.
Explicit sync every 64 writes. Each window ends with a reset drain.
The automatic file cache has 2 MiB and native stripe caching is off.
Every run ends with cache loss, read-only assembly, journal replay
and a byte comparison of both complete files.

Each arm uses seed 51003, foreground journal commits, threaded queues,
eight pending physical bands and the same [scheduling policy](rfcs/0030-shorafs-scheduling.md).
Only adjacent barrier reuse changes. The baseline runs first without
the competitor. Pair order reverses under load. The competitor cycles
over a separate 256 MiB file on the same filesystem, writing 1 MiB and
fsyncing on each tick. Its target is 32 MiB/s with one request in
flight. Delays reduce achieved throughput. Missed ticks never cause a
catch-up burst. The target of zero starts no extra writer. Host I/O
outside this experiment is uncontrolled.

Each uniform run writes 2 GiB across 32 windows and each hot run writes
768 MiB across 12 windows. Exclude window 1 for steady rates and latency.
Throughput divides bytes by total window time, including reads, GC,
sync and drain. Latency percentiles are medians of per-window nearest
ranks, consistent with the previous study. The per-window p99.9 is the
second slowest write. Count all one-second events including warm-up.
Each configuration has one long run, so differences include variation
in host load. The same binary ran all eight jobs sequentially before
the regression builds. A later change fences failed buffered writes
and leaves the measured success path unchanged.

## Locating stalls

Of the 49 slow writes, 48 included GC. Classifying a call only if a
single foreground phase accounts for at least half its time gives
41 data barriers, five journal FUA operations, five waits for reset
capacity and two remaining calls. Across these 53 writes and syncs
the largest measured per-slot data barrier queue delay was 0.235 ms.
No second-scale events occurred in warm-up.

The longest merged write under competing I/O (window 23, write 99)
spent 3,937.84 of 3,956.26 ms at the data barrier. Slot 0 queued for
0.022 ms and took 3,937.78 ms in service. Slots 1–3 each took less
than 9 ms in service. The longest merged sync (window 14, write 448)
spent 2,296.68 of 2,301.65 ms in the data barrier, with slots 2 and 3
both above 2.29 s.

A [four-window pilot](evidence/s4-pressure-pilot.log) under competing
I/O reproduced a 1,186.73 ms GC write with 1,162.48 ms in the data
barrier. The paired sweep adds per-member data queue and service times.
The pilot is outside the sweep totals.

In the baseline without the competitor, write 527 of window 12 took
1,749.51 ms. Slot 1 spent 0.029 ms queued and 1,739.98 ms in flush
service. The other slots took 7.99–11.93 ms in service. An earlier
background reset issued at write 515 took 1,745.13 ms. These intervals
can overlap. The initiating write took only 28.61 ms. Write 576 of
window 27 also took 1,113.91 ms with no foreground GC, publication
or reset wait. The preceding reset lasted 1,133.01 ms. Its presence
does not establish causality.

With adjacent flushes and no competitor, write 351 of window 30 took
2,515.76 ms. Slot 1 spent 0.026 ms queued and 2,495.39 ms in service.
The other three members took 18.36–18.39 ms. In contrast, write 85
of window 8 stalled on all four members for about 1.2 s. Service
covers the adapter call, including any wait for another caller's
barrier and host scheduling. This trace does not isolate time inside
the kernel or establish physical drive latency.

## Recovery and regression

The [file tests](../tests/fs/gc_test.cpp) issue eight flushes against
one covered write and require one fsync. A second test holds a flush
completion across a later write and requires another fsync. Range FUA
coverage, a failed write and a late failed flush after a newer success
exercise error handling. On reopening with one lost pointer in a
three-zone reset, a retry reuses the open barrier and persists the new
pointer. The next generation must flush before its second barrier can
merge. The test reopens and checks both that generation and a neighbor.

The [software fault matrix](evidence/s4-pressure-cuts.log) includes 736
scheduled GC recovery images in write-back mode and 768 in per-request
durability mode. These exercise journal, checkpoint and logical release
ordering in simulation. File-specific tests above exercise the actual
merge path. The store suite also checks fragmented queued captures and
1,950 crash or member-loss scenarios. A delayed synchronous worker test
and a direct io_uring test exercise the two timing paths.

The [QEMU run](evidence/s4-pressure-vm.log) on Linux 7.0.0-44-generic
enabled merging for RAID0, RAID10, RAID5 and RAID6, killed the mounted
process, discarded the cache tier and remounted with the default policy.
The legacy read-only mount and idle collector also passed. There was
no physical power interruption.

## Reproduction

Build the release target `shora_fs_steady` with benchmarks enabled.
The [runner](../benchmarks/shorafs-pressure.py) takes a fresh results
directory and an existing scratch directory. Scratch members and the
competing file are disposable. The benchmark target accepts 2–256
windows and a competing target of 0–256 MiB/s in its extended form.

```sh
python3 benchmarks/shorafs-pressure.py /tmp/s4-long --run "$BIN/shora_fs_steady" --scratch /tmp
python3 benchmarks/shorafs-pressure.py benchmarks/results --verify
python3 benchmarks/test_shorafs_steady.py
```

The first command keeps each raw request and member record. The
published tables retain every checkpoint, every second-scale request
or reset service, and each window's worst ordinary write, GC write,
sync and foreground reset wait. Column `merge` is 0 for scheduled and
1 for merged. Join by workload, competing target, policy, seed, window,
operation number and kind. Slots are zero-based. Durations use
microseconds for foreground calls and nanoseconds for phases. Member
samples overlap and the checkpoint flush subtotal excludes synchronous
store phases. Compare caller latency with the full checkpoint timer.
