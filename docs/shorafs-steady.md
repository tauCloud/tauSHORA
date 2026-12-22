# shoraFS at 95% live occupancy

The [paired retest](shorafs-gc.md) covers subsequent GC changes. The
numbers below are the original baseline at commit `597f27f`.

2026-12-22 · S4 software experiment on WSL2, Linux
6.18.40.1-microsoft-standard-WSL2. The [filesystem](shorafs.md) runs
directly on four disposable zoned member files. The timed loop calls the
C++ API. FUSE behavior is covered [separately](evidence/s4-shorafs-vm.log).
These timings exclude the FUSE boundary and provide no HC620 hardware
qualification. The host also ran builds and regression tests during the
matrix. Scheduling, host caching and virtual-disk flush contention can all
affect these timings.

## Workload

- RAID10, four members, 4 KiB sectors, 44 zones of 1 MiB and 48 MiB of
  metadata space per member. A 64 KiB stripe unit, 40 logical zones of
  2 MiB and 1,024 index pages. Native stripe read caching is disabled.
  The array uses normal write-back. No external file cache is attached.
- Fill a 2 MiB read-only working set and a 74 MiB writable file. Live
  payload is 76 MiB of 80 MiB including the 2 MiB GC reserve. Each
  window checks occupancy, zero allocation refusals and positive reset
  progress. Consumed append capacity varies as garbage accumulates.
- For each of seeds 51001–51003, write four consecutive 64 MiB windows.
  Each window has 1,024 random aligned 64 KiB overwrites. The hot case
  targets the first 4 MiB of the writable file. Uniform covers all 74 MiB.
  After every write, read and verify one random 4 KiB page of the separate
  2 MiB file. Sync every 64 writes, including at each window boundary.
- Keep the first window in the CSV as warm-up. Each run therefore writes
  256 MiB (3.2 volume capacities) with 192 MiB in the summary. After
  the final sync, clear file caches, discard the instance, reassemble
  read-only, verify every live extent and compare both files byte-for-byte
  with an independent reference. Emit rows only after successful comparison.
  Reopen time includes the checker and excludes the final byte comparison.
  Process peak RSS includes the oracle and comparison buffers.
- Report median of three per-seed rates with their range. Rate divides
  192 MiB by elapsed time in windows 2–4 including reads, reference
  updates, GC and explicit sync. Write latency measures the write call
  alone, including foreground GC. A GC write completed at least one reset.
  Each p99 is the median of nine per-window nearest-rank p99 values.
  Maxima cover all nine measured windows. Hit ratios and amplification
  use summed counters over these windows.
- Logical write amplification is one plus relocated payload bytes divided
  by foreground write bytes. It excludes RAID replication, journal,
  metadata and any underlying device amplification.

## Regular files on ext4

The [24 disk windows](../benchmarks/results/s4-shorafs-disk.csv) use
a 2 MiB automatic RAM cache and regular files on the WSL2 ext4 volume.
The measurement includes filesystem and virtual disk overhead.

| Overwrite | MiB/s median [range] | Write p99 ms | Worst write ms | Ordinary / GC write p99 ms | GC writes | Logical WA |
|---|---|---:|---:|---:|---:|---:|
| Hot | 7.00 [2.92, 8.45] | 125.181 | 2,465.17 | 0.810 / 653.409 | 6.33% | 2.025 |
| Uniform | 1.08 [0.73, 1.85] | 304.011 | 12,981.40 | 0.760 / 742.849 | 40.67% | 13.014 |

| Overwrite | Resets | Moved MiB | Move time | GC flush time | Reset time | Max explicit sync ms |
|---|---:|---:|---:|---:|---:|---:|
| Hot | 583 | 590.375 | 1.76% | 35.95% | 53.19% | 362.43 |
| Uniform | 3,748 | 6,920.3125 | 3.47% | 43.51% | 51.13% | 888.13 |

Phase times are fractions of measured wall time across the nine windows.
Move covers the reference scan after victim selection, verified reads,
packing and publication. Flush is the collector's durability barrier.
Reset includes the final reachability check and the native zone-management
request. This instrumentation cannot separate device service from
scheduler delay within each phase.

All six runs maintained 95% live data without a refusal and recovered
both files. The median reopen was 143.44 ms for hot and 102.65 ms for
uniform. Across the two workloads peak process RSS stayed below 163 MiB.
Both had 91.03% RAM read hits. The median window read p99 was 1,328.91 µs
for hot and 826.81 µs for uniform.

Foreground stalls remain. In window 3 of uniform seed 51002 the write
p99 reached 2.407 s and the longest single write took 12.981 s. The
collector spent 58.85 s flushing and 67.41 s in the reset phase out of
129.12 s in that window. Even the faster third seed saw a write over 3 s.
A separate preliminary hot run also saw a 3.96 s write. It predates
phase instrumentation and is excluded from the matrix.

The concentration of dead pages matters. A uniform overwrite leaves many
live neighbors to evacuate. This multiplies both data copies and synchronous
barriers. Next measure grouped victim processing with a shared durability
barrier and a larger reserve, while preserving the zero-reference check
before each reset. Compare on an isolated larger volume with the same
fault matrix. No throughput or tail-latency acceptance threshold was set
for this software exercise.

## Cache controls on tmpfs

The [72 control windows](../benchmarks/results/s4-shorafs-ram.csv) use
the same member-file backend on /dev/shm. Cache order rotates by seed.
Off budgets no file-cache pages. Auto uses 2 MiB of RAM with second-touch
admission. Pin warms and pins the full read working set in that same budget
before timing. The results include memory copies, checksums and host
scheduling. They do not measure persistent media latency.

| Overwrite | Cache | MiB/s median [range] | Write p99 ms | Read p99 µs | Read hits | Logical WA |
|---|---|---:|---:|---:|---:|---:|
| Hot | Off | 30.07 [29.98, 37.93] | 6.074 | 6,150.69 | 0% | 2.025 |
| Hot | Auto | 114.05 [98.45, 115.46] | 5.333 | 2,308.64 | 91.03% | 2.025 |
| Hot | Pin | 155.20 [135.01, 184.86] | 5.448 | 13.12 | 100% | 2.025 |
| Uniform | Off | 18.61 [15.16, 19.42] | 8.879 | 3,432.11 | 0% | 13.014 |
| Uniform | Auto | 26.00 [25.38, 28.28] | 9.003 | 1,569.61 | 91.03% | 13.014 |
| Uniform | Pin | 27.80 [25.15, 31.53] | 9.294 | 20.94 | 100% | 13.014 |

An uncached 4 KiB read can fetch and verify a full 1 MiB extent. Pinning
removes these misses for this static working set. It does not reduce GC
copy traffic. A file being overwritten would lose its old pins when the
new version publishes. Extrapolating these hit rates to that case would
overstate the benefit.

## Repeat

From the repository root, use a new output path for each run. The scratch
directory determines the actual backing store. The runner sets TMPDIR for
each child. Use an ext4 directory for disk and tmpfs for ram to match
the original setup.

```sh
xmake f -m release --benchmarks=y --uring=y
xmake shora_fs_steady
meter="$PWD/build/linux/x86_64/release/shora_fs_steady"
python3 benchmarks/shorafs-steady.py disk /tmp/new-disk.csv --run "$meter" --scratch /tmp
python3 benchmarks/shorafs-steady.py ram /tmp/new-ram.csv --run "$meter" --scratch /dev/shm
```

To recheck the archived data without writing any member files, run

```sh
python3 benchmarks/shorafs-steady.py disk benchmarks/results/s4-shorafs-disk.csv
python3 benchmarks/shorafs-steady.py ram benchmarks/results/s4-shorafs-ram.csv
python3 benchmarks/test_shorafs_steady.py
```

The [verifier](../benchmarks/shorafs-steady.py) checks window coverage,
occupancy, append accounting, GC work, timing, rates, cache counters and
write amplification. The [tests](../benchmarks/test_shorafs_steady.py)
also compare automatic-mode work across backends and reject damaged records.
