# Preserving writeback GC lead when the dirty watermark falls

These [verified traces](summary.csv) compare commit `7aa353d` with the
same build plus the `src/fs/gc.cpp` change from `342235e`. Both use
the [512 KiB estimator](../../shorafs-t1-service.md) and the
[small-zone rules](../s6-gc-small/README.md). The driver and its
measurements are unchanged.

## Trigger

The worker prices the live bytes of the best sealed source before
considering the dirty queue. The comparison below uses the room left
after that charge. Placement still needs a distinct tail large enough
for the whole source.

* At the first busy turn of a burst, the old rule allowed the actual
  queue, another dirty threshold, one 2 MiB worker drain and 2 MiB for
  foreground pressure. At the threshold that gave 20 MiB for an 8 MiB
  queue but only 12 MiB for a 4 MiB queue. A slow publication can push
  the threshold down just when a dense source needs many turns.
* With a busy queue and new staging activity, the candidate budgets
  two full 8 MiB pipeline windows minus the current trigger, in
  addition to the actual queue and those same margins. At the trigger
  this gives 20 MiB regardless of the estimated drain cost. The extra
  lead over the old rule is at most 8 MiB. Completed drains since the
  last successful sync consume the window down to zero. The estimate
  affects scheduling only. It reserves no additional space and allows
  no extra dirty data.
* The adjustment remains confined to pipelined Format 3 writeback,
  at least 20 logical zones larger than 32 MiB, at least 16 MiB of
  staging and non-streaming activity. A short age-triggered queue,
  a quiet retry after a reset and an 8 MiB trigger keep the old rule.
  Gains below 8 MiB retain the 1/64-zone minimum and lead cap. Existing
  early-space checks, yield under pressure, half-zone loan floor,
  relocation budget, live-reference checks, reset and durability
  ordering all still apply.

The dense GC regression delays one read in a 512 KiB sample, which
drives the trigger to 4 MiB. With 15.5 MiB beyond a sealed 56 MiB
victim the old code drains instead of starting GC. The candidate
starts a bounded move. An injected cut follows its first slice.
A second case completes the move with 16 MiB beyond the next victim
and checks that another turn on the same queue drains data. Both
reopen after loss of volatile data, scratch and one RAID10 member.

## Measurements

The original [maintenance benchmark](../../shorafs-maintenance.md)
uses four adaptive writers and its real background thread on a sparse
in-memory v9 RAID10. The 19 GiB file occupies 38 of 40 logical 512 MiB
zones. Both stages have 512 MiB of scratch. Each of 96 batches makes
4,096 uniform 4 KiB overwrites and one sync. Each run ends with a
cache-free comparison of all 20,401,094,656 bytes.

Measured in table order on the same three logical CPUs with the four
trials run serially. Each row is one completed trace. A candidate run with the
edit cache enabled received SIGTERM after 64 batches and was restarted
from the beginning. The host also ran other large simulations,
builds and tests. Times include host scheduling. Use the actor
counters and recovery checks to compare behavior. Wall times here
provide no hardware estimate or latency bound. The simulations
exclude physical seek times, FUSE and device cache latency.

Sync includes the guard wait and hold. P99 is the worst batch request
P99. The three blocking columns count full collections, attributed
to the worker, foreground writes and sync. Moved bytes also include
bounded slices.

| Build and edit cache | MiB/s | P99 ms | Max request ms | Requests ≥1 s | Max sync ms | Syncs ≥1 s | Worker blocking | Write blocking | Sync blocking | Moved MiB |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| baseline-off | 10.89 | 80.58 | 837.70 | 0 | 1687.91 | 2 | 0 | 2 | 3 | 21,520.1 |
| candidate-off | 7.38 | 98.38 | 1544.47 | 10 | 706.89 | 0 | 0 | 0 | 0 | 22,014.4 |
| candidate-on | 10.04 | 96.71 | 1423.63 | 23 | 682.60 | 0 | 0 | 4 | 0 | 22,013.4 |
| baseline-on | 9.89 | 60.24 | 790.27 | 0 | 1903.07 | 6 | 0 | 0 | 6 | 21,520.8 |

The candidate completed both traces without a blocking collection
inside sync. Both still reached a 4 MiB dirty trigger. The candidate
with the edit cache enabled charged four blocking collections to
foreground writes in batches 34, 36, 39 and 43.

Long foreground waits remain. All 33 candidate requests lasting
at least one second spent at least that long in guard acquisition
including the queue. The worst candidates with edit caching off and
on spent only 41 and 16 microseconds respectively in the filesystem
write itself. The benchmark counted 1,025 and 642 peer completions
from immediately before timestamping arrival to guard acquisition.
The 33 slow requests occurred in batches
88, 92, 93, 95 and 96. The whole-batch GC audit counters for affected
batches ranged from 571 to 1,251 ms. These timings cannot attribute a
specific request wait to one audit, owner or queue decision.

The earlier moves cost one extra reset in each trace. Do not infer
a throughput gain or elimination of foreground stalls from the
improved sync times.

## Replay

Build `shora_fs_maintenance` from the baseline and candidate with
normal writeback. The archived trials used GCC with C++20, `-O2` and
pthreads. Keep each run's CSV and log together and check its exit
status. To repeat the run order, set `base` and `candidate` to the
two executables, choose three available logical CPUs and run the
following in an empty directory.

```sh
set -eu
measure_gc_lead() {
    label=$1
    executable=$2
    shift 2
    taskset -c 4,5,6 "$executable" --writers 4 --batches 96 --adaptive "$@" \
        > "$label.csv" 2> "$label.log"
}
measure_gc_lead baseline-off "$base"
measure_gc_lead candidate-off "$candidate"
measure_gc_lead candidate-on "$candidate" --stage-tree-cache
measure_gc_lead baseline-on "$base" --stage-tree-cache
```

Verify all archived runs from the repository root.

```sh
dir=docs/evidence/s6-gc-lead
python3 benchmarks/shorafs_maintenance.py --csv --batches 96 "$dir"/traces/*.csv | cmp - "$dir"/summary.csv
```
