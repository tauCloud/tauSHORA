# S6 · Verified sequential reads on native v9

The [probe](../benchmarks/shorafs-v9-read.cpp) measures the S6 read path
inside the process. It covers Format 3, the file cache, native RAID,
simulated member devices and the mount's maintenance guard. It excludes
the kernel, FUSE transport, fio, device timing and any external cache.
These numbers characterize CPU and allocation work on one shared host.
Use hardware traces for actual disk throughput and latency.

## Changes

* A cold aligned file-cache batch of up to 1 MiB can return the backing
  reader's buffer. The first touch records history without allocating,
  copying and joining 256 separate 4 KiB pages. A second touch, a pin,
  a partial hit or an active external lookup keeps its normal admission
  path. Overlapping history and invalidation are rechecked under the
  mutex after I/O.
* A request that exactly fills a single verified extent interval can
  return the checked interval directly. Partial intervals still clip
  bytes, and sparse and multi-extent reads still fill holes with zeroes.
* The RAID read verifies each fetched shard once while the completed
  member buffer is private. A second pass reuses the result when copying
  good shards, retaining them for reconstruction or admitting a prefetch.
  Bad speculative shards stay out of the cache. A bad demand shard still
  triggers reconstruction or an error. Format 3 continues to validate
  the requested extent checkpoints independently of member CRCs.

No format, scheduling, default cache budget or synchronization semantics
change. A normal read verifies the required intervals. A complete
offline file check still validates every extent.

## Workload and counters

The [288 measurements](../benchmarks/results/s6-shorafs-v9-read.csv)
cover six pairs of runs. Each pair used the same probe against 66b758c
(`old`) and the changes above (`new`). Build order alternated. Each
case opens a fresh durable image of a 256 MiB file on four simulated
HC620 members, a 130-zone volume and 64 KiB stripe units. Each 64 KiB
piece carries a position marker. Every returned byte is compared to
the source. The file cache holds 16 MiB, the two index limits are
16384 pages each and the FUSE forward window is disabled. The normal
stripe cache is 64 MiB. Rows marked `stripes=0` disable it.

`shuffle=1` uses one ordered reader. Values 4 and 16 permute each group
of that many requests reproducibly, modeling dispatch disorder in isolation.
`shuffle=0` uses four real worker threads claiming successive requests
from a simulated queue of depth 16. They acquire the same exclusive
maintenance guard as the mount and run the read and access-time callbacks.
A completed request issues the next request immediately. The order of
lock acquisition can differ from the application order. The simulated
queue includes 12 requests awaiting worker dispatch at full occupancy.

`MiBps` divides the logical bytes by summed service time under the guard.
It excludes guard waits and the final byte comparison. `p99_us` measures
this same service interval. `guard_p99_us` measures guard acquisition
and `qd_p99_us` spans simulated issue to response. The byte comparison
runs under the guard and can increase waits for following requests.
Every figure below is the median of six per-run values. Scheduling,
thread placement and allocator reuse can affect timings.

### Ordered 1 MiB reads with the stripe cache

| Layout | Service MiB/s, old → new | Service P99 ms, old → new | Member reads | Member 0 / 1 / 2 / 3 KiB |
|---|---:|---:|---:|---|
| RAID0 | 701 → 1211 | 5.73 → 3.96 | 224 | 65536 / 65536 / 65536 / 65536 |
| RAID10 | 705 → 1170 | 8.08 → 5.75 | 142 | 68608 / 68608 / 62464 / 62464 |
| RAID5 | 661 → 1129 | 6.30 → 4.21 | 168 | 87360 / 87360 / 87360 / 0 |
| RAID6 | 743 → 1215 | 6.92 → 4.26 | 210 | 131072 / 131072 / 0 / 0 |

RAID5 here uses fixed parity. Its last 64 KiB comes from the installed
partial-stripe tail. Clean reads do not need the parity members.
RAID10 uses lookahead to send separate contiguous spans to the two
mirror copies. Without the stripe cache this ordered trace used only
the first two members. With 128 KiB ordered requests service throughput
improved by 16–29% across the four layouts.

For every deterministic order the member byte counts, command counts,
prefetches and hits matched between builds. The filesystem requested
exactly 256 MiB of payload in every run. The ratio of physical member
bytes to requested file bytes was approximately 1.00 on ordered reads.
Four-request shuffle groups raised it to 1.141, 1.082, 1.122 and 1.082
on RAID0, RAID10, RAID5 and RAID6 respectively. RAID10 then sent 93% of
bytes to the first two members. For shuffled RAID0 groups of four, service
P99 rose from 2.79 to 2.99 ms.

### Four workers, simulated QD16, 1 MiB

| Layout | Service MiB/s, old → new | Guard P99 ms, old → new | Queue P99 ms, old → new |
|---|---:|---:|---:|
| RAID0 | 745 → 1264 | 259 → 102 | 267 → 107 |
| RAID10 | 469 → 973 | 185 → 191 | 210 → 209 |
| RAID5 | 584 → 1172 | 203 → 196 | 227 → 201 |
| RAID6 | 744 → 1235 | 253 → 152 | 255 → 153 |

Guard waits can dominate queue tail latency even after service work
falls. In particular, RAID10 had almost unchanged queue P99. Four
workers can overlap FUSE dispatch, while the filesystem operations
still serialize under the guard. A separate admission-order experiment
is needed before changing worker scheduling.

## Reproduce

The current build provides the `shora_fs_v9_read` target with `--benchmarks=y`.
To compare old revisions, copy the probe and build against matching headers and
the release library. Alternate build order six times using one process
per run. The combined CSV adds `build` and records the pair number in
`round`.

```sh
clang++-18 -O2 -std=c++20 -Iinclude -Itests benchmarks/shorafs-v9-read.cpp \
  build/linux/x86_64/release/libtau_shora.a -pthread -o shorafs-v9-read
MALLOC_MMAP_THRESHOLD_=33554432 MALLOC_TRIM_THRESHOLD_=1073741824 \
  ./shorafs-v9-read 1 > read.csv
```

[RAID10 stream tracking](shorafs-read-sequence.md) measures the effect of out-of-order arrival on prefetch and mirror use.
