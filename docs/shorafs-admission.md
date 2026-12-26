# S4 · Sustained writes, GC and sync stalls on four HC620 drives

**Concurrent syncs stayed below a second, but writes still stalled.**
Across 74 groups, the final build completed 681,984 writes and 2,220
syncs. Eighteen writes took at least one second, all with eight clients.
The highest sync latency was 575.31 ms. In the separate single-writer
test, ten writes exceeded a second and the longest took 3.23 s.
For the same first 32 groups the final build raised concurrent throughput
from 16.27 to 20.07 MiB/s against the original, while serial throughput
fell from 99.46 to 58.96 MiB/s. Keep the write pipeline opt-in.

## Test conditions

All three builds ran once on tauNAS001 with Linux 7.3.4+deb13-amd64,
four HC620 drives and native RAID10 with 64 KiB units. A 19 GiB file
occupied 38 of 40 zones' worth of space in a **20 GiB logical volume**.
Physical drives had additional free bands. This is a 95% logical test.
The [original run](shorafs-concurrent.md) describes the workload and
verification. The two new builds used the same format 2 filesystem with
one FUSE worker, no frontend prefetch, a 64 KiB RAM cache, the write
pipeline, reset pacing and 512 MiB of direct file staging inside the
same bounded 8 GiB Optane region. The stripe read cache, RAID staging
and clean SSD tier were off. The disks' write caches remained enabled.

* `grouped` is the previous [slot and overwrite policy](rfcs/0038-shorafs-staging-groups.md).
* `paced` combines adjacent victim reads and allows sealed victims
  with up to 5/8 live data. It advances GC on admission only while
  total staged bytes exceed total bypass overwrites.
* `mixed` checks the current traffic class and available contiguous
  space. It also groups distant overwrites without walking every
  untouched mapping between them. See [RFC 0039](rfcs/0039-shorafs-admission.md).

Each serial replay overwrote the first 384 MiB. The next mount
alternated four and eight writers sharing a file descriptor, with
disjoint ranges in a 32 MiB hot set or the first GiB. Every mount
used new scratch. After each timed run, scratch was removed. The
concurrent workload's changed GiB was checked against the page oracle
before restoring it. A further HDD-only reopen verified the SHA-256
of all 19 GiB. Device error and timeout counts did not increase.
No hardware power was interrupted.

## Equal work

The first 32 groups write 53.9375 GiB for one writer and 10.5 GiB
for concurrent writers. Latency is in milliseconds. Percentiles are
nearest-rank values pooled by syscall. Slow calls took at least one
second. Several clients may stall during one event. Elapsed time
includes generation, writes and syncs, excluding mounts, space
queries and verification. A phase runs from first start to last finish.

| Writers · build | GiB | s | MiB/s | Write p99 | Sync p99 | Max write | Max sync | Slow writes | Slow syncs | GC GiB | Resets |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 · grouped | 53.938 | 555.3 | 99.46 | 31.81 | 92.74 | 357.93 | 131.12 | 0 | 0 | 10.03 | 127 |
| 1 · paced | 53.938 | 926.9 | 59.59 | 35.92 | 99.59 | 2764.38 | 218.05 | 10 | 0 | 48.80 | 205 |
| 1 · mixed | 53.938 | 936.8 | 58.96 | 36.40 | 101.50 | 3231.50 | 332.88 | 9 | 0 | 50.48 | 208 |
| 4/8 · grouped | 10.500 | 660.9 | 16.27 | 208.44 | 550.52 | 2804.30 | 2326.19 | 73 | 2 | 10.03 | 41 |
| 4/8 · paced | 10.500 | 731.8 | 14.69 | 265.75 | 577.28 | 1592.94 | 1592.73 | 8 | 2 | 14.70 | 50 |
| 4/8 · mixed | 10.500 | 535.8 | 20.07 | 239.35 | 261.59 | 1138.79 | 575.31 | 13 | 0 | 14.97 | 51 |

Initial write pointers, fragmentation, GC work and host load differed
between runs. Only the two new concurrent runs logged each callback.
The same request sequence does not imply the same physical work.
Throughput differences cannot be assigned to any single change.

## Complete replays

Each replay exceeded 1,200 timed seconds. Serial runs include a
final restore group. The concurrent restoration is outside timing.
GC columns use differences in phase-end counters.

| Writers · build | GiB | s | MiB/s | Write p99 | Sync p99 | Max write | Max sync | Slow writes | Slow syncs | GC GiB | Resets |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 · grouped | 118.938 | 1224.5 | 99.46 | 31.55 | 90.13 | 357.93 | 131.12 | 0 | 0 | 21.82 | 280 |
| 1 · paced | 71.250 | 1230.3 | 59.30 | 35.87 | 97.55 | 2764.38 | 218.05 | 15 | 0 | 64.57 | 271 |
| 1 · mixed | 69.125 | 1259.6 | 56.20 | 47.80 | 103.01 | 3231.50 | 332.88 | 10 | 0 | 70.48 | 278 |
| 4/8 · grouped | 19.688 | 1236.6 | 16.30 | 208.52 | 594.88 | 2804.30 | 2326.19 | 170 | 5 | 18.97 | 77 |
| 4/8 · paced | 17.719 | 1224.7 | 14.82 | 261.15 | 577.28 | 1592.94 | 1592.73 | 14 | 2 | 24.98 | 85 |
| 4/8 · mixed | 24.281 | 1229.6 | 20.22 | 241.19 | 270.88 | 1146.17 | 575.31 | 18 | 0 | 34.33 | 117 |

### Final build by operation

| Writers · workload | MiB/s | Write p50 | p99 | p99.9 | Max write | Sync p99 | Max sync | Slow writes | Slow syncs |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 · stream | 65.83 | 0.080 | 67.312 | 135.817 | 3231.501 | 80.565 | 108.802 | 6 | 0 |
| 1 · hot4 | 9.247 | 0.083 | 0.159 | 74.002 | 249.846 | 90.420 | 157.482 | 0 | 0 |
| 1 · hot64 | 53.74 | 0.151 | 0.282 | 77.561 | 178.041 | 163.926 | 332.880 | 0 | 0 |
| 1 · burst64 | 37.932 | 0.152 | 27.646 | 111.547 | 1884.884 | 68.505 | 68.505 | 4 | 0 |
| 4 · hot4 | 5.44 | 0.103 | 74.908 | 198.529 | 578.425 | 253.582 | 575.306 | 0 | 0 |
| 4 · random64 | 24.966 | 1.046 | 184.417 | 410.316 | 704.993 | 434.396 | 537.284 | 0 | 0 |
| 4 · burst64 | 23.003 | 0.886 | 231.225 | 453.248 | 755.048 | 187.344 | 195.071 | 0 | 0 |
| 8 · hot4 | 6.267 | 0.098 | 127.737 | 265.066 | 638.262 | 280.073 | 369.892 | 0 | 0 |
| 8 · random64 | 22.204 | 2.273 | 407.958 | 831.869 | 1049.643 | 375.452 | 549.606 | 3 | 0 |
| 8 · burst64 | 22.931 | 2.188 | 411.847 | 741.051 | 1146.168 | 331.156 | 390.446 | 15 | 0 |

## Reading the slow calls

The [timing join](../benchmarks/shorafs-concurrent-report.py) checks
each callback against the calling Linux thread, operation and syscall
interval. Pre-callback time includes kernel and FUSE queueing, delivery
and scheduling. It bounds queueing from above. Service includes any
foreground GC and sync work. After-service time includes trace output,
reply and wakeup. Do not add independently computed percentiles.

The first attempt had **zero synchronous GC fallbacks** during its
concurrent run, down from 41 in the previous run. It still had 14 slow
writes and two slow syncs, all during random 64 KiB updates. Nine calls
spent over a second before callback entry. In group 2 a sync took
1,592.73 ms. Its drain alone took 1,488.45 ms, the HDD barrier took
15.92 ms and there was no GC. Three neighboring writes each waited
over 1.5 seconds before entry and then ran in less than 0.2 ms.
The other five affected phases recorded relocation. The longest
individual foreground GC contribution was below one second.

On serial traffic the cumulative ratio suppressed every admission
turn in `paced`. There were 153 synchronous fallbacks. The first 32
groups relocated almost five times as much data as the prior serial
run. This motivated checking each transition between bypass and
staging and allowing early collection during the stream.

With `mixed`, all 18 slow concurrent writes occurred in five phases with
relocation. No synchronous GC fallback occurred in that run. Nine of
the calls waited at least one second before callback entry. None spent
that long in the lock, their own service, GC work, drain or barrier.
In group 73, the 1,146.17 ms burst write spent 992.6 ms before entry,
23.9 ms waiting for the lock and 129.6 ms in service, including 129.3 ms
of GC. Multiple slow calls overlapped in four of the five phases.
The evidence points to accumulated waits behind other requests. It
cannot distinguish kernel scheduling from all other pre-entry delays.
The 116 phases without relocation saw no slow calls.

Serial traffic still forced 31 synchronous collections. The longest
took 3,077.55 ms for an 8 MiB request, moving 321.30 MiB with a 512 MiB
contiguous tail. The serial run retained aggregate counters only, so
the longest GC cannot be matched to a particular write. The two new
serial runs also relocated far more live data than the original. Before
tuning the victim threshold, reproduce the same fragmentation on each
run and log the slow serial calls. For the concurrent case, measure
queue depth ahead of the callback and vary the worker count separately
from the collector. Keep the safety check on the last usable tail.

## Reproduction and evidence

* [Offline commands](../benchmarks/README.md#concurrent-hc620-overwrites)
  recompute the reports from the archived traces. Select groups below
  32 and sum bytes and wall times before dividing for equal-work rates.
* First attempt · [serial](../benchmarks/results/s4-hc620-soak-paced.csv),
  [concurrent](../benchmarks/results/s4-hc620-concurrent-paced.csv),
  [components](../benchmarks/results/s4-hc620-concurrent-paced-timings.csv),
  [slow calls](../benchmarks/results/s4-hc620-concurrent-paced-outliers.csv),
  [recovery and test evidence](evidence/s4-paced.log).
* Revision · [serial](../benchmarks/results/s4-hc620-soak-mixed.csv),
  [concurrent](../benchmarks/results/s4-hc620-concurrent-mixed.csv),
  [components](../benchmarks/results/s4-hc620-concurrent-mixed-timings.csv),
  [slow calls](../benchmarks/results/s4-hc620-concurrent-mixed-outliers.csv),
  [recovery and test evidence](evidence/s4-mixed.log).

The hardware binaries were built from isolated format 2 snapshots.
The [integrated regression suite](evidence/s4-integrated.log) covers the
later format 3, RAID staging and frontend options separately.
