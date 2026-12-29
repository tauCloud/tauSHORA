# Measuring foreground contention with fs_maintenance

`shora_fs_maintenance` uses the actual shoraFS maintenance thread and its foreground guard. The benchmark never calls `writeback_step()` or `maintain()` itself. The separate `shora_fs_realzone` trace offers a fixed worker turn every sixteen writes under pressure. The two schedules can produce different queue depths, recovery work and latency.

This benchmark uses only sparse in-memory v9 members. Timings include the simulated storage operations and host scheduling. No HC620 seek time, Optane service time, FUSE request queue or physical durability is modeled.

The [24 full traces](s6-worker.md) compare the original scheduler,
worker handoff and checked tree decoder at 95% logical occupancy.
The [Chinese report](s6-worker.zh-CN.md) includes the same timing boundaries.

## Resumable reference checks

Before resetting an evacuated zone, GC independently walks the current
extent trees and counts live physical sectors by zone. An evacuation
hint cannot replace this walk. By default the worker completes the
check under the foreground guard. On a busy staged mount, a positive
`--gc-audit-nodes` permits it to yield between slices. One visited
inode or extent consumes one unit. The scan retains a bounded stack of
slot numbers and depths, counts by zone and bounded hints. No decoded
page, iterator into a mutable map or cursor borrowed from the writer
survives a yield.

The transaction number, source, generation and zone count must still
match on resume. Publication discards the unfinished scan. After four
discards without a completed scan, the next attempt finishes in a
single turn, so steady metadata edits cannot hold back reclamation or
the staging drain. That turn holds the guard for the whole scan. An idle
worker or a foreground request that needs space can finish the rest
in one turn. This budget cannot bound lock duration, I/O time or the
cost of selecting a victim. Read the `gc_audit_yields`,
`gc_audit_resumes` and `gc_audit_invalidations` counters alongside
`gc_audit_us`. The mount prints the three event counters with
`gc_audit_nodes` when slicing is enabled.

### Four writers at 95% occupancy

[Eight traces and recovery logs](../benchmarks/results/s6-audit.zip) ·
[Per-run results](../benchmarks/results/s6-audit.csv)

Each run updated 393,216 pages in 96 batches. After losing both
stages, every run checked all 20,401,094,656 live bytes. All eight
finished with zero write requests and zero syncs at or above one
second. Throughput is the median of two runs. The three latency
columns take the largest observation across the two runs. Event
counts are sums.

| Workload | Budget | MiB/s | Write max ms | Guard hold max ms | Sync max ms | Yields | Resumes | Discards |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Uniform | Off | 9.11 | 804.51 | 232.77 | 661.71 | 0 | 0 | 0 |
| Uniform | 8,192 | 8.76 | 648.95 | 637.30 | 725.80 | 1,119 | 1,119 | 0 |
| First GiB | Off | 23.53 | 421.45 | 126.23 | 599.67 | 0 | 0 | 0 |
| First GiB | 8,192 | 24.67 | 389.01 | 128.48 | 577.91 | 84 | 62 | 22 |

The largest write fell in both cases. Uniform throughput fell 3.8%
and the largest uniform hold increased. Hot throughput rose 4.9%.
The two repetitions on a shared host do not establish a stable latency
gain. Slicing remains opt-in. The uniform order was off/on/on/off,
then hot on/off/off/on, using Clang 18 release on the same three
logical CPUs. A terminated hot run was repeated in its original slot.
Only completed runs are included. Both FIFO and the staging edit cache
were disabled. The traces predate the four-discard limit.

```sh
bin=build/linux/x86_64/release
"$bin/shora_fs_maintenance" --writers 4 --batches 96 --gc-audit-nodes 8192 >u1-on.csv 2>u1-on.log
python3 benchmarks/shorafs_maintenance.py --batches 96 --csv benchmarks/results/s6-audit.zip \
  | cmp - benchmarks/results/s6-audit.csv
```

## Running it

Build with the benchmark targets enabled and the normal write-back policy. Keep stdout and stderr together as a trace and a recovery log. A successful run requires exit status zero and the final cache-loss PASS line.

```sh
xmake f --benchmarks=y -m release
xmake -j2 shora_fs_maintenance
xmake run shora_fs_maintenance --smoke --writers 1 > uniform.csv 2> uniform.log
xmake run shora_fs_maintenance --smoke --hot --writers 4 > hot.csv 2> hot.log
```

Omit `--smoke` for a resource-intensive 19 GiB trace. The full geometry uses 44 physical 256 MiB zones on each of four simulated RAID10 members. Format 3 stores one file across 38 of the 40 logical 512 MiB zones. The 64 KiB RAID unit, 512 MiB file-stage and stripe-stage capacities, 64 MiB split cache, 131,072-page metadata arena and random seed 47011 match the single-thread trace. `--hot` restricts updates to the first two logical zones. The smaller geometry uses 32 MiB physical zones, a 2,432 MiB live file and a 16,384-page metadata arena. Its 128 MiB hot set preserves the same ratio. A minimum reclaim threshold in bytes can make uniform traffic on this geometry particularly costly.

The default full trace has 96 batches (`--batches 34..256`). The small trace defaults to eight (`--batches 6..16`). Each batch issues 4,096 overwrites of 4 KiB and one final sync. With `--writers 1|2|4|8`, each foreground writer has the same quota and one outstanding request. The precomputed random positions and per-write serials are assigned in actual lock acquisition order. This keeps the acknowledged reference image deterministic even if several writers update one page. A snapshot drops volatile member state after the last successful sync under the same guard. Recovery reopens without either scratch device, disables the stripe and file read caches, checks the file metadata and compares every byte with the reference.

## Reading the trace

- `total_ms` spans each batch through sync completion. It includes thread creation and joining for multiple writers. After the first batch it also includes processing and printing the preceding row while the guard was free. Redirect to a local file. Sampling member statistics, preserving the final snapshot and cold replay are outside this interval. Aggregate throughput is 16 MiB times the number of rows divided by the sum of the batch durations in seconds.
- `wait` measures the foreground acquisition call including owner bookkeeping. `hold` runs from acquisition through service and the in-lock accounting sample. `write` measures just the filesystem call inside that interval. `request` adds the wait and hold for each operation before taking the percentile or maximum. A `_ge_s` column counts calls taking at least one second. The nearest-rank P99 in one row represents only that batch. Sync has its own wait, hold and pure service times in microseconds.
- Work counters are sampled under the guard before and after every foreground call. `worker_*` deltas come from gaps between consecutive foreground critical sections. `writer_*` counts work in the write calls and `sync_*` counts work in the final sync. The benchmark checks that these three paths reconcile to the whole interval. A worker can encounter blocking GC during an ordinary drain. A foreground writer can assist proactive GC. The actor and the reason for a move are distinct.
- `gap_gc` counts writes preceded by worker GC progress. `gap_drain` counts preceding gaps with drained bytes and no GC. `wait_gc_max_us`, `wait_drain_max_us` and `wait_other_max_us` partition waits by those preceding gaps. They do not establish exclusive responsibility for the delay. A single gap may contain several worker turns. A request may have waited through multiple peer operations. `write_gc_max_us` and `write_other_max_us` instead classify the call's own work. The two sync gap flags can both be true.
- `writer_streak` is the longest same-writer sequence within a batch. `max_peers` counts the most peer completions observed between sampling a request at entry and acquiring the guard. `busy_streak` counts consecutive transitions from a busy staging queue to a foreground request with no intervening worker drain or GC progress, including the final transition to sync. These diagnose contention. They do not prove a runnable thread was denied execution.
- `gc_plan_us` and `gc_audit_us` are batch-wide subsets of the GC time counters. Avoid adding them again to actor times. `worker_proactive` counts proactive drains. `stage_paced` counts high-water foreground drains. `stage_peak` and peak RSS are cumulative high-water marks. The RSS also includes the sparse test media.

## Foreground queue comparison

For two or more foreground writers, try the same run with neither queue option, with `--fair`, and with `--adaptive`. These options use the frontend's `fair_requests` directly. No FUSE session is created and cancellation is disabled. The real maintenance thread continues using its normal guard.

- `--fair` serializes admission to the owner in queue order. `--adaptive` allows a new arrival to compete for the guard while the oldest pending foreground request has waited less than 20 ms. The grace period does not bound total lock wait.
- `pending_peak` is a cumulative high-water mark and `passes` counts grace-period admissions in each batch. A pass need not win the mutex. `gate` measures admission up to the instant the caller may attempt the owner lock. `guard` measures the remaining acquisition time including queue departure. Both intervals are part of `wait`. They have separate distributions, so their P99s should not be added.
- `peers_p99` and `max_peers` count other completed writes between a request's initial sample and acquiring the guard. `peers_ge_writers` counts calls seeing at least as many peer completions as there are writers. The initial sample precedes enqueuing, so preemption there can raise even strict FIFO results above the number of competing writers.
- To verify a trace, pair `name.csv` with `name.log` captured from stderr. Run `python3 benchmarks/shorafs_maintenance.py --batches 8 name.csv` for an eight-batch run. The verifier accepts both the original columns and the extended queue columns. It checks counter reconciliation, latency bounds, configuration, batch count and the cacheless readback log. These particular traces recover full sealed zones and publish page-aligned updates. Revisit the space equation before using it for partial-zone recovery.

## Comparing complete runs

Use `python3 benchmarks/shorafs_maintenance.py --csv --batches 96 *.csv`
on a directory of full traces. The command checks every trace and its
recovery log before emitting the first row. It retains the input path,
so use relative paths when publishing a comparison.

Each summary uses the total bytes divided by total batch time.
`gc_median_batch_p99_ms` takes the median of the batch write P99s for
batches with at least one GC slice or blocking collection by any actor.
`worst_batch_p99_ms` uses the largest batch P99 in the whole trace.
The trace does not contain a pooled request P99. `sync_max_ms` and
`sync_ge_s` use the sum of the guard wait and hold for each individual
sync. `sync_service_max_ms` and `sync_service_ge_s` use the filesystem
call alone. Request wait and hold exceedances can overlap. Moved and
drained totals are bytes and GC planning and audit times are cumulative.

### Comparing edit cache and sync phases

For a series of runs, pass a flat ZIP of matching CSV and log files to
the same verifier. For example, `python3 benchmarks/shorafs_maintenance.py
--csv --batches 96 trials.zip` checks each pair in memory and emits one
row per run, sorted by name. Use distinct stems made of letters, digits,
underscores and hyphens. Do not include a summary or directories in the
archive. Duplicate names, missing partners and mismatched recovery logs
fail verification. Check the list of expected runs separately.

Pass `--stage-tree-cache` to enable reuse of verified nodes within
a packed Format 3 edit. The default remains off. Keep the writer count,
queue policy, batch count and geometry fixed when comparing runs.
`edit_hits` and `edit_misses` are batch deltas for these lookups only.
A read of an already modified node in the transaction bypasses this
cache. Both counters remain zero when this option is off.

Both settings now keep changed nodes in a per-edit hash table. Height
checks use the resident node directly. After the last rotation, the
editor sorts the changed nodes by slot before adding them to the
transaction. This preserves the original publication order, even when
deleting and reinserting a range reuses a slot. The initial allocations
are hints and grow with the edit. No table or pointer survives the edit.
The [extent tree tests](../tests/fs/tree_test.cpp) split a source into
seven extents, replace disjoint ranges in one batch and interrupt the
edit at each persistence event with original-node caching on and off.

The sync sample starts after foreground admission and the final worker
gap. `sync_us` measures wall time around the call, including the two
process CPU clock reads. `sync_cpu_ns` includes helper threads and can
exceed wall time. `sync_drain_ns` and `sync_barrier_ns` measure successive
phases inside the call. `sync_checkpoint_ns`, `sync_gc_plan_us` and
`sync_gc_audit_us` count work during the same sync and may overlap these
phases. Never add them to drain and barrier time. The fields without
the sync prefix still cover the entire batch.

The latest rows sample `sync_dirty_before` under the foreground guard.
It is the byte count the sync still needs to drain, after any worker
turn. The two `sync_threshold_*` values give the before and after dirty
watermarks in bytes. The matching `sync_cost_ns_per_mib_*` estimates use
nanoseconds per MiB. Zero means there has been no qualifying sample.
`sync_runs`, `sync_packed_runs` and `sync_packed_ranges` count publications,
packed publications and their ranges inside the sync. One publication
need not produce one timing sample. Reading the counters adds a small
cost to guard hold time outside the sync service clocks.

The verifier reconciles the backlog with the measured drain and checks
the watermark against each cost estimate, including page rounding.
Summaries keep the values paired with the slowest sync, plus the
maximum backlog, minimum thresholds and counts of nonzero samples at
each boundary. Older rows leave these fields blank in mixed reports.

The `--csv` comparison also accepts old traces, leaving missing fields
blank. The `worst_sync_*` fields describe the first batch attaining
`sync_max_ms` (wait plus hold), even when a different sync had the
highest service time.

For each batch the `worst_request_*` columns retain one write with the
largest wait plus hold, taking the first in lock order on a tie. Both
`index` (within the batch) and `writer` are zero-based. Gate plus guard
gives its wait. Write service is part of its hold. Both gap flags may be
set for the same worker gap. The aggregate wait distribution assigns
such gaps to GC. These flags describe only the immediately preceding
gap, even when an earlier operation contributed to the wait.

The comparison takes the matching fields from the first batch attaining
`request_max_ms`, independently of the slowest sync. It converts the
request times to milliseconds.

### Coverage of the slowest write's wait

For that same write, each batch now partitions the wait at the existing
admission timestamp. `gate` covers arrival through admission. `guard`
covers admission through acquisition of the foreground guard, including
queue departure. Without a gate, admission equals arrival. No extra
clock reads are needed. After the batch the benchmark walks writes in
guard acquisition order through the selected write. It intersects each
preceding measured hold and each intervening gap with these two
half-open intervals.

The fields `worst_request_gate_<kind>_ns` and
`worst_request_guard_<kind>_ns` give integer nanoseconds of coverage.
Sum across the four kinds to recover each phase, then divide by 1,000
to compare with the existing microsecond fields (ten significant digits).

* `peer` spans another writer's acquisition sample through the existing
  end-of-hold sample, after in-lock accounting and just before unlocking.
* `gc_gap`, `drain_gap` and `other_gap` classify the intervals between
  measured holds. Each uses the following acquisition's work counters.
  GC has priority, then drain alone, then neither. The first gap is
  clipped at arrival and the last ends at the selected acquisition.

`worst_request_<kind>_count` counts positive intersections with the
whole wait. `worst_request_<kind>_max_ns` is the longest single such
intersection. A segment spanning admission counts once, with its two
pieces combined for the maximum. The original `worst_request_peers`
samples the completion counter before timing arrival. A peer may finish
before the wait starts, so that count can exceed the peer intersections.

A gap can include unlock bookkeeping, scheduling delays or several
worker turns. A GC or drain flag refers to progress somewhere in the
full gap, possibly outside the measured overlap. These fields measure
time coverage only. They cannot establish worker service time, device
latency or a cause for the wait. The `--csv` summary converts the selected
batch's coverage durations to milliseconds and keeps the counts unchanged.
Comparisons with older traces leave unavailable measurements blank.

The [paired verifier](../benchmarks/shorafs_pairs.py) accepts a
`scan` archive with 64 complete 96-batch traces, including the
stage and overlap fields. It checks uniform and hot updates, one
and four writers, admission policy and the two edit-cache settings
against the scheduled positions. For each pair the coverage fields
come from the same request as `request_trace` and `request_batch`.
The sync maximum can come from a different run. Use

```sh
python3 benchmarks/shorafs_pairs.py scan local/scan.zip
```

### Time shares across scan batches

Run the [batch report](../benchmarks/shorafs_scan.py) on the same ZIP.

```sh
python3 benchmarks/shorafs_scan.py local/scan.zip > bands.csv
python3 benchmarks/shorafs_scan.py local/scan.zip --pooled > pooled.csv
python3 benchmarks/shorafs_scan.py local/scan.zip --samples > samples.csv
```

Each batch contributes one foreground write, the slowest of its 4,096
writes. The 6,144 samples exclude syncs. A batch with multiple one-second
writes contributes just one peak. Use these shares to describe batch
peaks only. They cannot recover the latency distribution of all writes.

The default output groups two runs (192 peaks) by workload profile,
edit cache and variant. Within each group `le250ms` includes 250 ms,
`gt250ms_lt1s` covers the open interval to one second, and `ge1s`
includes one second. `--pooled` combines profiles and cache settings
within each variant. `peak_count_pct` and `peak_time_pct` give each band's
shares of the group's count and summed peak time.

For each band, the eight gate and guard components, `own_write` and
`own_other_hold` divide the summed duration of its peaks. The latter
two measure the selected write call and its remaining in-guard time.
Percentages use sums of durations, so longer requests weigh more.
Component shares are blank for an empty band. The same gap caveats
apply to these shares.

`--samples` orders the individual measurements by decreasing duration,
with components in ms. Look up the ZIP entry named by `trace` and its
one-based `batch`. The zero-based `request_index` and `writer` identify
the selected write in that batch. No output is emitted until all
scheduled traces and recovery logs pass. Reusing an entire numeric trace
under a second name is rejected. Build identity still relies on the
experiment's provenance records.

### Checkpoint window accounting

The [checkpoint writer](../src/meta/checkpoint_store.cpp) groups
contiguous pages into runs of up to 1 MiB. For queued runs it now
packs up to 32 runs or 1 MiB at a time into one aligned write buffer.
Members share that immutable buffer until completion. Every member
still flushes before the first readback. Verification uses separate
read buffers and compares each page with its original data. A mismatch
prevents certification. The serial path retains its merged buffers.

The copy into the active window is part of `write_ns`. Earlier builds
included the cost of merging all pages in `encode_ns` and then copied
each window separately for each member. Compare the complete checkpoint
time when crossing that change. The [regression](../tests/meta/checkpoint_store_test.cpp)
corrupts the last byte of the second page in a run after the first
32 runs, then checks all 384 keys of the prior publication after restart.
