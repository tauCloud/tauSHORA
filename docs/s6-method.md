# S6-A · Four-drive comparison method

[中文说明](s6-method.zh-CN.md) · [Hardware protocol](s6-hardware.md)

For isolated tests of newer mount options, use the
[RAID10 guest probes](s6-candidate.md). Keep their records separate
from the 32 GiB hardware runs.

The [matrix tool](../benchmarks/hc620/s6matrix.py) generates workloads,
checks fio JSON and compares repeated measurements. It never opens a
device. The numbers on this page describe the two historical dm-zoned
controls. Keep the [FUSE](s6-guest.md) and [native](s6-native.md)
smoke runs separate from the four-drive results.

The [mounted file workloads](s6-files.md) cover small files, directory
operations, synced updates, mixed streams and source trees. They use
separate run records and comparisons from the fio matrix.

## What constitutes one group

Use RAID0, RAID10, RAID5 and RAID6. Test each stack on each layout
three times, with a fresh deployment and preconditioning for every
group. Within a group keep the same target, process serving the volume
and cache state. Do not remount between jobs.

| Stack | Role | Jobs per group |
|---|---|---:|
| shorafs-t1 | Primary comparison. The 8 GiB Optane budget allows 6 GiB of clean record media and two 512 MiB areas for file and RAID staging, plus overhead. | 6 |
| shorafs-hdd | Same file path without the external tiers | 6 |
| xfs, btrfs | Native zoned exports. Compare sequential rates to the controls and report random I/O separately. | 6 each |
| raw | Native zoned export, with no random writes | 4 |

This gives 336 measured jobs in 60 groups, or 112 cells with three
measurements each. Record member identity, geometry, versions, available
space, preconditioning, cache allocation and activity. Capture sync times
and verify recovery after reassembly. The runner has to establish these
properties independently of fio. The historical stack used 40 GiB per
drive. Report different geometry explicitly. A single conditioning pass
does not establish saturation, sustained GC or high-occupancy performance.

### Job order

| Order | Workload | Size | QD | Measurement |
|---:|---|---:|---:|---|
| 1 | seq-write | 1 MiB | 16 | One 32 GiB pass, `fallocate=none`, `end_fsync=1` |
| 2 | seq-read | 1 MiB | 16 | One 32 GiB pass |
| 3 | randread-qd1 | 4 KiB | 1 | 10 s ramp, 60 s measured |
| 4 | randwrite-qd1 | 4 KiB | 1 | 10 s ramp, 60 s measured |
| 5 | randread-qd32 | 4 KiB | 32 | 10 s ramp, 60 s measured |
| 6 | randwrite-qd32 | 4 KiB | 32 | 10 s ramp, 60 s measured |

Use one libaio job with `direct=1`, `randrepeat=1`, `randseed=47011`
and a 32 GiB file. All reads carry `--readonly`. Raw runs start on an
empty dedicated export with fio ZBD, at most eight open zones and no
reads beyond write pointers. Round the address range to whole logical
zones and specify the transfer separately with `io_size`. For example,
RAID5 needs 43 zones of 1 GiB each with 768 MiB of capacity. ZBD
constrains the random read distribution to written data. The
[December 18 raw runs](hc620-raw-retest.md) cover an older revision
and sequential I/O only.

Smoke runs use a 32 MiB working set, a one-second ramp and two-second
random jobs. The zone size can be set to the guest geometry. Job names
have a smoke prefix and `compare` rejects them.

## Reading the numbers

* Compute MiB/s from directional `io_bytes` and `runtime`. Check
  `bw_bytes` and check reported IOPS against `total_ios` and time.
  A random ramp can leave a queue in flight. One fio 3.36 QD32 sample
  reported 983 I/Os, 1,014 latency samples and 1,015 blocks. Preserve
  all three counts. Require
  `total_ios ≤ lat_ns.N = clat_ns.N ≤ blocks ≤ total_ios + QD`.
  For a sequential job require equality and the full transfer.
* Mean, p50, p95, p99, p99.9 and maximum use **total** `lat_ns` in
  milliseconds. Reject completion-only evidence. A histogram bucket can
  slightly exceed the observed maximum. Report the minimum, median and
  maximum of per-run values. Never pool samples across repetitions.
* `qd_pct` reports the requested `iodepth_level` bucket.
  `effective_qd` averages lower bucket bounds, normalized by the sum of
  the reported percentages. fio can round small positive values up to
  0.1%. These figures describe the fio queue, with no per-drive inference.
* fio 3.39 can report `sync.total_ios=0` even with `end_fsync=1`.
  Preserve `sync_ios` without inferring final sync duration. Random
  writes do not request per-write fsync or FUA. `wall_ms` spans the
  whole fio process. `post_sync_ms` times an additional sync after it
  exits. Keep those measurements outside directional statistics and
  require consistent coverage across a cell. This extra sync can change
  the next job's cache state. Document where it occurs.
* For each workload choose the higher rate from ext4 and XFS and the
  lower p99 independently. Both ratios divide the new number by the
  control. QD1 random reads must match or exceed the rate. Other target
  rates must exceed it. The p99 must be at most the control value.
  The primary sequential read/write stretch targets in MiB/s are
  800/800 for RAID0, 700/400 for RAID10, 650/550 for RAID5 and 450/400
  for RAID6. The random-write stretch target is ten times the control.
  Context rows show differences only. Check `same_fio` and the test
  conditions before using the numeric `rate_ok` and `p99_ok` flags.

## Two historical controls

Both the November 27 single run and the [December 19 S1.5 series](hc620-dm-controls.md)
used dm-zoned, md, 8 GiB write-through dm-cache and fio 3.39. Rechecked
48 November and 144 December cached JSON files against their CSV rows,
including versions, options, directions, counts, durations, depth,
latency fields and rounding. Both series report 99.954224% in the
sequential QD16 bucket and 100% in the requested random buckets. The
uncached S1.5 run only measured sequential I/O.

The November runs reused dm-zoned state. Available conventional buffers
fell from 486–490 of 520 per member to about 161, which can disadvantage
the later parity runs. WCE was unrecorded. The md setup used
assume-clean without a bitmap and supplies no crash-consistency evidence.
S1.5 reset dm-zoned between repetitions with WCE on and finished each
job with at least 436 free buffers per member. Neither series establishes
performance after buffer exhaustion. RAID6 sequential write differs by
over a factor of three. Compare to both series separately.

Sequential rates use MiB/s, random rates IOPS and p99 milliseconds.
E means ext4 and X means XFS. Ties display E. Each December value is the
better of two per-filesystem medians. Calculations use unrounded values.

| Layout | Workload | Nov rate | Nov p99 | Dec rate | Dec p99 |
|---|---|---:|---:|---:|---:|
| RAID0 | seq-write | 556.92 E | 80.216 X | 569.28 X | 64.750 X |
| RAID0 | seq-read | 362.54 E | 375.390 E | 359.64 E | 421.528 E |
| RAID0 | randread-qd1 | 208.37 E | 15.139 E | 208.78 E | 15.401 E |
| RAID0 | randwrite-qd1 | 1108.20 X | 2.540 E | 1114.76 E | 2.441 E |
| RAID0 | randread-qd32 | 2016.40 E | 132.645 E | 2066.66 E | 128.451 E |
| RAID0 | randwrite-qd32 | 1324.51 E | 152.044 X | 1318.52 X | 162.529 X |
| RAID10 | seq-write | 268.12 E | 177.209 X | 284.41 E | 119.013 X |
| RAID10 | seq-read | 339.14 X | 274.727 X | 343.42 X | 320.864 X |
| RAID10 | randread-qd1 | 206.48 E | 12.648 E | 208.35 X | 11.207 X |
| RAID10 | randwrite-qd1 | 569.39 E | 3.260 E | 582.82 E | 3.326 E |
| RAID10 | randread-qd32 | 1502.69 X | 168.821 X | 1527.79 E | 170.918 E |
| RAID10 | randwrite-qd32 | 793.62 E | 162.529 E | 773.84 X | 156.238 X |
| RAID5 | seq-write | 112.46 E | 316.670 E | 222.52 X | 320.864 E |
| RAID5 | seq-read | 242.15 E | 467.665 E | 237.74 E | 492.831 E |
| RAID5 | randread-qd1 | 194.67 E | 16.908 E | 191.45 E | 17.433 E |
| RAID5 | randwrite-qd1 | 84.17 E | 21.103 E | 84.74 X | 22.675 X |
| RAID5 | randread-qd32 | 1485.74 E | 158.335 X | 1500.82 E | 164.626 E |
| RAID5 | randwrite-qd32 | 417.05 X | 283.116 X | 336.67 E | 367.002 X |
| RAID6 | seq-write | 82.65 E | 1216.348 E | 252.27 E | 509.608 X |
| RAID6 | seq-read | 188.56 E | 488.636 E | 201.40 E | 480.248 E |
| RAID6 | randread-qd1 | 190.75 E | 17.170 E | 192.54 E | 17.170 E |
| RAID6 | randwrite-qd1 | 93.40 X | 20.578 E | 93.08 X | 20.840 X |
| RAID6 | randread-qd32 | 1523.89 E | 152.044 E | 1559.24 E | 145.752 E |
| RAID6 | randwrite-qd32 | 397.71 X | 235.930 X | 324.95 E | 254.804 E |

## Reproduce the checks

Run from the repository root with Python 3.11 or later. The original
November files are local. Set `original` to their directory or use the
committed [November control table](../benchmarks/results/s6-dm-november.csv)
for the archive comparison below.

```sh
tool=benchmarks/hc620/s6matrix.py
python3 -m unittest discover -s benchmarks/hc620 -p test_s6matrix.py
python3 "$tool" plan
python3 "$tool" plan --smoke --stack raw --raw-zone-mib 32
python3 "$tool" controls --csv "$original/performance.csv" --archive "$original/fio-raw.tar.gz"
python3 "$tool" controls --s15 --csv benchmarks/results/s15-hc620-dm-jobs.csv \
    --archive docs/evidence/s15-hc620-dm-controls.tar.gz
```

Use `jobs(layout, stack, rep)` to preserve order, `fio_args(job, filename, output)`
to build the command and `parse(job, raw, wall_ms=..., post_sync_ms=...)`
to parse the decoded JSON. Set `input` to a JSONL of parsed rows without
device names or to a directory of `NAME.json` files. Directory inputs
lack separate timings. The default scope is the full matrix. Repeat
`--layout` and `--stack` to select a subset. Each selected cell still
requires three repetitions.

```sh
python3 "$tool" summary --input "$input"
python3 "$tool" compare --input "$input" --csv "$original/performance.csv" \
    --archive "$original/fio-raw.tar.gz"
python3 "$tool" compare --input "$input" --s15 --csv benchmarks/results/s15-hc620-dm-jobs.csv \
    --archive docs/evidence/s15-hc620-dm-controls.tar.gz
```

## Publish and replay

The [archive tool](../benchmarks/hc620/s6archive.py) reads the 48
full-precision November rows and the December controls independently.
Each job record contains `job`, decoded fio `raw`, `session`, `wall_ms`,
`post_sync_ms`, `io_before` and `io_after`. The snapshots list four
HDDs followed by Optane. Within each row the order is read operations,
sectors read, write operations, sectors written. The interval write
ratio includes ramp and post-sync traffic in the numerator and only
measured logical writes in the denominator. It cannot isolate GC cost.

A separate record binds `session`, `layout`, `stack`, `rep`, `verified`,
`sha256`, `elapsed_s` and `metrics`. State exactly what the digest covers.
Require explicit error and dirty counts, actual cache capacity and staging
traffic for T1, and zero external activity on HDD-only. Strip host and
device paths and fields outside the allowlist. Reparse before publishing.

```sh
python3 benchmarks/hc620/s6archive.py --jobs jobs.jsonl --checks checks.jsonl --output partial
python3 benchmarks/hc620/s6archive.py --jobs partial/evidence.jsonl.gz \
    --checks partial/checks.jsonl.gz --output replay
```

Only complete, verified groups count. Incomplete cells have no three-run
comparison. The `--final` flag requires all 336 jobs and 60 verifications.
Output directories must be new. Synthetic tests cover malformed inputs and
byte-for-byte replay.

## Generate a Chinese report

The [report tool](../benchmarks/hc620/s6report.py) recalculates all
medians and historical comparisons from `evidence.jsonl.gz` and
`checks.jsonl.gz`. It checks `jobs.csv`, `checks.csv` and `cells.csv`
row by row, including the groups hidden by a preview filter. Extended
evidence also requires [the phase table](s6-hardware.md#attribute-long-requests)
in `tails.csv`, with exactly one recomputable row per verified job.

```sh
python3 benchmarks/hc620/s6report.py partial --layout raid10 --stack shorafs-t1 --stack shorafs-hdd
python3 benchmarks/hc620/s6report.py complete --final --output summary.md
python3 benchmarks/hc620/s6report.py complete --final --check summary.md
```

Preview reports give progress and only compare complete cells. Final
reports require a full archive created with `--final`, without filters.
Create a new file or use `--check` for a byte comparison. Divide median
T1 rates and p99 by their respective HDD medians. Count each historical
control separately. The smallest rate ratio and largest p99 ratio identify
the furthest misses. Report post-sync delays separately.

For each control, the last columns in the archive summary count up to
six T1 workloads per layout that meet both the rate and p99 criteria.
For each of XFS and Btrfs the denominator is two sequential rates.
The 24 HDD cells, 16 raw cells and 32 random XFS/Btrfs cells provide
context. Keep their numeric comparisons in `cells.csv` without counting
them toward acceptance. T1 stretch goals are a separate tally. Read each
cell's minimum, median and maximum for both rate and p99 in `cells.csv`.
The maximum of the three per-run maxima records the slowest fio request.

The 6 GiB record area includes its own 8 KiB header and 786,431
records of 8 KiB. Each holds a 4 KiB page, about 3 GiB of payload in
total. The backing file adds two 4 KiB device headers for a length of
6,442,459,136 bytes. Use total hits divided
by total lookups over the three mounts for the query hit ratio. Leave
it undefined without queries. For each random read job sample
`shorafs cache tier FILE` before and after. Deltas of `eligible` and
`eligible_hits` become `tier_qd1_eligible`, `tier_qd1_hits` and their
QD32 equivalents. These include ramp and cold misses skipped by the
tier. They exclude RAM hits, multipage requests, manual prefetch and
the later sample verification.

File staging can turn scattered writes into complete stripes. Record
`stripe_capacity`, `stripe_staged_bytes` and `stripe_bypass_bytes`.
Accept zero staged bytes on a configured RAID tier only with positive
capacity and bypass evidence. In that case the measurement cannot
attribute a gain to RAID staging. Require actual file staging for T1.
Report split-checksum cache bytes, hits, misses and rejections separately.
