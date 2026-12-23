# S4 · Scheduling physical resets and journal publication at 95% occupancy

[Design](rfcs/0030-shorafs-scheduling.md) · [Previous comparison](shorafs-reset.md)
· [Windows](../benchmarks/results/s4-schedule-windows.csv)
· [Slow requests](../benchmarks/results/s4-schedule-tails.csv)
· [Longer runs with competing I/O](shorafs-pressure.md)

**No one-second stall recurred in either arm.** Including warm-up and
the concurrent sample, each arm completed 86,016 writes and 1,344 syncs.
The longest scheduled write took 464.54 ms and the longest scheduled
sync took 105.63 ms. The larger volume showed a repeatable improvement
in GC latency. The previous rare sync stall remains unexplained.

The published slow-request tables also retain the previously affected
operation even when it no longer ranks among the slowest. For small
uniform seed 51003, window 2, operation 640, the original 2,128.43 ms
sync spent 2,128.31 ms in FUA. In this run the same sync took 10.69 ms
with single resets and 10.94 ms with scheduling under concurrent load.
After the regression jobs exited it took 8.28 and 9.47 ms respectively.
Replaying the request sequence cannot reproduce a particular host I/O
delay. The results give no upper bound for hardware or future runs.

## Comparison

The previous deferred run captured a 2.13 s sync in journal FUA on a
small volume. A background reset overlapped it. On the larger volume,
uniform writes spent 21.62% of wall time waiting for reset capacity.
This experiment holds the queue depth at eight in **both** arms.

- **Single** uses one reset per band, write plus fsync for journal
  replicas and the existing hard checkpoint gates.
- **Scheduled** combines releases within a transaction, adjusts the
  physical budget and gives publication priority. It uses range FUA for
  journal replicas and allows earlier checkpoints with parallel member
  phases. The experiment measures these changes together.

Both use the same release binary and threaded queues on four disposable
regular-file members on ext4 under /tmp, Linux 6.18.40.1-microsoft-standard-WSL2.
RAID10, 4 KiB blocks, 64 KiB stripe units, 1 MiB physical zones, 2 MiB
logical zones. Live data occupies 76/80 or 304/320 MiB. Each member has
four extra physical bands including two reserved for remap. The timed
path uses the C++ filesystem. No FUSE transport or physical HC620 run.

Each operation overwrites an aligned 64 KiB region in the first 4 MiB
(hot) or anywhere in the writable file (uniform), then checks a random
4 KiB page of a separate 2 MiB file. The automatic cache holds 2 MiB.
The native stripe cache is disabled. Sync every 64 overwrites. Each
window covers 1,024 writes, reads, syncs, GC and the final queue drain.
Each run ends with cache loss, read-only assembly, replay and full
byte comparison of both files.

The seeds are 51001, 51002 and 51003. Pair order reverses on the middle
seed. The request stream, geometry and cache hits match within each
pair. Physical scheduling can change GC decisions and relocation bytes.
Keep window 1 for stall detection. Steady results use windows 2–4 on
the small volume and 2–6 on the large volume. Throughput is the median
of per-seed total bytes divided by elapsed time. Percentiles are medians
of per-window nearest-rank quantiles. Maxima span every steady window.
Write p99.9 is the second slowest write per window. Sync is separate.

## 320 MiB after the regression jobs exited

Throughput rose in all six pairs. Neither policy showed a one-second
write or sync across 73,728 writes and 1,152 syncs including warm-up.
For scheduled uniform traffic the largest write including warm-up was
48.65 ms. Hot traffic had nine GC calls per window, so p99.9 and the
separate GC column capture costs that overall p99 often misses.

| Region | Policy | MiB/s | Write p99 / p99.9 ms | Write max ms | Ordinary / GC p99 ms | Sync max ms | Logical WA |
|---|---|---:|---:|---:|---:|---:|---:|
| Hot | Single | 91.43 | 1.46 / 23.73 | 37.25 | 0.43 / 26.89 | 37.70 | 1.12 |
| Hot | Scheduled | 119.23 | 1.38 / 18.27 | 25.92 | 0.39 / 20.22 | 29.52 | 1.12 |
| Uniform | Single | 10.28 | 58.49 / 67.81 | 164.27 | 0.84 / 67.81 | 104.31 | 11.06 |
| Uniform | Scheduled | 15.73 | 28.45 / 32.51 | 47.37 | 0.90 / 32.51 | 105.63 | 11.01 |

Hot traffic released 540 bands in each arm. Grouping reduced the number
of physical jobs from 540 to 135. Uniform traffic released 5,310 bands
in 5,310 jobs versus 5,284 bands in 2,462 jobs. The collector chose a
smaller physical budget 2,118 times. It made more GC calls (2,462 versus
1,770), with similar relocation volume. Of 15,360 steady uniform writes
per arm, 1,580 waited for physical capacity with single resets and 278
with scheduling. Maximum wait fell from 122.34 to 16.98 ms.

| Steady uniform totals | Single | Scheduled |
|---|---:|---:|
| Window wall time | 93.43 s | 60.46 s |
| Journal preparation | 0.27 s | 0.26 s |
| Dirty data barrier | 24.46 s | 24.18 s |
| Journal FUA | 22.48 s | 12.24 s |
| Full checkpoint | 1.41 s | 0.71 s |
| Foreground reset wait excluding drain | 21.79 s (23.32%) | 2.06 s (3.40%) |
| Overlapping reset service | 92.12 s | 45.27 s |
| Whole-file fsyncs | 54,666 | 30,624 |
| Range FUA calls | 0 | 5,370 |

The data barrier now occupies 40% of scheduled wall time. None of the
17 scheduled checkpoints ran on a steady uniform write. All occurred
on sync. Single resets had 14 checkpoints on writes and one on sync.
The worst single-reset write spent 141.34 of 164.27 ms checkpointing
(51001, window 3, write 113). The worst scheduled write spent 17.68 ms
in the data barrier, 7.06 ms in FUA and 16.00 ms waiting for bands
(51003, window 5, write 502). Ordinary write p99 rose slightly.

The worst scheduled sync spent 105.41 of 105.63 ms in a checkpoint
(51002, window 4, write 832). The longest sync therefore remained
around 105 ms even as write tails improved. The checkpoint flush
subtotal excludes fsyncs inside the store's member phases. On the
shared file domain those phases also cover data durability. Use full
checkpoint time to compare the policies.

## 80 MiB after the regression jobs exited

| Region | Policy | MiB/s | Write p99 / p99.9 ms | Write max ms | Ordinary / GC p99 ms | Sync max ms |
|---|---|---:|---:|---:|---:|---:|
| Hot | Single | 51.09 | 18.95 / 24.13 | 48.26 | 0.55 / 25.86 | 51.41 |
| Hot | Scheduled | 49.13 | 19.47 / 23.01 | 36.82 | 0.57 / 25.84 | 29.48 |
| Uniform | Single | 7.01 | 28.54 / 33.34 | 273.92 | 0.63 / 29.66 | 32.79 |
| Uniform | Scheduled | 7.26 | 27.45 / 30.26 | 268.44 | 1.79 / 28.14 | 33.91 |

The small geometry offered no multi-band releases. Median hot throughput
fell 3.8%. Uniform throughput rose 3.5% but varied from 5.04 to 7.40 MiB/s
with scheduling. Ordinary uniform write p99 rose and 147 writes waited
for physical capacity, up to 6.40 ms. The longest scheduled uniform
write spent 259.98 of 268.44 ms in the data barrier. The single-reset
maximum also spent 265.40 of 273.92 ms there. Both were in seed 51003,
window 3, at writes 465 and 323 respectively.

## Small volume with concurrent regression jobs

[Windows](../benchmarks/results/s4-schedule-40-windows.csv)
· [Slow requests](../benchmarks/results/s4-schedule-40-tails.csv)

| Region | Policy | MiB/s | Write p99 / p99.9 ms | Write max ms | GC p99 ms | Sync max ms |
|---|---|---:|---:|---:|---:|---:|
| Hot | Single | 32.29 | 24.13 / 37.49 | 170.60 | 47.22 | 77.47 |
| Hot | Scheduled | 24.79 | 31.20 / 52.34 | 464.54 | 58.42 | 102.81 |
| Uniform | Single | 6.38 | 30.02 / 36.07 | 231.50 | 34.01 | 31.94 |
| Uniform | Scheduled | 5.79 | 32.03 / 51.69 | 141.05 | 43.57 | 44.59 |

All steady releases here had one physical band. Neither arm waited for
capacity. Whole-file fsyncs fell from 7,184 to 5,988 for hot traffic
and 51,716 to 44,140 for uniform traffic. Both median rates regressed
under changing host load. The slowest scheduled hot write spent 454.47
of 464.54 ms at the data barrier (51002, window 3, write 473). The
slowest sync spent 87.02 of 102.81 ms in journal FUA. No one-second
write or sync occurred in these 49,152 writes and 768 syncs including
warm-up. The regression load varied during the run.

The next comparison should hold competing I/O constant and separate
member queue time, device flush time and checkpoint preparation and
certification. Include both single-band workloads and batches. A
foreground acknowledgement still requires the applicable durability
barriers even when a member is slow.

## Recovery and regression

The [fault matrix](evidence/s4-schedule-cuts.log) schedules a two-victim
release, then forces a near-full journal decision after the next write.
For every persistence event the simulator cuts before and after issue
and tests a torn and a dropped operation, each with four volatile-cache
survival policies. Each image is checked with all members present and
again with either mirror member missing. Tests use the existing metadata
repair procedure before writable resumption when a cut separates
checkpoint certificates. This procedure remains explicit.

| Scheduled case | Sites | Images | Degraded reads | Writable resumes | Of which repaired |
|---|---:|---:|---:|---:|---:|
| Write-back | 46 | 736 | 1,472 | 136 | 8 |
| Per-request durability | 48 | 768 | 1,536 | 144 | 8 |

The simulator keeps individual member commands as cut sites. Separate
regular-file tests check two shared barriers for noncontiguous zones,
reject duplicate and invalid targets before any edit, restore an old
pointer to model partial persistence, retry the group, reuse a zone and
check its neighbor. Tests also cover failed FUA state, a real ring
threshold, postponement with queued groups, soft reserve changes after
backpressure, hard spares and worker failure. The [mounted QEMU test](evidence/s4-schedule-vm.log)
covers RAID0, RAID10, RAID5 and RAID6 with cache loss, process death,
checks and remount. All interruptions are software tests.

## Reproduction

Build the release target `shora_fs_steady` with benchmarks enabled. Give
the [runner](../benchmarks/shorafs-reset.py) a fresh directory per run.
For the concurrent sample start the small matrix alongside regression
jobs. The host load and timing of an isolated stall can vary.

```sh
python3 benchmarks/shorafs-reset.py /tmp/s4-small --schedule --zones 40 --run "$BIN/shora_fs_steady" --scratch /tmp
python3 benchmarks/shorafs-reset.py /tmp/s4-paired --schedule --run "$BIN/shora_fs_steady" --scratch /tmp
python3 benchmarks/shorafs-reset.py benchmarks/results --schedule --zones 40 --verify
python3 benchmarks/shorafs-reset.py benchmarks/results --schedule --verify
python3 benchmarks/test_shorafs_steady.py
```

The runner preserves every request locally. Published tables retain all
windows, each window's slowest ordinary write, GC write, sync, largest
write wait and any foreground call or background group lasting at least
one second. Times use microseconds for calls and nanoseconds for phases.
The checkpoint flush counter is nested. Queue and service intervals
overlap the foreground and are attributed once per group by ticket.
Subtract `drain_wait_ns` from `wait_ns` for foreground reset wait.
