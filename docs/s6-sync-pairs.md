# S6 · Write waits and sync service at 95% occupancy

[中文](s6-sync-pairs.zh-CN.md) · [Raw CSV and recovery logs](../benchmarks/results/s6-sync.zip) ·
[32 runs](../benchmarks/results/s6-sync.csv) · [Matched pairs](../benchmarks/results/s6-sync-pairs.csv)

**All 21 writes lasting at least one second waited at least one second.
None held the filesystem guard that long.** There were also 41 syncs of
at least one second. None of those syncs performed a GC slice or reset.
In 13 cases there was no GC slice in the whole batch, including other
threads. This separates long waits from long drains on a shared host.

Each run issued 393,216 4 KiB updates with a sync every 4,096 updates.
The 32 runs covered 12,582,912 writes and 3,072 syncs. All passed a full
19 GiB comparison after discarding both scratch devices and volatile
state. The worker, foreground writers and sync path completed 784, 12
and 4 resets respectively, with zero blocking collections.

## Attribution

Only two runs contained any event of at least one second. Durations in
the table are milliseconds. All fields of a write come from one request.
All fields of a sync come from one invocation. Checkpoint work can occur
inside a drain. Process CPU time can span several threads.

| Run | Slow writes / syncs | Worst write batch | Admission / guard wait / hold | Worst sync batch | Total / drain / checkpoint / barrier | Process CPU during sync |
|---|---:|---:|---:|---:|---:|---:|
| u1d-0-off | 18 / 39 | 96 | 0 / 1495.27 / 0.21 | 57 | 1793.39 / 1778.15 / 898.93 / 15.23 | 1029.09 |
| u4a-2-on | 3 / 2 | 89 | 0.08 / 1092.07 / 0.13 | 89 | 1071.15 / 1069.32 / 434.74 / 1.81 | 1071.23 |

The two worst writes both saw a GC turn between foreground calls.
Neither write did its own GC. In the four-writer case 14 peer calls
also passed while the measured writer waited. Batch totals cannot
identify which peer or worker turn held the lock for how long.

The first single-writer control ran during other CPU-intensive tests,
including the sharded regression suite. Its 4.19 MiB/s became
13.52 MiB/s in the last control with the same executable and settings.
The latter maxima were 497.08 ms for writes and 426.75 ms for syncs.
Keep both controls. Two repetitions per setting with changing host
load cannot establish a cache benefit. These results also limit what
can be inferred from the [earlier eight runs](s6-worker.md).

## Protocol and replay

The [maintenance driver](../benchmarks/shorafs-maintenance.cpp) used
the implementation in `7b4def6` with the original `time.h` include
before the `ctime` cleanup. Its SHA-256 was
`080c4e40b8692413c3c4d040e36c0eeb245bd8806d739b3f05ca754d6456c113`.
Each process ran on the same three logical CPUs, on simulated native
v9 RAID10 with four members, 44 physical zones of 256 MiB per member,
a 20 GiB Format 3 volume and independent 512 MiB file and stripe stages.
The clean tier was disabled. These runs predate the [small publication
cost estimator](shorafs-t1-service.md). They exclude FUSE and physical
disk latency.

* `u` selects uniform writes over the whole file and `h` selects the first
  1 GiB. The digit is the writer count. The last letter selects the
  ordinary guard (`d`), FIFO admission (`f`) or adaptive admission (`a`).
* Each profile uses positions 0–3 in ABBA order. The packed edit cache
  starts on for u4d, h4d, h4a and h1d, off for the others. Each profile
  has two complete runs per setting. Interrupted attempts at u1d-2-on and
  h1d-1-off ended early and were repeated from scratch at the same position.
* Throughput includes sync and uses the total timed batches per run.
  The paired rate is the median of the two run rates rounded to four
  decimal places before aggregation. Each pair reports the worst
  individual batch P99. The one-second counters cover all calls.
  Pooled request percentiles are unavailable.
* The verifier checks schedule labels against recorded workload,
  policy, edit-cache state and telemetry, then validates all batches
  and recovery logs. Labels encode planned positions. The CSV itself
  cannot attest executable identity or actual execution order.

Run from `benchmarks/results` with Python 3.12.

```sh
python3 ../shorafs_maintenance.py --csv --batches 96 s6-sync.zip | cmp - s6-sync.csv
python3 ../shorafs_pairs.py cache s6-sync.zip | cmp - s6-sync-pairs.csv
```
