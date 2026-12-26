# Small-zone writeback under uniform pressure

The baseline uses 7ceb55d. The candidate changes only the writeback
victim threshold and its scheduling lead in src/fs/gc.cpp. The
[verified summary](summary.csv) uses the original maintenance benchmark.
Both builds use C++20, GCC with -O2 and the same sparse v9 RAID10 members.

## Why sync did several collections

With forty 64 MiB logical zones, a 2,432 MiB live file leaves 128 MiB
free. One 64 MiB zone funds evacuation. After about 64 MiB of uniform
overwrites the average dead space across the original 38 zones is
only 1.7 MiB. Requiring a whole 8 MiB pipeline window of dead bytes
can exclude every sealed source from early writeback. A synchronous
drain may then need several complete moves to publish its remaining
dirty pages.

The change applies only during a writeback turn already eligible for
staged collection. That requires Format 3, a write pipeline, at least
twenty zones, at least 16 MiB of scratch capacity, a non-streaming
writeback phase and logical zones larger than 32 MiB. The existing age,
dirty watermark, worker handoff, foreground pressure and ordinary
free-space gates still apply. A queued page must have reached its age
or pressure trigger. The existing owner still offers a handoff every
64 KiB of staged updates while busy. The change leaves the adaptive
4–8 MiB dirty watermark and the mandatory foreground drain margin
alone. Reads, syncs, direct writes and idle collection keep their
original code. Any of them may still wait behind a worker holding
the shared filesystem guard.

* When the best sealed source would return less than 8 MiB, require
  at least 1/64 of a zone in dead space. Cap the extra scheduling lead
  for that case at the same amount, above the actual dirty queue.
  A 64 MiB logical zone therefore needs at least 1 MiB back and gets
  up to 1 MiB of extra lead. The existing reservation still charges
  every live byte of the source. The normal candidate order and
  distinct destination funding checks remain in force. A move already
  under way can resume without opening another full writeback window.
* Gains of 8 MiB or more use the previous rules. At and above 512 MiB
  per logical zone, 1/64 of a zone is already at least 8 MiB, so the
  original decision is preserved. The patch changes no geometry,
  capacity, scratch limit, on-disk format, write verification, reset
  audit, barrier or recovery ordering.

## Paired runs

All traces use the actual maintenance worker with four FIFO writers,
4 KiB updates and a sync after every 4,096 calls. Each run drops both
scratch devices and volatile state and compares the complete file.
Times cover simulated storage operations, CPU and OS scheduling.
No physical disk, Optane, HBA or FUSE latency was modelled. The
live file is 95% of the logical capacity in both geometries.

Ordinary trials pinned one benchmark to logical CPU 11. The shared
pair ran both benchmarks at once on that same CPU to expose contention.
Other builds and tests used other CPUs on the host. Each row is one
run. The request P99 is the worst per-batch P99. Sync is the maximum
time inside the sync call. Blocking counts are the number of full
collections charged to each actor. Sliced relocations contribute to
moved bytes and to foreground waiting even when blocking counts fall.

| Build and trace | MiB/s | Request P99 ms | Max request ms | Max sync ms | Worker blocking | Writer blocking | Sync blocking | Moved MiB |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| baseline uniform | 10.6 | 3.7 | 485.7 | 1,854.6 | 11 | 0 | 13 | 1,473.4 |
| candidate uniform | 9.9 | 30.1 | 147.8 | 579.9 | 0 | 0 | 2 | 1,538.5 |
| baseline extended | 6.6 | 15.0 | 778.9 | 2,912.3 | 29 | 0 | 31 | 3,648.7 |
| candidate extended | 7.1 | 46.4 | 194.4 | 650.3 | 0 | 0 | 3 | 3,906.7 |
| baseline cache | 10.3 | 3.0 | 526.7 | 2,014.0 | 11 | 0 | 13 | 1,473.4 |
| candidate cache | 8.6 | 48.6 | 155.4 | 841.7 | 0 | 0 | 2 | 1,538.4 |
| baseline hot | 41.0 | 16.3 | 99.0 | 166.1 | 0 | 0 | 0 | 106.4 |
| candidate hot | 38.8 | 14.9 | 122.9 | 187.7 | 0 | 0 | 0 | 106.3 |
| baseline large | 12.5 | 49.0 | 437.2 | 942.5 | 0 | 0 | 0 | 996.1 |
| candidate large | 14.1 | 65.2 | 350.6 | 909.9 | 0 | 0 | 0 | 996.1 |
| baseline shared | 6.3 | 7.1 | 900.0 | 2,987.2 | 11 | 0 | 13 | 1,473.4 |
| candidate shared | 6.4 | 60.4 | 238.3 | 881.1 | 0 | 0 | 2 | 1,538.6 |

In the eight-batch uniform run the slowest sync was in batch five for
both builds. The baseline spent 1,745.1 of 1,854.6 ms in four blocking
collections. The candidate spent 457.7 of 579.9 ms in one. Neither
sync included a native checkpoint. Over the entire trace the worker
ran 351 collection slices with the candidate and none with the
baseline. Those turns make shorter foreground waits more frequent.
The worst batch request P99 rose from 3.7 to 30.1 ms.

In the extended trace the candidate still charged three blocking
collections to sync and moved about 7% more bytes. The hot workload
needed no blocking collection on either build. Both made three resets
and 223 worker drains. The full-geometry decision is unchanged by
construction. Wall times varied across runs with host contention.
Both large traces made two resets, relocated 1,044,508,672 bytes
and issued 1,113 worker drains. Neither recorded blocking collection.

In the shared pair the worst sync fell from 2,987.2 to 881.1 ms.
The worst batch request P99 rose from 7.1 to 60.4 ms. Across the six
baseline traces 22 syncs took at least one second including guard wait.
No candidate sync did. This sample establishes neither a latency bound
nor a general throughput gain. Smaller foreground peaks came with
extra relocation, more frequent mid-length waits and, in some trials,
lower throughput. In particular, the edit-cache run fell from 10.3 to
8.6 MiB/s.

## Replay

Build the benchmark in each source tree with the normal write-back
policy. Use the two executables with the same options.

```sh
xmake f -m release --benchmarks=y
xmake build shora_fs_maintenance
```

Every run uses `--writers 4 --fair`. Redirect stdout to a CSV and
stderr to the matching log. The shared pair uses the uniform options.
For the other rows, run the two builds in sequence.

| Trace | Additional options |
|---|---|
| uniform | `--smoke --batches 8` |
| extended | `--smoke --batches 16` |
| cache | `--smoke --batches 8 --stage-tree-cache` |
| hot | `--smoke --batches 8 --hot` |
| large | `--batches 34` |

The large trace uses a 19 GiB file and 512 MiB logical zones.
The smoke traces use 64 MiB logical zones. The hot trace confines
updates to the first two zones. All others cover the entire file.

Validate the archived traces and regenerate the summary from the
project root.

```sh
python3 benchmarks/shorafs_maintenance.py --csv docs/evidence/s6-gc-small/traces/*.csv
```

## Retest with the accumulated drain estimator

The [eight further runs](../../../benchmarks/results/s6-small-gc.csv)
use the Clang 18 release build at `7338855`, including cost samples from
small successful publications. The new build adds only the GC change
above to this code. Both use four FIFO writers, sixteen 16 MiB batches
over the full 2,432 MiB file and the same three host CPUs. Each of the
524,288 writes was 4 KiB. All eight cold comparisons passed. All 128
syncs started with a nonzero drain cost estimate. Neither variant had a
one-second write or sync in these runs.

[Pairs](../../../benchmarks/results/s6-small-gc-pairs.csv) give the
median of two rates, the worst batch P99, the largest elapsed write and
sync in milliseconds and total blocking collections during sync.
The order was old, new, new, old with edit caching off, reversed with
it on. Each setting had 32 syncs over its two runs.

| Packed edit cache | GC | MiB/s | Worst P99 | Max write | Max sync | Blocking collections at sync |
|---|---|---:|---:|---:|---:|---:|
| off | old | 22.49 | 2.18 | 206.42 | 461.11 | 46 |
| off | new | 22.86 | 31.21 | 58.49 | 184.98 | 5 |
| on | old | 22.59 | 2.20 | 203.41 | 418.96 | 46 |
| on | new | 21.01 | 30.17 | 116.10 | 303.68 | 8 |

The change moved work out of sync and made 30 ms waits more common.
The worst batch P99 increased with both settings. Keep the threshold
scoped to smaller logical zones. The 512 MiB and larger logical zones
in the four-drive S6 campaign retain their previous decisions.

To regenerate from the [raw traces](../../../benchmarks/results/s6-small-gc.zip)
run in `benchmarks/results`.

```sh
python3 ../shorafs_maintenance.py --batches 16 --csv s6-small-gc.zip | cmp - s6-small-gc.csv
python3 ../shorafs_pairs.py small-gc s6-small-gc.zip | cmp - s6-small-gc-pairs.csv
```
