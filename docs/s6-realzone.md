# S6 · RAID10 at 95% occupancy with 256 MiB physical zones

[中文说明](s6-realzone.zh-CN.md) · [1 GiB hot set](../benchmarks/results/s6-realzone-hot.csv) · [19 GiB uniform](../benchmarks/results/s6-realzone-uniform.csv)

**Both traces exposed multi-second syncs.** The 1 GiB trace spent 6.49 s
in sync in batch 33, though that batch's write P99 was only 15.3 µs.
The wider trace reached 2.11 s. Each trace wrote 544 MiB and passed
full 19 GiB readback after cache loss.

These are single runs on a shared host with sparse v9 memory devices.
The model uses the target zone size. No physical drive, Optane
latency, FUSE scheduling or power interruption is modeled.

## Last four batches

Times are wall time in ms except nearest-rank write P99 in µs. Write max
covers one file API call. Steps sum explicit writeback calls. The batch
includes writes, steps and sync. GC and checkpoint work can occur within
these calls. Do not sum nested timings.

| Set GiB | Batch | Total | Write P99 µs | Write max | Steps | Sync | GC slices | Resets | Moved MiB | Slot loads |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 31 | 1585 | 9.5 | 197.959 | 233 | 234 | 6 | 0 | 16.95 | 1,049,464 |
| 1 | 32 | 3636 | 10.7 | 226.767 | 245 | 157 | 16 | 0 | 43.21 | 2,708,274 |
| 1 | 33 | 13540 | 15.3 | 201.123 | 4022 | 6486 | 67 | 0 | 169.45 | 11,367,909 |
| 1 | 34 | 7285 | 32.6 | 212.376 | 606 | 161 | 34 | 1 | 78.95 | 6,028,035 |
| 19 | 31 | 651 | 7.9 | 0.021 | 281 | 360 | 0 | 0 | 0.00 | 97,533 |
| 19 | 32 | 636 | 8.2 | 0.038 | 274 | 353 | 0 | 0 | 0.00 | 98,597 |
| 19 | 33 | 2399 | 9.5 | 0.126 | 275 | 2115 | 0 | 1 | 497.93 | 627,446 |
| 19 | 34 | 2371 | 9.9 | 0.109 | 256 | 2105 | 0 | 1 | 497.63 | 642,446 |

The wider trace ran two blocking collections during sync. Each moved
about 498 MiB to gain about 14 MiB. The final barriers took 0.56 ms
and 2.12 ms. The async reset service took less than 10 µs each time.
The `gc_audit_us` portion of `reset_us` measures the full reference
check before release. This check took 317 and 334 ms.

The hot trace reclaimed one zone in 123 slices. In batch 33, 67
slices loaded 11.37 million tree slots. Of 12.95 s in `move_us`,
12.34 s went to walking the mappings, collecting references and
sorting the plan (`gc_plan_us`), 0.15 s to reading and 0.41 s to
publishing. No reset occurred in that batch. The [collector](../src/fs/gc.cpp)
repeated the full planning walk for each slice. Measuring that walk
separately identifies where to start optimizing while retaining the
independent reference check before a zone reset.

Count net space over the whole trace. In these runs closed zones were
full. Reset capacity minus bytes relocated matches initial written bytes
plus drained bytes minus final written bytes. The hot run gained 203.46 MiB,
the wider run 28.43 MiB. The hot run's `reclaimed` counter of 511.20 MiB
also includes space invalidated by earlier relocation slices.

## Rechecking the current mapping between slices

The [collector](rfcs/0036-shorafs-gc-slices.md#resuming-a-sealed-format-3-source)
now retains logical positions between turns. Each match is checked
against the current tree. The [hot trace](../benchmarks/results/s6-realzone-resume-hot.csv)
reused 121 of 123 plans and discarded 1,049 stale keys. In batch 33,
planning fell from 12,340 to 281 ms and slot loads from 11,367,909
to 130,007. The final reference audit remains mandatory.

| Working set and version | MiB/s | Max write ms | Max step ms | Max sync ms | Max batch ms | Moved MiB |
|---|---:|---:|---:|---:|---:|---:|
| Hot, original | 15.26 | 226.77 | 395.41 | 6,486.41 | 13,540.13 | 308.54 |
| Hot, resume | 23.05 | 608.42 | 461.84 | 1,003.27 | 2,760.12 | 309.00 |
| Uniform, original | 27.93 | 0.18 | 95.34 | 2,114.75 | 2,399.38 | 995.57 |
| Uniform, resume | 15.29 | 12.18 | 228.63 | 3,190.85 | 3,628.29 | 995.57 |

The longest hot write increased. One hot sync still crossed one second.
The [uniform run](../benchmarks/results/s6-realzone-resume-uniform.csv)
never used a hint. It still performed two blocking collections, gaining
28.43 MiB in total. Other regressions were running on the host.
The wall times are single observations. Both
[recovery checks](../benchmarks/results/s6-realzone-resume.txt) passed.
Check the archived bytes, batch accounting and recovery records with
`python3 benchmarks/shorafs_realzone.py benchmarks/results/s6-realzone*.txt`.

## Reproduction

The [tool](../benchmarks/shorafs-realzone.cpp) used Clang 18, C++20
release mode and the engine at `00c15c1` with GC timing counters. The [run log](../benchmarks/results/s6-realzone.txt)
includes source digests, peak RSS and verification results. The following
commands build the same test with the local release toolchain.

```sh
mkdir -p local/realzone
export XMAKE_CONFIGDIR="$PWD/local/realzone/config"
xmake f -P "$PWD" -o "$PWD/local/realzone/out" -m release --tests=n --benchmarks=y --ccache=n
xmake -P "$PWD" -j2 shora_fs_realzone
bin=local/realzone/out/linux/x86_64/release/shora_fs_realzone
"$bin" --hot >local/realzone/hot.csv
"$bin" >local/realzone/uniform.csv
```

Each run uses four sparse simulated members with 44 sequential 256 MiB
zones each, 4 KiB sectors, a 64 KiB stripe unit and four spare bands.
Format 3 has 131,072 metadata pages. File and partial-stripe stages get
512 MiB each. Split hints get 64 MiB. The clean file cache is disabled.

A sequential zero fill occupies 38 of 40 logical 512 MiB zones. Each
run resets MT19937 to seed 47011 and takes its output modulo the page
count of the chosen working set. Each batch submits 4,096 marked 4 KiB
overwrites, tries one writeback step every 16 calls if at least 8 MiB is
dirty and ends with sync. Occupancy is checked after every batch.

Check exit status and stderr as well as the 34 CSV rows. The final sync
is followed immediately by a snapshot dropping all volatile member writes.
A read-only assembly of that snapshot uses no external stage, file cache,
clean stripe cache or split hints. The verifier compares every byte with
the last serial written at each position, including zero-filled gaps.

### Longer runs

Use `--batches N` with 34 to 256 batches to continue the same sequence
of writes past the first resets. Each additional batch issues 4,096
updates of 4 KiB (16 MiB) and ends with a sync. The cold readback
always verifies all 19 GiB against the final per-page update numbers.
For a 1.5 GiB trace, run both modes with `--batches 96`. Supply the
same option to `benchmarks/shorafs_realzone.py` when checking its paired
manifest. Without this option the checker continues to require 34
batches, including the original checks on space and recovery.

The [96-batch baseline](../benchmarks/results/s6-longgc-before.txt)
uses `aff7c81`. With the 1 GiB hot set, five resets moved 1,352 MiB and
the maximum sync lasted 1.05 s. Uniform overwrites required 43 blocking
collections and moved 21,014 MiB to regain 1,002 MiB. Peak sync reached
8.43 s. Every batch preserved 19 GiB live and both 393,216-update traces
passed cache-free readback. The two workloads ran in sequence on a
shared host. The time measurements include scheduling delays.

The [repeat with bounded hint probes](../benchmarks/results/s6-longgc-bound.txt)
at `1b4136b` matched the baseline on all 45 non-timing, non-memory
fields in every batch. On this trace the 256-mapping limit already
bound the hot turns. Uniform overwrites never resumed a sliced plan.
The new byte limit helps when larger extents fill a slice earlier.
Peak sync was 1.16 s on the hot trace and 4.69 s on uniform overwrites.
Both still have multi-second batches. Verify the paired runs with
`python3 benchmarks/shorafs_realzone.py --batches 96 benchmarks/results/s6-longgc-*.txt`.

The [warm-page lookup repeat](../benchmarks/results/s6-longgc-lookup.txt)
at `7cf7308` also matched all 45 fields in both traces and passed both
19 GiB cold reads. The [slot microbenchmark](shorafs-tree.md) isolates
CPU work. End-to-end rates on the shared host moved in opposite directions.
The counts below use the single sync at the end of each 16 MiB batch.

| Workload | Revision | MiB/s | Longest sync (s) | Syncs ≥1 s / 96 | Batches ≥1 s / 96 | Blocking collections |
|---|---|---:|---:|---:|---:|---:|
| Hot | `1b4136b` | 23.72 | 1.160 | 2 | 13 | 4 |
| Hot | `7cf7308` | 30.49 | 0.913 | 0 | 9 | 4 |
| Uniform | `1b4136b` | 9.16 | 4.685 | 28 | 52 | 43 |
| Uniform | `7cf7308` | 8.84 | 4.188 | 27 | 51 | 43 |

The hot trace still took up to 1.68 s per batch. Moving records and
auditing ownership during uniform collection still blocked progress.
Repeated runs are needed to estimate the timing effect under contention.

The [writeback scheduling change](shorafs-writeback-gc.md) lets a worker
move a funded part of a dense source before an ordinary drain runs out
of space. A turn can now include GC in place of a dirty-page write.
Measure the cost of those turns along with sync and foreground calls.

### Alternating the writeback policy

The same 19 GiB file at 95% live occupancy ran in
[A1](../benchmarks/results/s6-longgc-paireda1.txt),
[B1](../benchmarks/results/s6-longgc-pairedb1.txt),
[B2](../benchmarks/results/s6-longgc-pairedb2.txt),
[A2](../benchmarks/results/s6-longgc-paireda2.txt) order, uniform then
hot in each pair. A uses `e28fb3d`. B uses `72641b8`. Each of the eight
runs verified all 19 GiB from the surviving HDD images after dropping
both caches. The 45 non-timing, non-memory fields matched between
repetitions of each policy and workload in all 96 batches. The host was
shared. The figures below give two observations per policy.

| Trace | Policy | MiB/s | Highest batch write P99 (µs) | Max write (ms) | Max worker turn (ms) | Max sync (ms) | Blocking GC |
|---|---|---:|---:|---:|---:|---:|---:|
| Uniform | A1 | 7.03 | 47.8 | 5.5 | 3,765 | 6,262 | 43 |
| Uniform | B1 | 10.23 | 88.2 | 131.8 | 931 | 490 | 0 |
| Uniform | B2 | 10.27 | 134.3 | 131.6 | 959 | 511 | 0 |
| Uniform | A2 | 10.02 | 52.7 | 7.6 | 3,455 | 5,562 | 43 |
| Hot | A1 | 30.13 | 76.1 | 382.6 | 630 | 914 | 4 |
| Hot | B1 | 32.35 | 30.4 | 269.4 | 316 | 338 | 0 |
| Hot | B2 | 33.33 | 30.5 | 221.1 | 318 | 288 | 0 |
| Hot | A2 | 27.61 | 95.3 | 423.6 | 684 | 1,043 | 4 |

In the two uniform B runs, earlier work removed all 27 syncs at or
above one second per run. The policy moved 22,014 MiB per run, up
from 21,014 MiB. Simulated member data and metadata writes per logical
byte increased from 41.83 to 43.18 including replication, excluding
prefill and cache writes. The highest write P99 increased too. Both B
runs still had 45 whole batches over one second. Hot B moved 1,443 MiB
versus 1,352 MiB and took up to 3.29 seconds per batch.

Here one thread supplies a fixed opportunity for maintenance after
every 16 writes under pressure. The [real worker](shorafs-maintenance.md)
has to win the guard, which can change where latency appears.
