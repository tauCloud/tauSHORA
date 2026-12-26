# S6 RAID10 candidate probes

[中文结果](s6-candidate.zh-CN.md) · [48 mounts](../benchmarks/results/s6-candidate.jsonl.gz)
· [Trial details](../benchmarks/results/s6-candidate.csv)
· [Three-round summary](../benchmarks/results/s6-candidate-summary.csv)

This is a guest-only comparison of opt-in changes on one executable build.
The [existing dispatch matrix](s6-dispatch.md), hardware plan and production
defaults stay unchanged. All four sparse file members, cache files and mounts
are created on disposable QEMU tmpfs. The measurements cover guest CPU,
FUSE, scheduling and storage software. They cannot predict HC620 or Optane
performance, physical durability, or timings on an unloaded host.

## Three-round results

All 48 trials passed full-file verification after removing caches. The
guest used Linux 7.0.0-44-generic, fio 3.36, four TCG vCPUs and 3 GiB RAM.
The binaries came from `710370c` and the driver from `05b33c8`.
Each row below uses medians of three independent runs except the last two
columns, which use the highest observed values over those runs.

| Cold 4 KiB QD32 | Admission | IOPS | fio P99 ms | fio max ms | Read callback max ms |
|---|---|---:|---:|---:|---:|
| T1 | Default | 420 | 320.86 | 1203.55 | 1145.2 |
| T1 | FIFO | 392 | 91.75 | 109.42 | 20.3 |
| T1 | Parallel | 820 | 54.79 | 70.79 | 25.5 |
| T1 | FIFO + parallel | 718 | 54.26 | 79.29 | 23.9 |
| HDD | Default | 424 | 287.31 | 1004.92 | 924.7 |
| HDD | FIFO | 411 | 87.56 | 104.60 | 17.4 |
| HDD | Parallel | 872 | 45.35 | 60.30 | 19.9 |
| HDD | FIFO + parallel | 750 | 53.22 | 65.15 | 19.1 |

Of 27,510 measured callbacks, one exceeded one second. The slowest
default T1 read in round one spent 1,143.06 ms waiting and 2.17 ms
holding the guard. In the HDD control, fio exceeded a second while the
maximum read callback remained below it. [Parallel reads](shorafs-parallel-reads.md)
had the best median throughput on both stacks. Adding FIFO reduced it.

On T1, deferred CLOSE and a 4 MiB window raised median sequential writes
from 42.61 to 44.44 MiB/s. The slowest write callback rose from 53.8
to 235.9 ms. Recent-write admission served 128 of 128 first reads
from the tier, compared with zero in the control. It raised the median
post-write sync time from 356.59 to 394.10 ms. These options remain
independent and opt-in.

To reproduce the checked tables from the repository root, run

```sh
archive=benchmarks/results/s6-candidate.jsonl.gz
python3 -B benchmarks/hc620/s6candidate_report.py "$archive" | cmp - benchmarks/results/s6-candidate.csv
python3 -B benchmarks/hc620/s6candidate_report.py "$archive" --summary | cmp - benchmarks/results/s6-candidate-summary.csv
```

## Matched trials

The [driver](../benchmarks/hc620/s6candidate.py) uses native v9 RAID10,
64 KiB stripe units, a Format 3 file volume, four FUSE workers and
`--request-stats --pipeline-writes`. Its 24 logical zones of 8 MiB
each leave eight zones beyond the 128 MiB seed, including the filesystem
reserve. It creates one empty image per round
and populates it once outside the read trials. Each timed mount receives a
fresh sparse clone. The driver records the image fingerprint, exact flag
list, kernel, fio version and executable SHA-256 digests. One round has
16 mounts. Three rounds have 48 mounts and 102 nonempty operation rows.
Mode order rotates each round. When both stacks run together, the runner
also alternates which stack runs first. Every mount completes a sync,
clean unmount, removal of all three T1 files if present, native health and
filesystem checks, then a read-only remount and a full-file digest check.
The archived 48 mounts and both 96-mount transport runs used the original
member order. Current runs use reversed members for check, inspect and
readback and record `cold_order` as `[3,2,1,0]`. Legacy captures without
this field remain replayable in a separate report.

| Suite | Workload | Variants per round |
|---|---|---|
| write | 32 MiB sequential write, 1 MiB QD16 | default, deferred band close, deferred plus a 4 MiB append window |
| cold | 1,024 random 4 KiB reads across 128 MiB at QD32 | default, fair, parallel, fair plus parallel |
| recent | T1 only, fixed sparse 4 KiB overwrites followed by two read passes | default, admission of recent writes |

Both fio jobs use direct libaio, one job and seed 47011. The sequential
payload consists of `0x5a` bytes. fio issues the final fsync. The 4 MiB
append control must show eight batches covering the whole payload.
Unwindowed 1 MiB appends take the direct path. Deferred close being enabled
does not establish how many closes were avoided.

The strict report rejects split groups. The [maintenance
worker](../include/tau/shora/fs/maintenance.hpp) can drain a partially
filled window during an idle turn. To inspect such runs, add
`--report-split-windows` to the **offline** report. Each of the 32
one-MiB writes still has to enter the window, all 32 MiB must drain
and all overwrite counters must be zero. Only 8 through 32 batches
are possible. The extra `split_window` column marks counts above
eight. Summaries include the minimum and maximum batch counts and
the number of affected trials. These are mount-level observations
repeated on the write and sync rows. Count just the write rows.
Retain both members of every pair. A comparison that includes a split
describes matched options with different actual grouping.

**Cold** means the file has not been read in this mount. The deterministic
seed contains each page number plus one, repeated as a little-endian
64-bit value. The file spans twice the default 64 MiB RAID cache. RAM
file caching is limited to 256 KiB and T1 has 256 direct-mapped 4 KiB
payload slots. The same finite random prefix is issued without ramp or
time limit. Fixed work prevents faster variants from advancing farther
in the offset stream. Later requests can still hit a previously loaded
stripe. The file members themselves are memory-backed. The final
fdatasync runs outside fio.

**Recent writes** use the same seed file but a separate clone. One-page
file RAM capacity, 128 distinct pages spread across the file and distinct
slot indices isolate recent-write admission. Each new page repeats the
negative of its original value. The runner flushes all writes before
reading the same permutation twice. It verifies every byte immediately
and samples tier counters before writes, after fdatasync and after each
pass. The expected first pass is 0/128 eligible hits in the default mode
and 128/128 with `--tier-recent-writes`. The second pass is 128/128 in
both modes. A final fdatasync follows. These synchronous Python probes
measure individual pread calls at depth one. Rates use the sum of their
call durations, excluding comparison and snapshot time. P99 is nearest
rank. This deliberately collision-free pattern does not estimate a
real workload's hit rate.

## Run and verify

Use the designated disposable root guest with FUSE, fio, a private
`/tmp` tmpfs and matching `shora` and `shorafs` binaries. Copy
`s6candidate.py`, `s6dispatch.py`, `s6guest.py`, `s6archive.py` and
`s6matrix.py` together. Keep sufficient RAM and tmpfs space for two
simultaneous RAID10 images and the daemons. Pass the binary directory
and optional stack, round, suite and transport selectors.

```sh
set -e
python3 -B s6candidate.py "$bin" > candidate.log
sed -n 's/^S6C //p' candidate.log > candidate.jsonl
```

Export only records from successful invocations. In `benchmarks/hc620`,
run the [offline validator](../benchmarks/hc620/s6candidate_report.py).

```sh
python3 -B s6candidate_report.py candidate.jsonl > candidate.csv
python3 -B s6candidate_report.py candidate.jsonl --summary > candidate-summary.csv
python3 -B -m unittest test_s6candidate
```

For a diagnostic subset, pass matching `--stack shorafs-t1`, `--rep 1`
or `--suite cold` options to both programs. Keep mode order intact within
each stack, suite and round. Run both stacks together for a comparison.
Their initial image fingerprints must match in each round. Summary output
requires all three rounds.
The validator rejects missed callbacks, interrupted or failed requests,
unexpected cache activity, image mismatches, incomplete timings, mixed
builds and changed parameters. It emits nothing until the complete
selection passes. The report's fio P99 values are total request latencies.

## Optional paired transport run

Use the [FUSE over io_uring prerequisites](shorafs-fuse-uring.md) and
the same disposable guest. The driver never changes kernel settings.
Run both transports in one invocation. In the guest run

```sh
set -e
python3 -B s6candidate.py "$bin" --suite cold --compare-transport 4 > paired.log
sed -n 's/^S6C //p' paired.log > paired.jsonl
```

After a successful run, export the JSONL and validate it offline.

```sh
python3 -B s6candidate_report.py paired.jsonl --suite cold --compare-transport 4 > paired.csv
python3 -B s6candidate_report.py paired.jsonl --suite cold --compare-transport 4 --summary > paired-summary.csv
```

The cold selection measures 48 mounts across three rounds, two stacks,
four modes and two transports. Each pair uses adjacent mounts with separate
fresh clones of the same source, identical fio settings and a cache-free
classic read-only digest after each run. The classic mount leads when the
zero-based round, mode ordinal in the original suite and stack ordinal
(HDD first) sum to an even number. The order flips on the next round.
The same option supports `write`, `recent` or all suites together.
Without it, both programs use the original unpaired schema.

`transport=classic` means the default mount without a ring request.
Its reported depth is zero and the ring counters are blank because
the daemon omits them. For `transport=uring`, `fuse_uring_depth` is
the requested depth (1–32). The validated budget is at most 512 entries
across the configured guest CPUs. The four classic workers may receive
requests alongside ring threads, so the FIFO peak check allows the ring
entry budget in addition to those workers.

Use `uring` over `count` for observed coverage per operation. Both are
summed over repetitions in the summary. Every active data operation
(read or write) must have a positive ring count in every ring trial.
A sync alone cannot qualify a run. Mixed traffic remains visible,
including a possible zero for sync. Only equal counts show full coverage
for that operation. `worst_uring` is 1 if the callback selected by
`total_max_ns` came through the ring, or 0 if it used the classic path.
The summary takes this marker and the durations from the same worst
callback and round. These fields concern FUSE transport only.

## Timing interpretation

Callback timing fields are nanoseconds. The worst callback has
`worst_wait_ns + worst_hold_ns + worst_hint_ns == total_max_ns`.
Wait includes queue, lock and enrollment time. For an unlocked read hint,
both guard acquisitions contribute to wait and hold. The hint covers
the intervening unlocked work. Only parallel reads can emit hint fields.
Summary output sums callback counts, takes medians of per-run metrics and
preserves all paired fields from the single slowest callback per group,
including its round. Separate wait, hold and hint maxima may come from
different requests. fio and FUSE clocks bracket different work.

[Two complete paired runs](s6-candidate-rings.md) report actual ring coverage, application tails and split append windows.

The [reverse-order check](../benchmarks/results/s6-candidate-reverse.jsonl.gz)
repeats the T1 recent-write suite separately with classic and ring
transport, both with and without clean retention of recent writes.
All four cold remounts passed in order 3, 2, 1, 0. This single round
checks recovery only. Verify from the repository root with

```sh
python3 benchmarks/hc620/s6candidate_report.py benchmarks/results/s6-candidate-reverse.jsonl.gz --rep 1 --suite recent --compare-transport 4
```
