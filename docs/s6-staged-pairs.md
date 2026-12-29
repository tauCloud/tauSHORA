# S6 · Matched 95% occupancy tests of staged writes

[中文](s6-staged-pairs.zh-CN.md) · [Writeback controller](shorafs-t1-service.md) ·
[Earlier sync analysis](s6-sync-pairs.md) ·
[Worker handoff experiment](s6-guard-turns.md)

The [resumable reference audit](shorafs-maintenance.md#resumable-reference-checks)
adds eight four-writer runs with the staging edit cache disabled.
Those traces measure a different control and are reported separately.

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

## Reusing clean leaves while scanning for live extents

[64 traces with recovery logs](../benchmarks/results/s6-scan.zip) ·
[Per run](../benchmarks/results/s6-scan.csv) · [Two-run medians](../benchmarks/results/s6-scan-pairs.csv) ·
[One-second counts and peak breakdowns](../benchmarks/results/s6-scan-tails.csv) ·
[Wait overlap per setting](../benchmarks/results/s6-scan-overlap.csv) ·
[All batch peaks](../benchmarks/results/s6-scan-pooled.csv)

At 95% occupancy the uniform series went from 28 writes at or above
one second to one. The highest batch P99 fell from 241.934 to 163.558 ms,
the longest write from 2,063.768 to 1,053.456 ms and the longest sync
from 1,020.114 to 691.136 ms. Blocking collections in writers fell from
18 to seven. Worker resets rose from 701 to 711. The ordinary four-writer
rate changed from 8.59 to 7.73 MiB/s without cached edits and from 12.36
to 14.20 with them. Hot writes stayed below a second in both builds,
but their worst batch P99 rose from 92.785 to 108.481 ms and the longest
sync from 316.139 to 441.287 ms.

Take just the longest write per batch, including both regions, and
3,072 samples remain per build. Counts in (250 ms, 1 s) fell from 483
to 223 and those at or above a second fell from 13 to one. In batch 88
of `u4d-off-0-new`, the writer waited 1,053.373 ms for the guard and
held it for 0.083 ms. Gaps with GC progress overlapped 99.001% of its
latency. The gaps can also contain scheduling delays and unrelated work.
The overlap cannot attribute all that time to GC.

Both Clang 18 release builds used `f9b6566` on CPUs 3–5, with the
source and header changes of `5d7cf3e` reversed for the control. Both
have earlier relocation enabled. Interrupted positions `u4a-on-2-new`,
`h4d-on-2-old` and `h4a-off-2-new` were rerun. The second exited with
SIGSEGV before writing its header. Separate runs of that profile under
GDB and ASan/UBSan with leak checks completed the cold comparison.
The cause remains unresolved. Neither diagnostic run enters the data.

## Reusing dirty leaves during the same walk

[64 traces with recovery logs](../benchmarks/results/s6-dirty.zip) ·
[Per run](../benchmarks/results/s6-dirty.csv) · [Two-run medians](../benchmarks/results/s6-dirty-pairs.csv) ·
[One-second counts and peak breakdowns](../benchmarks/results/s6-dirty-tails.csv) ·
[Overlap by profile](../benchmarks/results/s6-dirty-overlap.csv) ·
[Pooled overlap](../benchmarks/results/s6-dirty-pooled.csv)

A faster repeated [metadata walk](shorafs-tree.md) did not predict faster
end-to-end writes. The candidate improved median throughput in two of
eight uniform settings and two of eight hot settings. In the uniform
runs the total time in final audits rose from 85.36 to 88.46 seconds,
with 709 and 711 worker resets. Discovery time rose from 167.23 to 173.38
seconds. Hot audits fell from 4.38 to 4.04 seconds.

| Workload | Build | Worst batch P99 ms | Longest write ms | Writes ≥1 s | Longest sync ms | Foreground blocking collections |
|---|---|---:|---:|---:|---:|---:|
| Uniform | Control | 91.60 | 934.58 | 0 | 579.34 | 7 |
| Uniform | Dirty leaves | 123.27 | 1,221.55 | 3 | 670.51 | 9 |
| Hot | Control | 99.16 | 555.40 | 0 | 471.99 | 0 |
| Hot | Dirty leaves | 122.56 | 397.24 | 0 | 370.69 | 0 |

The three slow requests all occurred in batch 88 of `u4d-off-0-new`.
The worst spent 608.51 ms behind other writers and 598.00 ms in gaps
that included GC. No sync took a second in either arm. These runs used
Clang 18 on CPUs 12–14, with `664791e` in both arms. The control reverted
only the source and header changes for dirty-leaf reuse in `9f384ab`.
A weak alias remains valid only until its overlay changes. Checkpoint
retirement, eviction, probe interruption and media damage are tested
separately.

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
e=dirty  # pace, editor, lead, scan or dirty
experiment=$e
if [ "$e" = dirty ]; then experiment=scan; fi
python3 ../shorafs_maintenance.py --csv --batches 96 "s6-$e.zip" | cmp - "s6-$e.csv"
python3 ../shorafs_pairs.py "$experiment" "s6-$e.zip" | cmp - "s6-$e-pairs.csv"
python3 ../shorafs_pairs.py "$experiment" "s6-$e.zip" --tails | cmp - "s6-$e-tails.csv"
case "$experiment" in
  scan|fragments|forecast|fragments256)
    python3 ../shorafs_scan.py "s6-$e.zip" --experiment "$experiment" | cmp - "s6-$e-overlap.csv"
    python3 ../shorafs_scan.py "s6-$e.zip" --experiment "$experiment" --pooled | cmp - "s6-$e-pooled.csv" ;;
esac
```
