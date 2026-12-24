# S4 · HC620 write pipeline, Optane capacity and sustained GC

The revised 128 KiB overwrite stream at 95% logical occupancy rose
from 9.91 to 103.98 MiB/s. Its longest write fell from 7.72 to 1.82 s,
with two writes still exceeding one second. The larger dirty backlog
improved burst throughput but increased the final sync cost.

## Setup and interpretation

Two consecutive runs on tauNAS001 used the same four HC620 HM-SMR
drives, Linux 7.3.4+deb13-amd64, native RAID10, 64 KiB member units and
512 MiB logical zones. Each mount used FUSE, a 64 KiB RAM cache, no
array read cache, no external clean cache, paced resets and a new direct
scratch file on ext4 on the separate Optane. Only the 8 GiB range
starting at 1 GiB was mapped. WCE stayed enabled. The array grew by 44
logical zones. Earlier test volumes remain allocated.

* **Initial** used the new 8 MiB append pipeline, contiguous slot I/O
  and a preliminary worker policy. A small hot-set drain could reduce
  the threshold to 1 MiB regardless of scratch capacity. Immediate slot
  reuse scattered subsequent 64 KiB transfers. Overwrites and relocation
  still used the earlier publication path.
* **Revised** used [the write pipeline](rfcs/0035-shorafs-pipeline.md)
  for overwrites and GC too, with FIFO slot reuse, packed disjoint ranges
  and threshold feedback gated by dirty bytes. Each low-fill trial used
  a new file alongside the first file. Live space rose from 640 MiB to
  1280 MiB on each 3 GiB volume. The high-fill trial reused its verified
  file and inherited the first run's zone layout.

This is one ordered comparison per configuration. Placement, previous
writes and multiple policy changes confound comparisons between runs.
The [previous 1 MiB append study](shorafs-optimized.md) used a shorter
stream and a different cache setup. Its results are historical context.

The [workload](../benchmarks/shorafs-capacity.py) issued blocking writes
from one process. Throughput includes data generation and explicit
`fsync` calls. Write percentiles cover individual `pwrite` calls only,
including those that filled a window. A fast buffered call can leave
work for a later writer or sync. Sync maxima exclude unmount.
The [report generator](../benchmarks/shorafs-capacity-report.py) pools
calls of the same kind across passes before computing nearest ranks.

## Three staging capacities

Each 3 GiB volume received a 640 MiB append in 128 KiB requests with a
sync every 64 MiB, then 2,048 random 4 KiB overwrites over 512 KiB
with a sync every 256 calls. The burst wrote 576 MiB in shuffled 1 MiB
groups with 16 shuffled 64 KiB writes per group and one final sync.
Finally 512 random 64 KiB updates covered a 16 MiB working set with a sync
every 64 calls. All writes over 64 KiB bypassed Optane. A bypass still
uses the volatile window on an eligible sequential stream.

| Policy | Stage MiB | Append MiB/s | Append p99 ms | Hot 4 KiB IOPS | Burst MiB/s | Burst sync ms | Hot 64 KiB MiB/s | Hot 64 KiB max sync ms |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Initial | 64 | 178.48 | 32.23 | 3387 | 10.95 | 43.5 | 5.93 | 256.9 |
| Initial | 512 | 170.65 | 34.03 | 3346 | 10.85 | 79.3 | 6.05 | 230.7 |
| Initial | 4096 | 166.18 | 34.27 | 3361 | 11.21 | 45.5 | 5.77 | 211.4 |
| Revised | 64 | 151.17 | 35.92 | 3661 | 39.38 | 377.7 | 36.51 | 112.7 |
| Revised | 512 | 154.71 | 35.39 | 3412 | 42.61 | 361.1 | 44.47 | 78.4 |
| Revised | 4096 | 157.46 | 34.87 | 3517 | 41.21 | 689.2 | 47.66 | 75.5 |

All six append streams grouped 5,120 requests into 80 publications.
The revised streams were slower than the initial ones. They started
alongside a previously written file and included a 355–389 ms maximum
write. Large requests bypassed the scratch file in both runs, so the
small differences between capacities do not isolate a cache effect.

The 64 KiB hot workload improved across all three capacities. The
revised 512 MiB run delivered 44.47 MiB/s with a worst sync of 78 ms,
compared with 6.05 MiB/s and 231 ms initially. The 576 MiB shuffled
burst also ran faster, including the final sync, but that sync took
361–689 ms compared with 44–79 ms initially. Each burst has only one
final sync. The table reports observations, not a latency percentile.

### Dirty data and sync cost

| Policy | Stage MiB | Peak dirty MiB | Final trigger MiB | Slot writes | Drain runs | Proactive MiB | Max drain ms | Max barrier ms |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Initial | 64 | 1.94 | 1.00 | 152985 | 2548 | 594.94 | 250.39 | 19.26 |
| Initial | 512 | 1.69 | 1.00 | 153331 | 2550 | 596.25 | 224.42 | 25.03 |
| Initial | 4096 | 1.50 | 1.00 | 152857 | 2558 | 597.19 | 188.85 | 30.18 |
| Revised | 64 | 18.38 | 4.50 | 39874 | 603 | 558.25 | 373.19 | 22.27 |
| Revised | 512 | 32.75 | 16.00 | 14407 | 602 | 544.25 | 355.85 | 25.83 |
| Revised | 4096 | 64.38 | 32.00 | 11776 | 572 | 512.68 | 684.33 | 20.03 |

Each low-fill run issued 11,776 eligible writes. In the 4 GiB revised
run, every eligible transfer fit in one slot write. At 64 MiB the ring
wrapped several times, requiring about 3.4 slot writes per transfer.
The revised worker published 513–558 MiB of the 607.95 MiB drained.
The peak dirty backlog was only 64.38 MiB even at 4 GiB. This workload
does not establish saturation throughput for a multi-GiB dirty set.

Drain and barrier maxima come from separate counters and may belong
to different calls. The revised 4 GiB run recorded a 684 ms drain and
a 20 ms maximum barrier. Future tuning should pace drains based on
measured time to empty the queue. Of the three sizes, 512 MiB is a
reasonable starting point for repeat tests. It had the fastest burst,
the shortest burst sync and similar hot-write throughput to 4 GiB.

## Sustained writes at 95% live space

The initial fill of 19 GiB in a 20 GiB volume averaged 186.0 MiB/s.
The measured overwrite phases used 512 MiB of staging. Each trial ran
four passes. Each pass overwrote the first 384 MiB in 128 KiB requests,
repeated the hot 4 KiB test and shuffled 128 distinct 64 KiB writes in
8 MiB before a final sync. Every phase ended with 19 GiB of live bytes.
This measures logical volume pressure on real drives. The rest of each
14 TB drive was outside this workload.

| Workload | MiB/s | Write p99 ms | Write max ms | Sync max ms | Writes ≥1 s | Syncs ≥1 s |
|---|---:|---:|---:|---:|---:|---:|
| Initial 128 KiB stream | 9.91 | 50.755 | 7719.32 | 5.93 | 2 | 0 |
| Initial 4 KiB hot | 12.86 | 0.167 | 0.44 | 64.26 | 0 | 0 |
| Initial 64 KiB hot | 8.67 | 50.701 | 59.99 | 302.18 | 0 | 0 |
| Revised 128 KiB stream | 103.98 | 45.859 | 1819.83 | 6.88 | 2 | 0 |
| Revised 4 KiB hot | 13.43 | 0.151 | 0.42 | 67.76 | 0 | 0 |
| Revised 64 KiB hot | 68.61 | 0.227 | 0.26 | 104.71 | 0 | 0 |

Across all overwrite phases, 1,600 MiB and 60 explicit syncs took
161.10 s initially and 17.62 s after revision (9.93 and 90.80 MiB/s).
The revised 128 KiB stream grouped 12,288 writes into 192 publications.
The 64 KiB hot phases each issued one sync after 8 MiB of writes.
The worker recorded no proactive drains on the revised high-fill mount.
The 8 MiB dirty peak and frequent syncs left all 45.91 MiB of surviving
dirty data to foreground drains. The hot-write gains in this trial
cannot be attributed to background writeback.

### Where the stalls remain

| Policy | Pass | MiB/s | Write max ms | Sync max ms | MiB moved in stream |
|---|---:|---:|---:|---:|---:|
| Initial | 1 | 11.62 | 50.57 | 4.29 | 0.00 |
| Initial | 2 | 9.44 | 7260.92 | 4.86 | 256.00 |
| Initial | 3 | 9.68 | 65.97 | 5.93 | 0.00 |
| Initial | 4 | 9.25 | 7719.32 | 5.56 | 256.00 |
| Revised | 1 | 107.39 | 363.45 | 6.88 | 0.00 |
| Revised | 2 | 85.81 | 1819.83 | 5.48 | 128.00 |
| Revised | 3 | 131.62 | 298.10 | 5.76 | 12.56 |
| Revised | 4 | 100.97 | 1538.97 | 5.43 | 128.05 |

Initially, the second and fourth stream passes each moved 256 MiB.
The two longest revised writes again occurred in passes two and four,
at calls 576 and 1,344 within the respective passes. Both calls filled
an 8 MiB window. Each pass moved about 128 MiB. The revised stream did
less relocation overall, and even the passes without a large evacuation
were substantially faster. These are short, preconditioned runs.
Neither run demonstrates steady-state whole-disk performance.

The revised mount reported three zone resets and 35 relocation
publications. Cumulative GC time was 3,304.54 ms for selection, reads,
writes and index publication, 24.20 ms for the barrier and 37.77 ms
for the remaining logical reset work. Asynchronous physical reset
completion may occur later. The longest array checkpoint was 40.47 ms.
These totals identify evacuation as the dominant GC cost. They do not
separate individual reads and writes or measure GC time per request.

Next measure the time spent reading live extents and submitting
replacements per victim. Test starting collection earlier and yielding
between bounded relocation groups so a writer need not wait for an
entire evacuation. Preserve the final live-sector recount and barrier.

## Verification

After each workload the test unmounted, removed the stage and reopened
the volume with no external cache. The mount checked the extent graph
and checksums. The test then read every byte of the target file and
compared it with regenerated data. The initial run also performed an
independent offline check. The revised run matched the initial digest
on all four volumes. All eight staged mounts closed with zero dirty bytes
and no cache errors. The member error and timeout counters did not grow.
Both bounded loop mappings were detached. No physical power cut was performed.

The [test log](evidence/s4-capacity.log) includes local software cuts,
sanitizer results, VM checks and hardware digests. To reproduce the
tables, use the [offline commands](../benchmarks/README.md#hc620-write-pipeline-and-optane-capacity)
with the [initial trace](../benchmarks/results/s4-hc620-capacity-initial.jsonl)
and [initial summary](../benchmarks/results/s4-hc620-capacity-initial.csv)
or the [revised trace](../benchmarks/results/s4-hc620-capacity-revised.jsonl)
and [revised summary](../benchmarks/results/s4-hc620-capacity-revised.csv).
