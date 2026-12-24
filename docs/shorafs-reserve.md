# S4 · Writeback reserve on four HC620 drives

The new run recorded **zero one-second calls** across 1,439,744
writes and 3,735 syncs. The longest write took 373.47 ms and the
longest sync took 794.47 ms. All 248 logical releases completed
without a synchronous whole-victim fallback. This is one run per
policy on a reused volume. Different starting layouts and device
conditions limit attribution and leave open the possibility of stalls
on other workloads.

## Setup

The comparison uses the [previous assisted run](shorafs-soak.md) and
the new [reserve policy](rfcs/0037-shorafs-reserve.md). The updated
collector can start 32 MiB before the reserve and move data out of a
partially filled zone when the whole writable tail fits the safety
budget. Both variants still require HDD durability at sync.

The NAS ran Linux 7.3.4+deb13-amd64 and native four-HC620 RAID10 with
64 KiB member units and 512 MiB logical zones. A 19 GiB file occupied
95% of a 20 GiB logical volume. The physical disks had more free space.
Both mounts used `--linux --pipeline-writes --pace-resets`, a 64 KiB RAM
cache, no stripe or external clean cache and a new 512 MiB direct
staging file. Optane use was confined to the existing 8 GiB ext4 region
at offset 1 GiB. Drive write caches stayed enabled.

The [replay](../benchmarks/shorafs-soak.py) and input file contents
were identical. Initial write pointers differed. Each pass mixed
384 MiB of consecutive 128 KiB writes, 8 MiB of random 4 KiB writes
and 8 MiB of shuffled 64 KiB writes. Every 16 passes a 576 MiB burst
used 64 KiB writes and one final sync. Only the first 384 MiB of the
file changed. There was one serial writer. These results do not
establish behavior on a full drive, with a larger working set or with
multiple writers.

The timer includes data generation, writes and syncs. It excludes
space queries, readback and mounts. Latencies below are nearest-rank
milliseconds for individual calls. Stalls count calls lasting at
least one second. Moved bytes and reset counts use differences
between the first space sample and the end of each window.

## Equal work

The first 45 groups of each run cover the same 180 passes and 11 bursts.
The new policy moved 23% less data and increased mixed throughput by
3.8%. At the lower 500 ms threshold, write delays fell from 44 to
zero and sync delays from three to one. The initial write pointers and
timing of background work can affect these counts.

| Policy | GiB | Seconds | MiB/s | Moved GiB | Resets | Writes | Syncs | Write stalls | Sync stalls |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Assisted | 76.500 | 927.9 | 84.42 | 18.47 | 188 | 1,046,016 | 2,711 | 24 | 2 |
| Reserve | 76.500 | 894.1 | 87.62 | 14.26 | 181 | 1,046,016 | 2,711 | 0 | 0 |

| Workload | MiB/s | Write p50 | Write p99 | Write p99.9 | Max write | Sync p99 | Max sync | Write stalls | Sync stalls |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Assisted 128 KiB stream | 120.45 | 0.089 | 35.079 | 81.422 | 2454.941 | 72.138 | 134.662 | 22 | 0 |
| Reserve 128 KiB stream | 132.60 | 0.075 | 35.055 | 78.619 | 373.470 | 72.597 | 100.603 | 0 | 0 |
| Assisted 4 KiB hot | 13.11 | 0.092 | 0.155 | 0.307 | 1202.934 | 106.887 | 168.589 | 1 | 0 |
| Reserve 4 KiB hot | 12.44 | 0.092 | 0.669 | 2.088 | 111.976 | 65.658 | 335.016 | 0 | 0 |
| Assisted 64 KiB hot | 36.16 | 0.169 | 45.632 | 55.458 | 65.561 | 1167.972 | 1511.532 | 0 | 2 |
| Reserve 64 KiB hot | 37.96 | 0.173 | 47.128 | 58.008 | 117.799 | 169.230 | 794.473 | 0 | 0 |
| Assisted 64 KiB burst | 31.00 | 0.799 | 27.719 | 91.112 | 1418.851 | 159.697 | 159.697 | 1 | 0 |
| Reserve 64 KiB burst | 28.92 | 0.821 | 30.922 | 92.786 | 178.683 | 85.360 | 85.360 | 0 | 0 |

## Full runs

Both runs continued to the first group boundary after 1,200 seconds
of timed writes and syncs, then included one group restoring the
original data. The reserve run completed 248 passes and 15 bursts.
Across the full run, pooled write p99 was 31.99 ms and sync p99 was
76.00 ms. Only one sync exceeded half a second.

Small writes had a cost. Hot 4 KiB write p99 rose from 0.155 to
0.553 ms. It was 1.173 ms in the first 15 groups and 0.144–0.155 ms
in each remaining quarter, splitting at group indices 15, 31 and 46.
The trace does not establish why the start was slower. Burst throughput
fell from 30.14 to 28.68 MiB/s, while the longest sync after a 576 MiB
burst fell from 159.70 to 99.87 ms. With just 14 and 15 bursts, the
reported burst sync p99 is the maximum.

| Policy | GiB | Seconds | MiB/s | Moved GiB | Resets | Writes | Syncs | Write stalls | Sync stalls |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Assisted | 101.625 | 1229.1 | 84.67 | 24.51 | 250 | 1,388,544 | 3,614 | 32 | 2 |
| Reserve | 105.3125 | 1227.1 | 87.88 | 19.43 | 248 | 1,439,744 | 3,735 | 0 | 0 |

| Workload | MiB/s | Write p50 | Write p99 | Write p99.9 | Max write | Sync p99 | Max sync | Write stalls | Sync stalls |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Assisted 128 KiB stream | 121.21 | 0.088 | 35.033 | 81.426 | 2454.941 | 72.213 | 134.662 | 27 | 0 |
| Reserve 128 KiB stream | 133.14 | 0.076 | 35.014 | 77.225 | 373.470 | 72.376 | 100.603 | 0 | 0 |
| Assisted 4 KiB hot | 13.08 | 0.091 | 0.155 | 0.307 | 1202.934 | 106.759 | 168.589 | 2 | 0 |
| Reserve 4 KiB hot | 12.76 | 0.092 | 0.553 | 1.806 | 111.976 | 65.178 | 335.016 | 0 | 0 |
| Assisted 64 KiB hot | 35.29 | 0.172 | 46.608 | 57.016 | 65.561 | 835.332 | 1511.532 | 0 | 2 |
| Reserve 64 KiB hot | 36.03 | 0.177 | 47.903 | 59.952 | 117.799 | 120.918 | 794.473 | 0 | 0 |
| Assisted 64 KiB burst | 30.14 | 0.810 | 27.818 | 91.692 | 1424.149 | 159.697 | 159.697 | 3 | 0 |
| Reserve 64 KiB burst | 28.68 | 0.835 | 30.806 | 93.248 | 178.683 | 99.865 | 99.865 | 0 | 0 |

## GC and sync counters

The reserve mount ran 992 turns while ordinary space remained and
1,019 turns on live sources with writable tails. These counts overlap.
Of 214 loans, 119 used the new partial-source check. No synchronous
fallback was needed during sync or elsewhere. Foreground requests
still assisted 256 times and shared the worker's lock.

The one 794.47 ms sync followed a hot 64 KiB phase with 8 MiB of
overwrites. Its preceding sample had 546.09 MiB free, just above the
512 MiB reserve plus the 32 MiB lead. The phase moved 96 MiB and
released one zone. The maximum sync drain was 790.05 ms, while no sync
barrier exceeded 60.41 ms. These are separate maxima. Phase samples
cannot isolate each component of a single syscall. Future tests should
track the number of publications and GC turns in each drain and compare
the 4 KiB start-up behavior across repeat runs.

Mount counters include activity outside timed phases. Reads and
publications are components of move time. Barrier and remaining
logical reset times are separate. Physical resets may finish later.

| Mount counters | Assisted | Reserve |
|---|---:|---:|
| First sampled free append space (MiB) | 844.53 | 709.59 |
| Productive turns | 2427 | 2505 |
| Allocation assists | 264 | 256 |
| Yields | 2252 | 2257 |
| Fallback attempts | 75 | 0 |
| Max turn (ms) | 149.11 | 212.23 |
| Max fallback (ms) | 2367.63 | 0.0 |
| Source reads (s) | 98.44 | 74.58 |
| Publication (s) | 130.34 | 101.58 |
| All moves (s) | 239.11 | 184.33 |
| GC barrier (s) | 1.35 | 1.38 |
| Remaining logical reset (s) | 2.27 | 3.75 |
| Peak dirty (MiB) | 9.31 | 8.0 |
| Final trigger (MiB) | 4.38 | 4.6 |
| Worker share of drained bytes (%) | 83.07 | 83.71 |
| Max sync drain (ms) | 1482.66 | 790.05 |
| Max sync barrier (ms) | 64.59 | 60.41 |
| Max full checkpoint (ms) | 36.88 | 40.61 |

## Verification and reproduction

The [test log](evidence/s4-reserve.log) records the recovery tests,
sanitizer and VM results, binary hashes and the final hardware
verification. The new run closed with no dirty data. The stage was
removed before reopening and comparing all 19 GiB with regenerated
bytes. The digest matched the previous file. There were no new member
errors or timeouts. The bounded loop mapping was detached. Only
software faults were injected. Physical power loss remains untested.

The [offline commands](../benchmarks/README.md#hc620-long-overwrite-and-burst-test)
validate the [assisted trace](../benchmarks/results/s4-hc620-soak-assisted.jsonl.gz)
and [reserve trace](../benchmarks/results/s4-hc620-soak-reserve.jsonl.gz)
and reproduce the [assisted CSV](../benchmarks/results/s4-hc620-soak-assisted.csv)
and [reserve CSV](../benchmarks/results/s4-hc620-soak-reserve.csv).
