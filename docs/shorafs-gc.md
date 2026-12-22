# S4 batch GC and 95% occupancy retest

2026-12-22 · Software validation on Linux 6.18.40.1-microsoft-standard-WSL2.
[Implementation](rfcs/0028-shorafs-batch-gc.md) · [Original results](shorafs-steady.md)
· [Before](../benchmarks/results/s4-gc-before.csv)
· [After](../benchmarks/results/s4-gc-after.csv)
· [tmpfs controls](../benchmarks/results/s4-gc-ram.csv)

The [follow-up](shorafs-reset.md) measures asynchronous physical reset
and per-request commit phases on two volume sizes.

## Findings

Each run maintained 95% live occupancy and recovered the complete contents.
Concentrated overwrites benefited most. Across 576 MiB of measured writes
in that workload the revised collector copied 326.44 MiB, down from
590.38 MiB. For uniform overwrites it still copied 6,718 MiB. Three paired
seeds give a limited picture of host-dependent tail behavior.

The first matrix overlapped other software tests. We then repeated all
pairs after those tests stopped, using the same binaries, workload and
scratch directory. Both matrices are retained. The WSL2 virtual disk and
host remained shared. The original S4 report used a different period of
heavy contention. Its 12.98 s maximum is not a matched baseline.

After the suite finished, hot and uniform median write rates improved by
38% and 21%. Overall write p99 fell by 20% and 5% respectively. In contrast,
uniform write p99 rose by 12% in the overlapping matrix. The throughput
improvement held in both matrices. The uniform tail improvement did not.
GC-only p99 rose in both workloads in the repeat. Uniform writes still
occasionally stalled for over a second.

### Which changes actually ran

In both matrices every measured batch contained one victim. No
proactive reset occurred during the measured continuous traces.
At 95% with just two zones of total slack, the live records in two random
victims rarely fit together. The paired comparison therefore measures
the complete policy with shared mapping/release commits and adaptive tail
use. It cannot isolate the contribution of each change. Separate tests
below demonstrate that multiple sources and idle scheduling actually work.

An earlier scheduling trial took the request lock every 25 ms even during
active use. Hot read p99 reached 67.8 ms in a window of seed 51001. The
final worker waits for an idle interval. In the first final matrix the
largest measured wait to enter a write was 0.195 ms. This does not bound
the wait for a request arriving during an idle pass on real media.

## Test conditions

We ran the [same trace](shorafs-steady.md#workload) on the retained
`597f27f` binary and on the revised build. Both ran against four fresh
regular-file zoned emulators on ext4 in /tmp with RAID10, 40 logical 2 MiB
zones and 76 MiB of live data including the read set. Native stripe caching
was disabled. The file cache used automatic admission with a 2 MiB budget.
The tests ran on a shared WSL2 host also running regression jobs. They do
not characterize real SMR drives or the FUSE transport.

Each seed (51001–51003) overwrites 256 MiB using 64 KiB requests in a
4 MiB region or across the 74 MiB writable file. One verified 4 KiB
read from a separate 2 MiB file follows each write. Sync every 64 writes.
Clear caches, restart and compare all files with a byte oracle after every
run. The previous and revised binaries alternate order across seed pairs.
We repeated the first two hot pairs after changing worker scheduling and
used the final implementation for every row in the comparison.

Keep all four 64 MiB windows in each CSV. Exclude window 1 from summaries.
Report median and range of three per-seed rates, each 192 MiB divided by
wall time including verification, reads, GC and explicit sync. Report
the median of nine nearest-rank window p99 values and the largest observed
write across those windows. Write and read calls include waiting for the
maintenance owner. An ordinary write can wait behind GC. The GC column
counts writes that collected directly. Explicit sync is timed separately.

## Paired results with other tests running

| Region | Build | MiB/s median [range] | Write p99 ms | Max write ms | Ordinary / GC p99 ms | Read p99 ms | WA |
|---|---|---|---:|---:|---:|---:|---:|
| Hot | Before | 14.11 [10.80, 16.79] | 55.85 | 246.14 | 0.168 / 127.97 | 0.566 | 2.025 |
| Hot | After | 21.18 [15.84, 24.90] | 44.60 | 448.72 | 0.241 / 203.75 | 0.588 | 1.567 |
| Uniform | Before | 2.56 [2.43, 2.67] | 86.35 | 229.21 | 0.463 / 113.43 | 0.634 | 13.014 |
| Uniform | After | 2.99 [2.18, 3.19] | 96.91 | 263.34 | 0.549 / 112.09 | 0.675 | 12.663 |

Uniform rates by seed were 2.56, 2.43 and 2.67 MiB/s before, then
2.18, 2.99 and 3.19 MiB/s after. The first pair regressed. Hot write p99
improved while the maximum write and GC-only p99 grew. Each hot window
had about 50 foreground collections, so its GC-only p99 usually samples
the slowest GC call. The first two hot pairs were rerun after concurrent
regressions finished. The first uniform pair and third hot pair saw
more competing work.

| Region | Build | Resets | GC writes | Move | GC flush | Reset | Max explicit sync ms |
|---|---|---:|---:|---:|---:|---:|---:|
| Hot | Before | 583 | 6.33% | 2.29% | 37.91% | 47.71% | 214.96 |
| Hot | After | 451 | 4.89% | 1.94% | 41.84% | 38.30% | 206.94 |
| Uniform | Before | 3,748 | 40.67% | 4.24% | 41.18% | 52.14% | 25.65 |
| Uniform | After | 3,647 | 39.57% | 6.29% | 48.86% | 42.15% | 102.53 |

Phase percentages use total measured wall time. Hot and uniform writes
borrowed 451.44 and 576 MiB of append space cumulatively across the
measured windows. At most 1 MiB could be borrowed from a 2 MiB zone at
a time. The heat classifier treated 0.19 and 497.56 MiB respectively
as overwrites of cooled data.

Logical amplification includes foreground and relocated payload, excluding
metadata and RAID replication. The old GC flush and reset each included
their own persistence work. The new flush column times the shared native
commit. The remaining reset time includes the reference check, draining,
logical release and physical reclaim. The new move timer includes planning.
Compare total GC costs across versions before interpreting individual phases.

## Paired repeat after the test suite finished

[Before](../benchmarks/results/s4-gc-quiet-before.csv) · [After](../benchmarks/results/s4-gc-quiet-after.csv)

| Region | Build | MiB/s median [range] | Write p99 ms | Max write ms | Ordinary / GC p99 ms | Read p99 ms | WA |
|---|---|---|---:|---:|---:|---:|---:|
| Hot | Before | 16.57 [13.56, 16.82] | 55.29 | 236.08 | 0.178 / 80.69 | 0.568 | 2.025 |
| Hot | After | 22.87 [21.17, 24.46] | 44.03 | 244.17 | 0.187 / 152.89 | 0.577 | 1.567 |
| Uniform | Before | 2.28 [2.28, 2.50] | 148.62 | 1,898.58 | 0.327 / 184.62 | 0.638 | 13.014 |
| Uniform | After | 2.76 [2.74, 2.97] | 141.21 | 1,159.24 | 0.345 / 206.39 | 0.620 | 12.663 |

| Region | Build | Resets | GC writes | Move | GC flush | Reset | Max explicit sync ms |
|---|---|---:|---:|---:|---:|---:|---:|
| Hot | Before | 583 | 6.33% | 1.86% | 37.98% | 49.51% | 27.65 |
| Hot | After | 451 | 4.89% | 1.52% | 43.13% | 38.40% | 176.22 |
| Uniform | Before | 3,748 | 40.67% | 3.51% | 41.95% | 52.38% | 118.11 |
| Uniform | After | 3,647 | 39.57% | 4.28% | 50.17% | 43.39% | 139.11 |

In the revised build the worst write was in uniform seed 51003, window 3.
The maximum wait for the maintenance lock in that window was 31.85 µs.
Of 22.04 s elapsed, 10.32 s went to native commit and 10.26 s to the
remaining reset phase. These are whole-window totals. Locating the
specific slow call requires per-operation tracing inside those phases.
Including warm-up raises the old uniform maximum to 3.916 s and leaves
the new maximum unchanged.

The next experiment should separate the journal write, device flush,
replica completion and physical reset wait on the slowest operations.
Larger logical volumes at the same live fraction would also show when
grouped reclamation can amortize those costs.

## Cache controls

The [tmpfs matrix](../benchmarks/results/s4-gc-ram.csv) repeats all three
seeds with zero cache, automatic admission and a pre-pinned 2 MiB read set.
Order rotates by seed. Pin preparation precedes timing. These memory-backed
measurements include host scheduling and checksum costs.

| Region | Cache | MiB/s | Write p99 ms | Read p99 µs | Read hits | Logical WA |
|---|---|---:|---:|---:|---:|---:|
| Hot | Off | 28.08 | 5.078 | 7,296.34 | 0% | 1.567 |
| Hot | Auto | 135.09 | 4.214 | 2,392.96 | 91.03% | 1.567 |
| Hot | Pin | 218.97 | 3.683 | 16.64 | 100% | 1.567 |
| Uniform | Off | 12.43 | 11.571 | 4,722.21 | 0% | 12.663 |
| Uniform | Auto | 24.35 | 8.485 | 1,444.11 | 91.03% | 12.663 |
| Uniform | Pin | 23.81 | 9.413 | 30.48 | 100% | 12.663 |

## Correctness

The [simulation](../tests/fs/gc_test.cpp) tests two half-live victims
sharing a destination at 95% occupancy, a separate idle worker test, mixed
temperature changes, headroom after borrowing and restoration after deletion.
It checks bounds, duplicate targets and lease requirements before native
release. Four-layout steady tests verify payload and reassemble with one
missing member where redundancy permits.

The [mirror cuts](evidence/s4-gc-cuts.log) cross every persistence site
with four interruption modes and four volatile-cache policies. The new
cases cover grouped release and a half-borrowed reserve. All scenarios
include reuse, sync and checkpoint, followed by recovery without caches.
Both degraded assemblies and writable resumes reuse the same images.

| Build | Two victims | Borrowed space | Multiple packs | Images | Degraded assemblies | Writable resumes |
|---|---:|---:|---:|---:|---:|---:|
| Write-back | 576 | 512 | 608 | 1,696 | 3,392 | 184 |
| Per-request durability | 608 | 544 | 704 | 1,856 | 3,712 | 224 |

The [QEMU FUSE test](evidence/s4-gc-vm.log) creates two half-dead zones
with one unlink, waits for background reclamation without a manual request,
checks both resets and compares the surviving data. The four-layout
regression also exercises truncate, manual collection, forced process exit
and loss of the clean tier. Physical power loss remains untested.

## Reproduction

Build `shora_fs_steady` separately at `597f27f` and the current revision
using release mode and `--benchmarks=y --uring=y`. Set OLD and NEW to the
executable paths and provide unused CSV paths. Use the current runner.

```sh
python3 benchmarks/shorafs-steady.py disk /tmp/after.csv --run "$NEW" --scratch /tmp \
    --baseline "$OLD" --before /tmp/before.csv
python3 benchmarks/shorafs-steady.py ram /tmp/ram.csv --run "$NEW" --scratch /dev/shm
python3 benchmarks/shorafs-steady.py disk benchmarks/results/s4-gc-after.csv \
    --before benchmarks/results/s4-gc-before.csv
python3 benchmarks/shorafs-steady.py disk benchmarks/results/s4-gc-quiet-after.csv \
    --before benchmarks/results/s4-gc-quiet-before.csv
python3 benchmarks/test_shorafs_steady.py
```

For software faults run `shora_tests shoraFS` on the default and
`--per_request_durability=y` builds. The FUSE run uses
[tests/integration/shorafs.py](../tests/integration/shorafs.py).
