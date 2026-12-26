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

## Checkpoint encoding and tree edits

[64 traces with recovery logs](../benchmarks/results/s6-editor.zip) ·
[Per run](../benchmarks/results/s6-editor.csv) · [Two-run medians](../benchmarks/results/s6-editor-pairs.csv) ·
[One-second counts and peak breakdowns](../benchmarks/results/s6-editor-tails.csv)

All one-second calls in this comparison came from a single control run,
`u4a-off-2-old`, with two slow writes and two slow syncs. Both writes waited at least one
second. Neither slow sync did a blocking collection. In the worst sync
(batch 17), drain took 1,262.29 ms and the barrier took 11.31 ms.
The candidate had no one-second calls in this sample.

| Address range | Build | Worst batch P99, ms | Max write / sync, ms | Writes / syncs ≥1 s |
|---|---|---:|---:|---:|
| Whole file | Control | 95.84 | 1,086.88 / 1,276.11 | 2 / 2 |
| Whole file | Candidate | 74.96 | 876.65 / 736.67 | 0 / 0 |
| First GiB | Control | 167.37 | 534.66 / 725.77 | 0 / 0 |
| First GiB | Candidate | 129.89 | 430.99 / 471.58 | 0 / 0 |

Median throughput increased in 14 of 16 settings. With the edit cache
on, four ordinary writers over the whole file fell from 15.06 to
14.38 MiB/s and four adaptive writers in the first GiB fell from
49.38 to 48.20 MiB/s. The uniform four-writer FIFO case with the cache
on rose from 8.25 to 12.75 MiB/s, with control rates of 6.48 and
10.02 MiB/s. The spread warrants further repetitions.

This comparison used the same sync phase measurements on logical CPUs
19–21. The control used `7b4def6` and the candidate used `bef5c73`.
They differ in checkpoint packing, fixed leaf encoding and tree edits
among other changes. These results describe their combined effect.
Interrupted positions rerun from scratch were `u4a-off-0-new`,
`u4f-on-3-new`, `u4f-off-2-new`, `h4a-on-2-old`,
`u1d-on-0-old` and `u1d-on-2-new`.

## Starting relocation earlier during a burst

[64 traces with recovery logs](../benchmarks/results/s6-lead.zip) ·
[Per run](../benchmarks/results/s6-lead.csv) · [Two-run medians](../benchmarks/results/s6-lead-pairs.csv) ·
[One-second counts and peak breakdowns](../benchmarks/results/s6-lead-tails.csv)

Earlier relocation removed the one-second syncs observed in the control
but left more one-second write waits. All 53 slow control syncs ran
blocking collection. The worst sync spent 2,483.23 ms draining and
5.93 ms in the barrier. No candidate sync collected synchronously.
The worker completed 99 more resets during uniform writes.

| Address range | Relocation | Writes ≥1 s | Syncs ≥1 s | Blocking collections during sync | Worker resets | Worst batch P99, ms | Max write / sync, ms |
|---|---|---:|---:|---:|---:|---:|---:|
| Whole file | Control | 6 | 53 | 78 | 610 | 111.68 | 1,486.04 / 2,489.18 |
| Whole file | Earlier | 38 | 0 | 0 | 709 | 159.86 | 2,056.88 / 721.17 |
| First GiB | Control | 0 | 0 | 0 | 71 | 163.33 | 471.54 / 690.49 |
| First GiB | Earlier | 0 | 0 | 0 | 72 | 110.42 | 527.52 / 471.70 |

All 38 slow candidate writes waited at least a second. Thirty were in
`u4d-off-3-new` alone. That run achieved 6.38 MiB/s, versus 13.39
in its other repetition. Batch 89 included a 2,056.67 ms guard wait
followed by a 0.22 ms hold. The other eight slow writes occurred
with the edit cache enabled, across ordinary (1), FIFO (4) and
adaptive (3) admission. Five of eight uniform settings improved in
median throughput. A guard wait alone cannot identify the owner or
how much time the scheduler gave it.

Both builds used `8e24272` with the GC object built separately using
Clang 18 at `-O3`. Only the candidate included the lead change from
`342235e`. Both ran on logical CPUs 0–2. The interrupted positions
repeated from scratch were `u4a-on-1-new`, `u4d-off-0-new`,
`h4a-on-1-old` and `h4f-off-3-new`.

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
e=pace  # pace, editor or lead
python3 ../shorafs_maintenance.py --csv --batches 96 "s6-$e.zip" | cmp - "s6-$e.csv"
python3 ../shorafs_pairs.py "$e" "s6-$e.zip" | cmp - "s6-$e-pairs.csv"
python3 ../shorafs_pairs.py "$e" "s6-$e.zip" --tails | cmp - "s6-$e-tails.csv"
```
