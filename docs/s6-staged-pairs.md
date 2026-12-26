# S6 · Matched 95% occupancy tests of staged writes

[中文](s6-staged-pairs.zh-CN.md) · [Writeback controller](shorafs-t1-service.md) ·
[Earlier sync analysis](s6-sync-pairs.md)

## Cost sampling on small publications

[64 traces with recovery logs](../benchmarks/results/s6-pace.zip) ·
[Per run](../benchmarks/results/s6-pace.csv) · [Two-run medians](../benchmarks/results/s6-pace-pairs.csv) ·
[One-second counts and peak breakdowns](../benchmarks/results/s6-pace-tails.csv)

**Learning from small publications alone made uniform writes worse.**
The original controller in this experiment discarded every sample
below 512 KiB. The change in `7338855` accumulates successful publications
until they reach 512 KiB. Service cost was nonzero at 3,072 of 3,072
sync boundaries with the change, up from zero. The lowest trigger fell
from 8 MiB to 4 MiB. The old relocation policy also reduced its lead as
the trigger fell. These builds predate the [change to that
policy](shorafs-t1-service.md).

| Address range | Estimator | Writes ≥1 s | Syncs ≥1 s | Blocking collections during sync | Worker resets | Worst batch P99, ms | Max write / sync, ms |
|---|---|---:|---:|---:|---:|---:|---:|
| Whole file | Old | 0 | 0 | 0 | 720 | 70.78 | 862.46 / 804.53 |
| Whole file | Accumulating | 33 | 56 | 78 | 598 | 157.99 | 1,849.29 / 3,510.52 |
| First GiB | Old | 0 | 0 | 0 | 64 | 96.17 | 315.54 / 341.06 |
| First GiB | Accumulating | 0 | 0 | 0 | 70 | 105.26 | 272.74 / 328.03 |

All 56 long syncs performed blocking collection. All 33 long writes
waited a second or more. The worst write in `u4f-on-3-new`, batch 88,
spent 1,849.18 ms in FIFO admission, 0.10 ms waiting for the guard and
0.011 ms holding it. The next batch had the worst sync, with 3,508.23 ms
in drain and 2.26 ms in the barrier. Checkpoint work can overlap these
measurements. The controller made the two-run median slower in all eight
uniform settings. For example, four writers with FIFO admission and
the edit cache on fell from 11.54 to 9.74 MiB/s.

The Clang 18 driver came from `b1cae9c`. Both variants used the
`bef5c73` release library, changing only the estimator and its sample
state in the new build. Both ran on logical CPUs 12–14. The interrupted
positions repeated from scratch were `u4a-on-1-new`, `u4a-off-2-old`,
`u4d-on-2-new`, `h4f-off-1-old` and `h1d-on-0-old`.

## Protocol and replay

Each 64-run experiment uses four simulated v9 RAID10 members with
44 physical zones of 256 MiB each. The 19 GiB file occupies 95% of the
20 GiB Format 3 volume. File and stripe stages each hold 512 MiB.
Each run issues 96 batches of 4,096 updates of 4 KiB with a sync per
batch. All 64 runs in each archive passed an independent whole-file
comparison after dropping both stages and volatile state. The timed
part excludes this cold comparison. There is no clean tier, FUSE,
physical seek or actual power cut here.

Each region and build has 16 runs, 6,291,456 writes and 1,536 syncs.
The [schedule](../benchmarks/shorafs_pairs.py) covers one writer
with the ordinary guard and four writers with ordinary, FIFO or adaptive
admission, with and without the packed edit cache. Within each setting
positions 0–3 alternate ABBA or BAAB across cache modes. Each reported
rate is the median of two run rates including sync. The P99 column is
the largest individual batch P99. Each sync duration includes admission
and guard wait plus hold. The first tied worst event in sorted trace
order supplies the phase split. Blocking counts are collections, while
the slow-call columns count invocations. Other workloads ran on the
same host. Compare only within an experiment and retain both repetitions.

```sh
cd benchmarks/results
e=pace
python3 ../shorafs_maintenance.py --csv --batches 96 "s6-$e.zip" | cmp - "s6-$e.csv"
python3 ../shorafs_pairs.py "$e" "s6-$e.zip" | cmp - "s6-$e-pairs.csv"
python3 ../shorafs_pairs.py "$e" "s6-$e.zip" --tails | cmp - "s6-$e-tails.csv"
```
