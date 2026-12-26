# S6 · Comparing foreground admission policies

The [probe](../benchmarks/shorafs-admission.cpp) compares the ordinary
maintenance guard, strict FIFO and the [adaptive policy](s6-adaptive-requests.md)
over four worker threads. The adaptive window equals one existing
interruption polling interval (20 ms) across all cases. The modes run
once per round, covering all six possible orders over six rounds.

* Four synthetic cases exercise a plain mutex. The no-op case has 65,536
  acquisitions. The other cases each have 160, requesting fixed sleeps
  of 2 ms or 8 ms or a repeating sequence of 0, 2, 0 and 8 ms inside the
  guard. The scheduler can prolong a sleep.
* Filesystem cases use real shoraFS reads and access-time updates with
  four sparse simulated HC620 members. Each mode reopens a fresh v9
  snapshot with 130 logical zones, 64 KiB stripe units, Format 3,
  393216 metadata pages, 16384 index cache pages per index and a
  16 MiB file cache. The sequential case reads 256 one-MiB blocks.
  Mixed reads interleave 128 sequential one-MiB blocks with 384 four-KiB
  reads at a fixed permuted stride across the 256 MiB file. All bytes
  are checked under the guard. The synthetic sleeps are absent here.
* Queue depth is 16. A completion issues another request. Guard wait
  runs from worker arrival until acquisition. Service time includes byte
  verification. Callback time combines these two. Queue response also
  includes waiting for a worker. `displaced` is the largest positive
  difference between completion position and request index. Scheduling
  can change that order before queue entry even with FIFO. `passes`
  counts opportunities to race for the guard behind a pending callback.
* The experiment skips kernel FUSE, transport, physical devices and
  interruption handling. None of these figures can diagnose a hardware
  stall without corresponding measurements from the target system.

## Measurements

Triples give **default / FIFO / adaptive** in that order. Each value is
the median of six runs. Rates use acquisitions/s for mutex cases and
MiB/s for file reads. Maximum wait is the median of per-run maxima.
The last column uses the median of the six paired relative rate changes
against FIFO, followed by the number of rounds in which adaptive won.
The [raw results](../benchmarks/results/s6-shorafs-admission.csv)
include P50, P99 and maximum for all four timing series in microseconds.

| Workload | Wall rate | Maximum wait (ms) | QD16 P99 (ms) | Rate vs FIFO |
|---|---:|---:|---:|---:|
| noop | 10335958.7 / 53517.5 / 5709844.7 | 3.20 / 1.78 / 3.73 | 0.01 / 0.57 / 0.02 | +10510.0% (6/6) |
| 2ms | 477.7 / 471.2 / 473.8 | 331.14 / 6.57 / 25.18 | 332.17 / 34.10 / 50.69 | +0.8% (5/6) |
| 8ms | 123.2 / 122.6 / 122.6 | 1284.37 / 24.73 / 40.70 | 1287.60 / 130.84 / 131.01 | -0.1% (2/6) |
| mixed-hold | 385.9 / 367.9 / 387.5 | 397.98 / 17.70 / 30.89 | 285.50 / 52.26 / 67.34 | +5.7% (6/6) |
| RAID10 seq-read | 773.1 / 636.7 / 712.4 | 319.10 / 13.27 / 25.85 | 244.57 / 34.70 / 48.07 | +9.4% (6/6) |
| RAID10 mixed-read | 608.4 / 582.3 / 669.5 | 157.98 / 7.25 / 24.40 | 21.67 / 15.06 / 28.72 | +15.9% (6/6) |
| RAID0 seq-read | 684.9 / 517.7 / 603.8 | 292.91 / 16.55 / 26.29 | 72.74 / 56.42 / 53.05 | +4.2% (3/6) |
| RAID0 mixed-read | 395.1 / 304.8 / 367.4 | 219.61 / 14.81 / 33.32 | 36.39 / 30.45 / 36.95 | +12.9% (4/6) |
| RAID5 seq-read | 405.9 / 284.1 / 391.7 | 320.10 / 23.83 / 31.55 | 180.20 / 90.28 / 86.41 | +11.8% (5/6) |
| RAID5 mixed-read | 736.4 / 631.5 / 708.6 | 130.16 / 3.72 / 21.73 | 34.04 / 8.75 / 25.31 | +5.3% (5/6) |
| RAID6 seq-read | 689.5 / 448.8 / 398.2 | 130.17 / 15.64 / 29.61 | 118.19 / 52.38 / 65.22 | -0.3% (3/6) |
| RAID6 mixed-read | 713.1 / 604.0 / 744.0 | 120.31 / 3.19 / 22.65 | 18.70 / 8.62 / 25.22 | +12.5% (6/6) |

The adaptive policy led strict FIFO in 38 of 48 paired filesystem runs.
Across the 24 sequential pairs, its median relative improvement was
5.9%. Across the 24 mixed pairs, it was 13.6%. RAID6 sequential reads
showed no consistent gain and the mixed-read queue P99 usually grew.
Treat the policy as an opt-in comparison until tested on target hardware.

Long simulated holds leave little throughput to recover. FIFO generally
gives the shortest worst waits. In file runs, three severely delayed
workers can leave the other worker processing almost all requests.
Fewer than 1% of calls can therefore account for the visible stalls.
Compare maxima alongside P99 and use the full request timing breakdown
when testing real workloads.

## Reproduction

The test used the a457510 library with Clang 18 at `-O1`, the foreground
queue changes, and two logical CPUs on a shared host. Use a matching
library build. The probe uses no hardware or mounted filesystem.

```sh
clang++-18 -O2 -std=c++20 -Iinclude -Itests benchmarks/shorafs-admission.cpp \
  build/linux/x86_64/release/libtau_shora.a -pthread -o shorafs-admission
MALLOC_MMAP_THRESHOLD_=33554432 MALLOC_TRIM_THRESHOLD_=1073741824 \
  taskset -c 4,5 ./shorafs-admission > admission.csv
```

Select an available pair of CPUs for the test host. Scheduling, allocation
and memory locality can change the ranking. Use separate target mounts
with and without `--fair-requests` and `--adaptive-requests` for a hardware
comparison and keep `--request-stats` consistent across all three.
