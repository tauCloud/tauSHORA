# Implementation status and developer guide

The repository now contains an executable C++20 storage laboratory. It begins
M0–M5, but does not complete their release gates. An experimental Linux adapter
now accepts empty whole host-managed disks with a conventional prefix, alongside
the memory/file emulators. Its explicit `linux-member-create --confirm-empty`
command writes bootstrap labels; see RFC 0012 before using it. An optional
VM-only ublk transport exports the native engine, conventional translation or
a separate volatile lab device. Four 4Kn HC620s have passed a bounded RAID6
data-integrity test, including all six pairs of surviving members and both
scrubs. Hardware power loss, physical hotplug and sustained drive performance
remain outside that result. [HC620 qualification record](evidence/hc620-raid6-acceptance.log).
Separate two-member mirror and three-member RAID5 runs on these HC620s
verified native and translated data after separate-process reassembly from
every single-member omission. The translated fixture included a discarded
4 KiB block. Both healthy native and translated scrubs passed.
[Mirror and RAID5 recovery log](evidence/hc620-mirror-raid5-recovery.log).
Physical replacement restored the two-member mirror and three-member RAID5
on a spare HC620. The original 64 KiB maintenance quanta held foreground I/O
behind repeated whole-device zone reports. In a diagnostic 128 KiB rewrite,
the original adapter issued 4,842 batched reports plus 10 single-zone reports.
About 7.69 s of an 8.0 s write was spent in the report ioctl. The exclusive
Linux writer now tracks nonempty zones and uses live single-band write pointer
checks. The same probe issued 14 single-zone reports and took 308–311 ms.
[Physical probe](evidence/hc620-zone-report-probe.cpp) ·
[Regression tests](evidence/hc620-zone-report-regression.log).

With the same physical workload and 64 KiB quanta, foreground 4 KiB read/append
p99 fell from 6.37/10.54 s to 117/252 ms during mirror rebuild, from
6.63/5.43 s to 118/181 ms during RAID5 rebuild, and from 8.10/16.07 s to
355/546 ms during two-group mirror balance. Replacement enrollment through the
initial write gate still took 6.91 s on mirror and 9.64 s on RAID5.
[Original rebuild](evidence/hc620-rebuild-latency.log) ·
[Original balance](evidence/hc620-balance-latency.log) ·
[Fixed hardware measurements](evidence/hc620-zone-report-performance.log).

The M5 workload kept 121.5 MiB live in a 128 MiB checkpointed translated
volume on the four-drive mirror pool, using the direct API at queue depth one
without an external cache. Over eight windows, cyclic 128 KiB rewrites with
random 4 KiB reads improved from 15.73 to 329.43 KiB/s of application
writes. Rewrite p99 fell from 8,176 to 407 ms. Both measurements included
one reclaimed zone with zero live records copied. HDD-only reopen verified
all 32,768 logical blocks in each run.
[Original near-full measurements](evidence/hc620-nearfull.log) ·
[Fixed run](evidence/hc620-zone-report-performance.log) ·
[Workload source](evidence/hc620-hardware-workload.cpp).
The [Debian VM revalidation](vm-validation.md#debian-13-acceptance-revalidation)
records the native filesystem growth results and kernel-specific limits.

### Four-member HC620 RAID5 with ext4 and SSD writeback

On Debian 13 Backports, the same 128 MiB test volumes were reformatted and seeded for each revision. All runs used one outstanding application request. The sequential workload overwrote 64 MiB in 128 KiB requests and issued fsync every 8 MiB. The external dm-writecache used a 16 MiB P4801X slice. Its capacity allowed the test to reach HDD backpressure within one run.

| Backend | Write cache | Hot 4 KiB read p50 / p99 (ms) | 4 KiB fsync p50 / p99 (ms) | Foreground write (KiB/s) | Including drain to HDD (KiB/s) |
|---|---|---:|---:|---:|---:|
| Original | None | 14.969 / 289.143 | 850.012 / 1284.618 | 165.5 | 164.9 |
| Original | P4801X | 15.001 / 16.040 | 0.121 / 0.375 | 208.4 | 154.6 |
| Optimized | None | 15.523 / 108.130 | 266.767 / 443.195 | 438.3 | 437.1 |
| Optimized | P4801X | 15.358 / 16.286 | 0.118 / 0.385 | 578.4 | 427.6 |

In six same-data rewrites per size, median native block latency fell from 316 to 92 ms at 4 KiB and from 670 to 208 ms at 128 KiB. Four-member checkpoint phases now issue independent Linux-device operations concurrently. A COW page batch shares a flush on each replica before readback and root publication. Page-aligned checkpoint writes avoid 4Kn read-modify-write, and partial stripes write only the sectors occupied by the tail frame. Each 4 KiB probe still published two checkpoints and performed 32 device fsync calls.

All four ext4 runs passed read-only e2fsck and file verification after HDD-only reassembly. Each writeback run drained every allocated cache block and cleared the temporary SSD range. Clean hot reads recorded zero SSD read hits. These measurements cover the specified test volume, cache size and workload.

[Original runs](evidence/hc620-ext4-p4801x-writeback.log) ·
[Optimized runs and syscall counts](evidence/hc620-ext4-metadata-performance.log) ·
[Regression results](evidence/hc620-ext4-metadata-regression.log) ·
[Workload](../benchmarks/ext4-writecache.py).

### Joined block and native checkpoints

The preceding hardware table predates the joined publication path. The first joined implementation
measured 16 member flushes per in-band 4 KiB overwrite on four-member 4Kn RAID5.
It flushed the tail and map pages together, then flushed invalidation, preparation
and certification separately on each member. The same checkpoint
also publishes the last checksum root when a stripe seals. Foreign pool extents
retain the durable data-group to anchor handoff. A native remap or a large
multi-batch checksum update can require additional checkpoints.

[Crash, recovery and bounded-I/O regressions](evidence/hc620-joined-checkpoint-regression.log) ·
[Publication protocol](rfcs/0017-native-owned-paged-block-maps.md#data-mapping-and-gc-order).

#### Physical results on Debian 13 Backports

The four original HC620s ran the joined-checkpoint build on Linux 7.3.4.
On the same 64 MiB ext4 overwrite, uncached throughput including the final HDD
flush rose from **437.1 to 621.3 KiB/s** (+42.1%, 1.42×). Each run used direct
128 KiB requests at QD1 with fsync every 8 MiB. The raw P4801X repeated the
same sequence, content generation and fsync boundaries.

| Configuration | Write seen by application (MiB/s) | Including final drain (MiB/s) | Last 32 MiB at application (MiB/s) | Final drain (s) |
|---|---:|---:|---:|---:|
| Uncached | 0.608 | 0.607 | 0.612 | — |
| 16 MiB | 0.798 | 0.594 | 0.605 | 27.52 |
| 256 MiB | 1027.685 | 0.616 | 1034.520 | 103.77 |
| Raw P4801X | 1113.952 | 1113.952 | 1146.984 | — |

The 16 MiB cache used high/low watermarks of 50/45 percent and 16 writeback jobs.
The 256 MiB cache used 90/75 percent and 128 jobs. The 64 MiB write fits in the
larger cache. Its application rate measures burst absorption. The drain-inclusive
rate measures how long this entire write took to reach the HC620s.

fio 3.36 ran one direct-I/O libaio job on an 8 MiB working set, with a 1 s ramp
and an 8 s measurement. Clean reads preceded writes. The read-after-write case
followed a complete overwrite of the working set. The random workloads report
IOPS. The fsync figures are fio's separate sync latency on a direct writer.

| fio workload | Uncached | 16 MiB | 256 MiB | Raw P4801X |
|---|---:|---:|---:|---:|
| Clean random read QD1 | 492.3 | 505.4 | 508.6 | 43,741.3 |
| Clean random read QD32 | 543.6 | 543.5 | 547.9 | 198,437.8 |
| Random write QD1 | 16.2 | 33,898.0 | 37,031.6 | 44,987.1 |
| Random write QD32 | 13.5 | 136,971.8 | 132,611.9 | 212,850.8 |
| 70/30 random read/write QD32 | 45.2 | 39,094.0 | 144,476.1 | 202,296.0 |
| Read after full overwrite QD32 | 539.0 | 46,148.3 | 143,120.4 | 205,573.1 |
| Random write with per-write fsync QD1 | 5.6 | 3,424.7 | 17,463.1 | 42,679.2 |
| 128 KiB sequential read QD1 (MiB/s) | 23.3 | 23.5 | 23.5 | 1,614.5 |
| 128 KiB sequential write QD1 (MiB/s) | 0.6 | 41.2 | 1,194.3 | 1,408.0 |
| Per-write fsync p50 / p99 (ms) | 160.432 / 320.864 | 0.045 / 0.309 | 0.044 / 0.155 | 0.019 / 0.036 |

All three ext4 workloads passed HDD-only e2fsck and content verification. Each
fio file matched its pre-drain hash after an independent HDD-only reopen. All
writecache targets reported zero errors and no allocated or in-flight blocks
after forced drain.

[Raw measurements, build hashes and cache counters](evidence/hc620-joined-checkpoint-performance.log) ·
[fio workloads](../benchmarks/ext4-io-matrix.py) · [ext4 workload](../benchmarks/ext4-writecache.py).

#### Batched stripe writes and verified shard reads

The original 128 MiB ext4 volume repeated the 64 MiB QD1 overwrite with 128 KiB direct requests and fsync every 8 MiB. The application wrote 1074.2 KiB/s. Including the final origin flush, throughput changed from 621.3 to **1069.9 KiB/s (+72.2%)**. The 4 KiB fsync p50/p99 were 159.723/226.299 ms.

| Native overwrite | Previous → current member fsync calls | Previous → current median latency (ms), six samples |
|---|---:|---:|
| 4 KiB | 16 → 12 | 49.38 → 57.60 |
| 128 KiB | 24–28 → 16 | 195.83 → 120.34 |

All four members appended the completed stripes of each request in contiguous batches and verified them before publication. The joined path flushed new COW pages and the partial tail together with checkpoint preparation. Invalidation and certificate publication retained their own barriers.

| 4 KiB random read, 8 MiB range | QD1 IOPS | QD32 IOPS | QD1 p50 / p99 (ms) |
|---|---:|---:|---:|
| Previous ext4 build | 492 | 544 | 1.942 / 2.408 |
| ext4 | 2,180 | 2,507 | 0.432 / 0.741 |
| hdd1 | 12,461 | 10,732 | 0.075 / 0.113 |
| hdd2 | 12,653 | 10,732 | 0.074 / 0.112 |
| hdd3 | 12,513 | 10,667 | 0.075 / 0.112 |
| hdd4 | 12,547 | 10,577 | 0.075 / 0.113 |

Each raw member was read directly and read-only from an 8 MiB written band prefix. Each fio job used an 8 s measurement after a 1 s ramp. A healthy sealed read now checks the covering data shards. Reconstruction and scrub retain the full-stripe path. The ublk queue still executes requests synchronously.

A new 384 MiB ext4 volume on the same four-member RAID5 ran three sequential passes over 320 MiB with a 256 MiB P4801X writecache. Each pass used distinct content, direct 128 KiB writes and fsync every 8 MiB. High/low watermarks were 90/75% and writeback_jobs was 128.

| Pass | Foreground MiB/s | Final 64 MiB, MiB/s | Dirty occupancy at end |
|---|---:|---:|---:|
| 1 | 4.912 | 1.012 | 100.0% |
| 2 | 4.569 | 0.996 | 100.0% |
| 3 | 4.629 | 1.015 | 100.0% |

The final two foreground passes averaged **4.599 MiB/s**. The overall rate including the final 239.29 s drain was **2.164 MiB/s**. All cache blocks were free before detaching. Read-only e2fsck and the full 320 MiB SHA-256 check passed after an independent HDD-only reopen.

The cache first reported zero free blocks after 256 MiB. During the remaining 64 MiB of first-pass writes to distinct offsets the rate was **1.012 MiB/s**. The next passes revisited existing addresses. At the end of the third pass the target reported 50,728 cumulative bypassed 4 KiB blocks. The rates including final drain count logical application bytes; intermediate overwritten versions can coalesce in the persistent cache. [Kernel status counters](https://docs.kernel.org/admin-guide/device-mapper/writecache.html) · [Repeatable file workload](../benchmarks/ext4-writecache.py).

[Hardware measurements](evidence/hc620-stripe-batching-performance.log) · [Fault regressions](evidence/hc620-stripe-batching-regression.log).

#### Per-request persistence, read concurrency and data placement

All four 4Kn HC620s reported a write-back drive cache, FUA support and a limit of 128 open zones. The guest used Debian 13 with the 7.3.4 Backports kernel. Each 64 MiB stream overwrote a pre-seeded file using direct 128 KiB requests at QD1 and fsync every 8 MiB. The origin rate includes unmount and the final device flush. The separate O_DSYNC control overwrote a preallocated 8 MiB range twice at QD1. fio read the same 8 MiB working set for 8 seconds after a 1-second ramp. These are hot-range IOPS.

| Storage | Origin MiB/s | O_DSYNC MiB/s | 4 KiB fsync p50 / p99 (ms) | 4 KiB read QD1 / QD32 (IOPS) | 128 KiB write QD16 (MiB/s) |
|---|---:|---:|---:|---:|---:|
| Existing four-member RAID5, ext4 | 1.292 | 1.132 | 115.01 / 181.78 | 6,708 / 8,453 | 2.054 |
| Fresh four-member RAID5, compact placement, ext4 | 1.255 | 1.252 | 113.41 / 171.85 | 6,543 / 7,614 | 2.218 |
| Single HC620, conventional region, ext4 | 88.619 | 13.284 | 25.00 / 25.11 | 9,805 / 12,887 | 128.431 |
| Single HC620, native zoned realtime XFS | 73.334 | 2.767 | 41.65 / 41.75 | 11,789 / 10,241 | 214.793 |

The previous ext4 reference on these four drives was 1069.9 KiB/s including flush, with 2,180 / 2,507 random-read IOPS at QD1 / QD32. Its original uncached run used a 12-zone group. The current runs used the preserved group from the previous oversize-cache test. Each comparison used the same application workload. The final original-placement QD1 128 KiB write latency was 92.08 ms at p50 and 150.00 ms at p99.

The old executable was also profiled in place before the first format-feature upgrade. The median of five single-checkpoint 128 KiB writes was 110.92 ms. Overlapping member calls were counted once in wall time. Median component times were 23.01 ms for data persistence, 24.25 ms for bank invalidation, 29.37 ms for preparation, 9.78 ms for certificate publication and 13.35 ms for zone ioctls. Component medians need not add up to the median request time.

The final same-data request had an 88.37 ms median over 6 single-checkpoint probes. The shared data and page flush accounted for 60.16 ms, certificate publication 13.81 ms, other reads and writes 3.45 ms, zone ioctls 7.99 ms and residual time 4.99 ms. Each such write issued four member fsync calls and four durable certificate writes. The profiler assigns the shared flush to the final data append. The median host bytes submitted to the four drives were 656 KiB per 128 KiB request, including the four certificate sectors. On 4Kn each 4 KiB payload also occupies one 4 KiB record-header sector. Each ordinary write completes after the protected root is durable. At QD1 a second application request becomes available only after that completion.

The fresh compact layout put 1 GiB of conventional metadata starting at 130 GiB on each member and its sequential area starting at 147 GiB. It exposed 4,096 physical bands to an array with 24 logical zones. Version 6 reserves 392 MiB for partial tails on this geometry. The old per-physical-band scheme would reserve 1,568 MiB for those tails alone. The original pool's on-disk addresses were preserved. New large paged arrays use native format 6. A joined small checkpoint also uses Store descriptor feature bits 3 on existing arrays, so their recovery tools need the updated reader. The placement comparison includes the effects of formatting a fresh pool and changing its geometry. The single-drive XFS control used xfsprogs 6.15 with a conventional metadata slice and a sequential realtime slice on the same HC620. The streaming file's realtime flag was checked before measurement.

The P4801X writeback target held 65,280 usable 4 KiB blocks. The application wrote three distinct versions of a 320 MiB file with fsync every 8 MiB. High and low watermarks were 90% and 75%, with 128 writeback jobs.

| Pass | Foreground MiB/s | Last 64 MiB with cache full (MiB/s) |
|---|---:|---:|
| 1 | 6.231 | 1.288 |
| 2 | 5.596 | 1.213 |
| 3 | 5.017 | 1.087 |

The final drain took 103.21 s. Logical throughput over 960 MiB including drain was 3.483 MiB/s. Repeated overwrites can coalesce in the persistent cache. The HDD-only read-only filesystem check and full 320 MiB SHA-256 verification passed after detaching the clean cache.

[Final hardware results](evidence/hc620-placement-queue-performance.log) · [First profiling pass](evidence/hc620-compact-checkpoint-performance.log) · [Shared-flush A/B](evidence/hc620-shared-flush-performance.log) · [Regression results and builds](evidence/hc620-placement-queue-regression.log) · [Exact lab workloads](evidence/hc620-placement-workloads.tar.gz).

#### RAID placement used for filesystem comparisons

`native-array-create-rotating raid5` creates a paged RAID5 array in native format 7. For stripe number *s* within a band, logical data or parity slot *i* resides on physical member *(i + s) mod N*. Checksums retain physical-member order. Reads, parity reconstruction, scrub, rebalance and replacement all use the persisted placement. Formats 3 through 6 keep their original addressing. A format-7 array requires a format-7-capable reader.

The `single`, `raid0` and `raid10` layout arguments create respectively a one-member array, a pure stripe, and a stripe of mirror pairs. For four-member RAID10 the pairs are slots 0/2 and 1/3. Degraded reads need a surviving member of each pair. The replacement API enrolls one RAID10 replacement per campaign.

On a checkpointed, single-group conventional export, disjoint pending writes with matching flags can place up to 32 independent 4 KiB records in one append and publish one map root. Overlapping requests fall back to ordered processing. Contiguous batches can still use the previously supported 64-record limit. Flush and FUA boundaries are preserved.

The opt-in `block-create-packed` and `pool-block-create-packed` commands format
a new v4 volume. Its replicated COW map stores the LBA, sequence, physical slot,
discard flag and payload CRC together. Each data slot consumes exactly 4 KiB.
Four-member RAID5 with a 64 KiB stripe unit writes 192 KiB of user data and
64 KiB of parity per complete stripe. The export admits 960 KiB per request
on this geometry. Up to 21 complete stripes from already queued contiguous
writes can share a checkpoint when their flags and destination segment permit.
A short request or a durability boundary commits a partial tail as necessary.
RAID5 retains data readback before the root certificate is published.

The committed map selects the payload on recovery. If a non-anchor group
appended data before its map publication failed, recovery retains the old map
and accounts the bounded unpublished suffix as reclaimable space. Version 4
uses the same flush and FUA ordering as the checkpointed format. Existing
volumes reopen with their original record layout. Moving existing contents
to the packed format requires copying them to a newly formatted volume.

The ublk conventional frontend can retain up to 4,096 decoded map pages per open translated volume. Pages are allocated on demand. This cache holds verified address mappings in RAM and adds no write acknowledgement or data-persistence stage. On a cold map lookup, the logical page prefix determines the first HDD replica to try. A missing or invalid page falls back to the other replicas, and scrub still checks them all. The standalone index default remains 64 pages.

A dedicated `--block` or `--pool-block` export accepts `--read-depth N` before the mode. Values from 1 through 32 set the number of kernel request slots and the maximum number of simultaneously verified one-block reads. The default uses 16 slots and up to eight read workers. Increasing the number of slots also changes how many writes Linux can have pending. Flush ordering and the bounded write transaction size are independent of the read setting.

In translation formats v1–v3 on 4Kn media, a record occupies one 4 KiB header sector plus
4 KiB of application data. Four-member RAID5 adds one parity shard per three
data shards. Filling full stripes therefore takes about 2.67 MiB of member
writes per MiB of application payload before checkpoint and partial-tail I/O.
Each healthy foreground write still checks the newly stored stripe data before
publishing its map. A 256 MiB SSD writeback slice accepts a fitting burst at
SSD speed, then its reusable space depends on this HDD path. The conventional
export now joins up to 128 contiguous 4 KiB records from queued requests
(512 KiB of payload, 1 MiB encoded on 4Kn) at a time. The map and data share
one checkpoint on an admitted single-group segment. Scattered writes retain
the 32-record limit and cross-segment requests use the regular write path.

The physical filesystem matrix uses a 512 MiB file, a 256 MiB P4801X writeback slice, 4 KiB random workloads at QD1 and QD32, and complete 1 MiB sequential transfers at QD16. Random reads use both the full file and an 8 MiB hot range. The cache begins the random-read phase clean, after the sequential file has been drained to disk. Subsequent random writes share that cache in test order. fio requests direct I/O; its foreground sequential write includes an end-of-job fsync. The separate origin rate includes unmount, forced cache drain and the HDD flush. Each successful combination compares SHA-256 before and after HDD-only remount. The final four HDD read counters in each row include metadata I/O and the random-read ramp. Single-drive zoned XFS and Btrfs use bounded physical slices. Native four-member filesystems use a zoned tauSHORA array export. The translated filesystems use the conventional pool export, with dm-writecache above it in the writeback cases. A Debian VM with the same kernel accepted dm-writecache on a conventional origin, then rejected the host-managed origin plus conventional SSD combination with EINVAL when calculating the queue limits. [Kernel probe](evidence/hc620-dm-writecache-zoned-vm.log).

[Verified physical measurements](evidence/hc620-filesystem-matrix-results.csv) · [Physical run log](evidence/hc620-filesystem-matrix-performance.log) · [Core and sanitizer regressions](evidence/hc620-filesystem-matrix-regression.log) · [Debian VM filesystem preflight](evidence/hc620-filesystem-matrix-vm-preflight.log) · [Exact filesystem matrix workloads](evidence/hc620-filesystem-matrix-workloads.tar.gz).

## Build and run

Requires Linux, xmake 3.1.1 or newer, and a C++20 compiler. There are no fetched
dependencies in the core build. GCC 14 is the Debian 13 compiler baseline;
the CI workflow builds GCC 14 and Clang 18 on Ubuntu 24.04.

```sh
xmake f -m debug --tests=y
xmake
xmake run taushora_tests
xmake run taushora inventory
xmake run taushora demo mirror
xmake run taushora demo raid5
xmake run taushora demo raid6
```

The deterministic suite supports `taushora_tests --list` and
`taushora_tests --shard INDEX COUNT [--list]`; indices are zero-based. CI runs
eight whole-case shards per compiler with optimized sanitizer builds. This
retains every case while allowing the joint fault matrices, which exceed the
old one-hour limit, to finish. The workflow has not been run remotely as part
of this local validation.

`inventory` reads sysfs only. Missing values are JSON null; sysfs values retain
their textual representation. Zone capacities and conventional-zone ranges
require `report-device /dev/DEVICE`, which uses an O_RDONLY descriptor and Linux
read-only geometry/zone ioctls. Inventory does not infer negotiated ublk features
from a kernel version or control-node presence.

```sh
xmake f -m debug --sanitizers=y -o build/asan
xmake
xmake run taushora_tests
```

Some ptrace-based sandboxes cannot run LeakSanitizer. In that environment use
`ASAN_OPTIONS=detect_leaks=0 xmake run taushora_tests` and report the leak-check
limitation separately. This still runs AddressSanitizer and UndefinedBehaviorSanitizer.

## Protected paged block mappings

`block-create-paged` and `pool-block-create-paged` format version-2 block volumes
whose maps live in protected HDD conventional metadata. Native-owned index roots
share the array checkpoint, with data-before-map publication, a bounded replay
overlay after interruption, and mapping publication before GC source reclamation.
The same block and ublk APIs detect the format when opening it. Legacy formatting
commands retain version-1 RAM maps.

The map LRU is capped at 64 pages per index. A sparse-file test exercises
1,048,577 logical blocks, exceeding the legacy 4 GiB map ceiling. The bitmap,
replay overlay and I/O buffers have explicit bounds. On native versions 3/4, checksum vectors and
the pool directory retain their earlier limits, and opening still scans
retained records and logical addresses. Member replacement now reconstructs
reachable index pages before promoting their membership epoch.

See [RFC 0017](rfcs/0017-native-owned-paged-block-maps.md) for formats, publication,
recovery and replacement; [RFC 0016](rfcs/0016-protected-paged-index.md) describes
the underlying index. File-member creation accepts an optional metadata MiB
reservation for larger maps. Existing populated version-1 block volumes are not
migrated automatically. Use `TAUSHORA_PAGED_MAP=1` with the updated integration
harnesses to select the new format; prior filesystem logs retain their old scope.
The new path passes 885,321 core assertions, both VM kernels' array/pool GC
pressure matrices, baseline ext4 foreground writes during member reconstruction,
and baseline ordinary XFS on a RAID6 pool with complete external-cache removal.
See the [paged-map validation record](vm-validation.md#native-owned-paged-block-maps)
for source identities and exact test scopes.

## Scope by milestone

Native checkpoint version 5 additionally stores stripe checksums in an internal
protected index. `native-array-create-paged` opts into it; original creation
retains versions 3/4. This removes the per-stripe RAM vector and its checkpoint
capacity restriction while preserving fixed zone/directory, tail-arena and CMR
limits. [RFC 0018](rfcs/0018-paged-native-checksums.md) specifies multi-batch append
publication, reset/key reuse, reconstruction and format compatibility. Its
validation is separate from the preceding paged-block results above.
The complete core passes 949,862 assertions. Its focused sanitizer checks pass
64,542 assertions; additional combined array/pool faults pass 333,376 Clang
assertions under both Clang and GCC 13 ASan/UBSan. Both kernels pass the new format's GC pressure
matrix, and baseline ext4/mirror rebuild plus XFS/RAID6 cache-loss checks pass.
See [version-5 evidence](vm-validation.md#paged-native-checksum-integration).

| Milestone | Implemented experiment | Still required for the roadmap gate |
| --- | --- | --- |
| M0 | Read-only inventory and full zone reports on four [HC620 SAS drives](evidence/m0-hc620-inventory.log); native-engine zoned ublk export; killed-daemon reassembly; filesystem/dm-linear growth harness | Production frontend lifecycle/replay, full profile qualification and Backports Btrfs small-volume limits |
| M1 | Binary codec, CRC32C, CMR checkpoint protocol, protected paged-index primitive and native checkpoint embedding, persistent file/Linux bootstrap UUIDs and writer fencing, deterministic faults, HDD-only assembly, physical write-pointer/data divergence model, logical oracle, [native checkpoint fuzzing](fuzzing.md) | Production bootstrap/WAL/checkpoint format, asynchronous timeout/replay model, controller failure and timeout qualification, remaining metadata/frontend parser coverage and hardware power-cut qualification |
| M2a | Memory/file/Linux-backed mirror stripes, native zone allocation/remap, divergent-pointer recovery, generation reset, named volumes, shared protected XFS metadata/data exports and native filesystem harness | Broader filesystem workloads and controller/media-fault qualification beyond the HC620 member-omission and replacement tests |
| M2b | Sequential k+1 stripes, fully replicated HDD partial-stripe records, checksummed seal/remap/reset, crash-plus-loss tests, shared protected XFS metadata/data exports, native filesystem harness, opt-in paged native checksum tables with bounded cache and multi-batch publication | Larger directory/CMR geometries and broader recovery/filesystem qualification |
| M3 | Logical/native pool and volume growth, restartable checkpoint maintenance, native member enrollment and verified stripe/tail rebuild, bounded stripe-copy/verification quanta, persistent pause/resume, interleaved foreground I/O, native band repair, restartable native scrub/intra-group relocation, protected multi-group directory, stable extent growth, restartable cross-group zone moves and VM zoned pool exports with deferred source requests, translated pool volumes and shared zoned/conventional exports, mirror/RAID5/RAID6 Btrfs growth and mirror/RAID5/RAID6 XFS growth onto an added group, same-owner live pool administration and fixed-range tail exports, healthy planned online member replacement for zoned/translated/paired exports, larger replacement members with a fixed addressable prefix; opt-in persistent capacity-weighted automatic balance (RFC 0022), with 40,320 fault workflows and paired-export traffic on both VM kernels | Mounted-filesystem qualification during automatic balance, strict total-I/O/latency budgets, failed-target retargeting |
| M4 | P/Q codec at widths 4–8, physical-emulator RAID5 widths 3–8 and RAID6 widths 4–8 with paged checksum tables, exhaustive allowed erasures, reset/growth and maintenance, 512/4096-byte sectors; four HC620 HDDs with all six two-member readback combinations | Broader sustained geometry workloads and full two-failure hardware qualification |
| M5 | Native array/pool block translation with persistent version records, discard/tombstones, incremental segment GC with scan/copy budgets, deferred ublk writes and disjoint-read progress, conventional ublk export and ext4/XFS VM acceptance; native-owned HDD paged maps and native checksum tables for arrays/pools with bounded cache/replay, metadata-page replacement, capacity beyond the RAM-map limit, dual-kernel GC checks, enhanced-kernel cache/migration checks and ext4/mirror plus XFS/RAID6 acceptance; optional disposable file-backed record cache with HDD-first completion and native/pool integration; opt-in v3 protected segment summaries and at-most-one-append block recovery (RFC 0020), six regular-file cache/reclaim performance profiles and a 94.92%-occupied HC620 mirror-pool measurement | Live translated growth, strict total native I/O/latency budgets, write coalescing/destage optimization, physical cache qualification, broader filesystem, full-drive-scale and mixed-live-record GC performance qualification |

The snapshot store is an experimental **CMR** backend with memory and persistent
regular-file and Linux conventional-prefix adapters. The native data view issues
sequential Linux writes and zone-management ioctls. Every root
publication rewrites the bounded checkpoint. The older `Engine` keeps its data
there; `NativeArray` uses it for mappings and references, with outboard data and
replicated tails. Read [RFC 0001](rfcs/0001-experimental-cmr-checkpoints.md)
and [RFC 0002](rfcs/0002-membership-and-file-devices.md) before modifying recovery
or making durability claims. RFC 0002 changes the experimental descriptor format;
older laboratory images are not automatically upgraded.

The public engine is synchronous and serializes operations with one mutex.
`Store` enforces one writer per opened adapter; persistent files additionally use
exclusive host-local `flock` locks. Exceptions use `Error` with
an `Errc`; simulator power cuts use a separate `PowerCut`. Reads return zeros for
unwritten ranges and the unwritable tail between zone capacity and zone length.
Partial/cross-zone writes are rejected. Every successful mutation is durable in
the simulator; degraded assembly is read-only. The optional cache can be dropped
at any time and is invalidated on publication.

## Multi-group pool experiment

`NativePool` places stable whole-zone volume extents across independent groups.
The first group protects the HDD catalog; each group independently protects its
mapped data. Explicit cross-group moves persist reservation/pause/promotion,
freeze only the affected logical zone, and verify data before changing its
mapping. Read [RFC 0010](rfcs/0010-native-multi-group-pool.md) for format,
ownership, crash recovery and bounded-directory limits.

Use already initialized, empty native file arrays as the group candidates:

```sh
taushora pool-create lab a0 a1
taushora pool-volume-create data 2 a0 a1
taushora pool-add-group a0 a1 --new b0 b1
taushora pool-grow-volume data 2 a0 a1 --group b0 b1
taushora pool-inspect a0 a1 --group b0 b1
taushora pool-move-start data 0 TARGET_GROUP_UUID a0 a1 --group b0 b1
taushora pool-move-step a0 a1 --group b0 b1
taushora pool-scrub a0 a1 --group b0 b1
python3 tests/integration/native-pool-file.py build/linux/x86_64/debug/taushora
```

`pool-move-step` completes one zone using bounded core steps; `pool-move-pause`,
`pool-move-resume` and `pool-move-cancel` persist their transitions.
`pool-volume-create-in NAME ZONES GROUP_UUID GROUPS...` selects an explicit
protection/geometry policy when the pool contains different layouts.
`pool-read NAME LBA BLOCKS`, `pool-write NAME LBA INPUT`, and
`pool-reset NAME ZONE` take the same trailing group arguments. LBAs use the
volume's native sector size. Group/member argument order does not define disk
authority. Do not access the reserved `tau-pool/` native volumes directly.

The catalog is limited to 16 groups, 64 volumes, 1024 extents and 32 KiB encoded
state. Anchor loss beyond its protection budget prevents pool assembly. An
unavailable data group isolates its extents. The VM daemon now has `--pool` and `--pool-read-only` exports with deferred
source-zone requests during migration; see [RFC 0011](rfcs/0011-pool-zoned-frontend.md).
The export currently requires unlimited emulated zone resources and every group
present. Translated pool volumes and paired zoned/conventional VM exports now share one
pool session. The control channel below adds live enrollment, migration controls
and fixed-range tail exports; automatic balancing remains outstanding. Earlier
mirror, RAID5 and RAID6 Btrfs tests passed growth onto a newly added group,
including a 1025 MiB payload exceeding the original 1 GiB device. Those earlier
tests closed the export for enrollment and resized the filesystem after re-export.
Each layout passed complete payload hashes after SIGKILL/re-export and strict
pool scrub. Mirror, RAID5 and RAID6 XFS have also passed actual growth with protected metadata,
1025 MiB payload recovery and strict scrub.


## Live pool control and zoned growth

The VM daemon accepts `--control SOCKET` before a pool export mode. Create an
owned 0700 parent directory first. The same-user client reads live state without
reopening member devices:

```sh
taushora admin /private/lab/admin status
taushora admin /private/lab/admin extents data 0 32
```

Mutations require the exact catalog sequence returned by status. Supported
commands include `group-add`, `volume-create`, unexported `volume-grow`,
`move-start ... paused|running`, `move-pause`, `move-resume`, `move-cancel`,
`grow-export` and recovery `range-export`. For example,
`grow-export SEQUENCE data 16 30` durably appends 16 zones and creates a fresh
export 30 for just that tail. The original export keeps its fixed geometry.
An owned dm-linear table can then include both exports before filesystem resize.
Direct kernel UPDATE_SIZE remains unqualified because its zone table stays stale.
Baseline Btrfs also has a distinct cached-zone-count gap after a mounted dm
resize; its small-payload smoke tests do not qualify use of the appended region.
A separate Btrfs device-add test is a limited alternative, not closure of the
single-volume online-growth requirement.

A timeout can follow a successful HDD commit. The client sends once; reconcile
sequence, extents and active exports before retrying. If growth committed but
registration failed, use `range-export SEQUENCE data FIRST COUNT ID` instead of
allocating again. `--range FIRST COUNT` selects an initial view after restart.
Stable translated views still reject live growth and migration. See
[RFC 0019](rfcs/0019-live-pool-control.md) for the protocol and recovery boundaries,
and [VM evidence](vm-validation.md#live-pool-administration) for completed runs.


## Pool translation and shared XFS devices

`BlockVolume` can use a pool volume as its protected log/segment backing. A
volume lease excludes raw writes/resets and concurrent translation views. Other
pool volumes remain writable while translation performs GC. Stable translated
views pin their backing layout; close them before moving their header/data
zones, then complete or cancel any pending migration before reopening. The
existing fixed block/zone count and bounded RAM-map limits still apply.

```sh
taushora pool-volume-create metadata 5 A0 A1 --group B0 B1
taushora pool-block-create metadata 32 A0 A1 --group B0 B1
taushora pool-block-inspect metadata A0 A1 --group B0 B1
python3 tests/integration/pool-block-file.py /path/to/taushora
```

Pool block read/write/discard/GC/scrub commands follow the single-array block
commands, with `pool-` prefixes. Block LBAs always use 4096-byte units. The VM
daemon adds `--pool-block` and `--pool-xfs DATA METADATA`, plus their read-only
variants. Paired exports share one protected pool and separate volume leases.
Ordinary ext4/XFS pool volumes have passed overwrite, trim, restart, filesystem
check and GC on all three layouts in the baseline VM.
Read [RFC 0013](rfcs/0013-pool-block-and-shared-exports.md) for recovery, migration,
job ownership and frontend limits. Actual XFS pool-growth qualification is
recorded per completed layout in [VM validation](vm-validation.md).

## Linux host-managed members

The CLI accepts either labelled emulator files or Linux member block nodes for
native arrays, block translation and pools. Linux initialization is explicit:

```text
taushora linux-member-create --confirm-empty PATH
```

This writes labels only after verifying zero conventional space and empty
sequential zones. It requires a whole host-managed disk with a conventional
prefix, uniform usable sequential geometry, supported 512/4096-byte sectors,
and exclusive admission. It never resets an existing member to make it empty.
Metadata uses direct I/O with locked sector read/modify/write; data writes must
match the kernel write pointer. Failed mutations fence both views until reopen.
Read [RFC 0012](rfcs/0012-linux-zoned-members.md) for the format, reduced-capacity
zones, finite resource checks, initialization restrictions and error policy.

The dedicated VM harness creates its own memory-backed null_blk devices; it
never accepts existing device paths. The latest status and exact logs are in
[VM validation](vm-validation.md). This does not qualify actual HM-SMR hardware,
controller flush behavior or power loss. Production scalability and recovery
qualification remain required.

## Persistent file arrays and member maintenance

`file-create` exclusively creates a new regular file with two durable bootstrap
copies and a persistent UUID. Existing files are never truncated. Paths can be
reordered or renamed; assembly uses identities. The following unprivileged test
uses temporary files, separate CLI processes, all three layouts, replacement and
same-roster repair, and member loss after successful repair:

```sh
python3 tests/integration/file-array.py build/linux/x86_64/debug/taushora
```

Use the binary path for your configured output directory. For manual experiments:

```sh
xmake run taushora file-create /tmp/member-a
xmake run taushora file-create /tmp/member-b
xmake run taushora file-array-create mirror lab /tmp/member-a /tmp/member-b
xmake run taushora file-volume-create data conventional 2 /tmp/member-a /tmp/member-b
xmake run taushora file-inspect /tmp/member-b /tmp/member-a
xmake run taushora file-create /tmp/member-new
xmake run taushora file-replace 0 /tmp/member-new /tmp/member-b
xmake run taushora file-step /tmp/member-new /tmp/member-b
xmake run taushora file-resume /tmp/member-new /tmp/member-b
```

Inspection is read-only and reports health separately from write ownership.
`file-write ID LBA INPUT FILE...` accepts block-aligned input;
`file-read ID LBA BLOCKS FILE...` writes binary data to stdout. Engine blocks
default to 512 bytes. Arrays remain limited to a 192 KiB serialized checkpoint,
including metadata, logical data and logs. These files are not raw disk images
or production block devices.

Replacement persists an intent naming new UUIDs, copies verified preparations
in bounded steps and publishes the new membership only after all preparations
are durable. `file-repair` performs the same protocol without changing identities.
Both resume after process restart using the member files alone. Foreground writes
are frozen during this checkpoint operation; missing destinations keep it
read-only. The separate native-member rebuild described below restores zoned
data after this short checkpoint enrollment and allows interleaved foreground I/O.

## Native sequential stripe engine

`NativeArray` uses `ZonedDevice` for full-stripe data and a reserved conventional
area for mappings and replicated partial-stripe records. `MemoryZonedDevice`
injects faults into pointer persistence independently of data. `FileZonedDevice`
persists conventional metadata, pointer journals and physical data in one locked
member file. Both enforce sequential writes and retain stale bytes after reset;
logical generations and valid ranges prevent stale exposure.

The native striped export advertises 1 MiB requests. Contiguous reads from the
ublk queue can share a read of up to 2 MiB per member. Each disk reads its
contiguous shard run in parallel and the array checks every shard before
returning data. Paged RAID0 commits the new checksum pages, partial tail and zone
write pointer in one checkpoint. Data and CMR pages on the same device share a
verified preparation barrier before the final durable certificate. The striped
checksum index retains newly certified pages in its bounded decoded-page cache.
A read after a flush can therefore verify data without a second seek to those
CMR pages. Cold assembly and strict scrub still validate pages from disk.

For a contiguous Linux member write, the adapter checks the kernel zone write
pointer, remaining capacity and transient open/active slots once for the run.
One aligned direct write can span several kernel requests. An ambiguous write
fences the member until reopen. Verified preparation compares the entire run
against one aligned direct read before committing the root. The ordinary
device read/write API keeps its 2 MiB transfer limit.

A writable `--native` or `--xfs` striped export also accepts
`--native-write-cache` before the export mode. This advertises a volatile device
write cache. The first write admits the zone through its normal resource checks.
Subsequent contiguous writes to the open zone can accumulate up to 64 MiB,
bounded further by the stripe geometry. A full buffer, zone change, FUA, flush,
read, zone management request or orderly shutdown drains the run. FUA and flush
on the paired XFS metadata export also drain pending realtime data. A successful
barrier covers data, readback, checksum pages and the durable zone pointer.
Recovery after a daemon crash can discard ordinary writes following the last
barrier. This option uses daemon memory and is independent of P4801X writeback.
With `--native-write-cache --verify-on-read` on a paged RAID0 export, a
successful device persistence barrier is sufficient for complete data stripes.
The checksum tree, replicated partial tail, metadata readback and final durable
certificate use the same commit protocol. Readers and scrub validate stored
shards, including after a cold assembly. Silent media errors in these full
stripes can therefore surface only on later access. Mode selection is per
export and requires no format conversion. Rebuild and maintenance continue
their normal readback. An optional `--native-batch-mib` bounds coalescing in
this mode (default 64 MiB, up to 256 MiB across four disks and 64 MiB per
member). A full ordinary batch can be submitted in the background while the
next batch fills. This mode can hold two input buffers of the configured size,
in addition to transient per-member data. At most one commit is in flight per export. FUA, flush, reads,
zone management, zone changes and orderly shutdown wait for earlier commits.
A failed commit fences the write cache and is reported by the next barrier.

The default native export acknowledges each write after durable publication.
`tests/integration/native-stripe-ublk.sh CLI DAEMON` exercises flush, FUA,
daemon loss and verified recovery using four temporary VM file members.

Mirror, RAID5 and RAID6 can append small writes, seal full stripes, finish/reset
zones, reconstruct checksum erasures, scrub and repair a damaged band. Divergent
pointers trigger verified copy to a spare band and atomic remapping before reuse.
Named native volumes have durable, nonoverlapping extent lists. Pool growth uses
previously unexposed physical bands; volume growth appends extents without changing
existing addresses. The sector dispatcher connects these volumes to the optional
VM-only ublk transport. Its native mode completes an interrupted same-roster
metadata publication before export and can reclaim a stopped registration bearing
its native-server marker. It never takes over a live or quiesced device.

See [RFC 0003](rfcs/0003-native-stripe-placement.md),
[RFC 0004](rfcs/0004-replicated-partial-stripe-records.md) and
[RFC 0005](rfcs/0005-persistent-zoned-files.md). The 192 KiB checkpoint contains
mapping/checksum metadata and tail references. Full stripes and replicated tails
are outside it. Two reserved slots per zone provide bounded tail reclamation;
the mapping metadata still needs a scalable replacement. Admission checks require
the root to represent the entire advertised data capacity, not only current usage.
The `file-*` CLI operates the older checkpoint-only `Engine`; `native-*` commands
operate `NativeArray`. Experimental native schemas 1 and 2 are not auto-upgraded.
Checkpoint member replacement does **not** rebuild outboard native stripe data;
a native replacement protocol must copy that data before publishing membership.

```sh
xmake run taushora_tests native
python3 tests/integration/native-file.py build/linux/x86_64/debug/taushora
```

This runs native placement, fault and volume tests. The fault suite includes
16,480 crash/member-loss cases across append, remap, reset and finish, followed
by recovery and further writes. The separate-process test covers member files,
native data/tails, volume growth/reset and permitted member loss.

For a native mirror experiment, create two new files with 64 MiB physical zones:

```sh
xmake run taushora native-member-create /tmp/native-a 64 34
xmake run taushora native-member-create /tmp/native-b 64 34
xmake run taushora native-array-create mirror native-pool 32 /tmp/native-a /tmp/native-b
xmake run taushora native-volume-create data 32 /tmp/native-a /tmp/native-b
xmake run taushora native-inspect /tmp/native-b /tmp/native-a
```

In the designated QEMU VM, build with `--ublk_lab=y` and export an existing volume:

```sh
sudo ./build/linux/x86_64/debug/taushora_ublk_lab --disposable-vm 28 --native data /tmp/native-a /tmp/native-b
```

`tests/integration/native-filesystem.sh CLI DAEMON xfs|btrfs mirror|raid5|raid6`
creates its own scratch members, formats a filesystem, verifies data after an
unmounted daemon is killed, and grows a dm-linear view from 1 to 2 GiB during
fsync writes. This exposes more of a pre-existing native volume; it does not prove
live native pool growth or kernel request replay. XFS uses an ordinary guest
metadata file and the native array for its zoned realtime device. Actual results
and kernel profiles are recorded in [VM validation](vm-validation.md).

## Test organization

`tests/main.cpp` runs known CRC vectors, malformed/truncated frames, all relevant
erasure combinations, reordered/torn device persistence, per-event crash/error
injection, repeated HDD-only assembly, stale member and checksum failures,
generation reset and volume isolation, conventional overwrite/discard/destage,
logical growth and resumable jobs, bounded pressure, and Linux-sector conversion.
Seeded block histories compare against a separate array of expected logical
values; the oracle does not use the engine's recovery or mapping algorithms.

VM evidence is recorded separately in [vm-validation.md](vm-validation.md).
The original volatile platform tests and the later persistent-native tests have
different scopes. Neither is a physical HM-SMR or controller qualification.

## Conventional translation on native data zones

`BlockVolume` implements random 4096-byte I/O over a named native volume. It
persists versioned data and tombstones in sequential native zones, reconstructs
its map from member records, and copies live records before resetting a GC victim.
An optional disposable record cache now populates only after HDD durability; see
[RFC 0014](rfcs/0014-disposable-block-record-cache.md) for identity, invalidation,
corruption fallback and external-file setup. The separate `Engine` checkpoint-only
cache/destage demo is not in this path.
Read [RFC 0006](rfcs/0006-physical-block-translation.md) for the capacity reservation,
RAM bound and recovery protocol. [RFC 0015](rfcs/0015-incremental-block-gc.md)
describes incremental reclamation, copy-space reservation after restart, deferred
requests and the remaining native I/O/latency limits.

After creating an empty native volume with at least four zones:

```sh
xmake run taushora block-create data 16384 /tmp/member-a /tmp/member-b
xmake run taushora block-inspect data /tmp/member-a /tmp/member-b
xmake run taushora block-write data 0 /tmp/4096-byte-input /tmp/member-a /tmp/member-b
xmake run taushora block-read data 0 1 /tmp/member-a /tmp/member-b
xmake run taushora block-discard data 0 1 /tmp/member-a /tmp/member-b
xmake run taushora block-gc data /tmp/member-a /tmp/member-b
xmake run taushora block-scrub data /tmp/member-a /tmp/member-b
```

The requested capacity must fit the admitted native geometry; the example's
16,384 blocks require enough native zones for 64 MiB plus record/GC reserves.
`block-read` emits binary bytes. All `block-*` LBAs/counts use 4096-byte blocks;
native commands still use the array's physical block size. Formats v1–v3 admit individual requests up to 128 KiB. Format v4 advertises a stripe-aligned limit of up to 1 MiB. Creating a translated volume refuses nonempty native extents. Do not
issue raw native reset/write/growth commands on the underlying translated volume.

```sh
python3 tests/integration/block-file.py build/linux/x86_64/debug/taushora
# Only inside the marked disposable QEMU guest:
sudo ./taushora_ublk_lab --disposable-vm 29 --block data /tmp/member-a /tmp/member-b
sudo bash tests/integration/block-filesystem.sh ./taushora ./taushora_ublk_lab ext4 mirror
sudo bash tests/integration/block-filesystem.sh ./taushora ./taushora_ublk_lab xfs raid5
```

The filesystem scripts create their own separate members and require ID 29 to be
free; stop any manual export before running them. Both filesystem data and metadata
reside on the translated device. Current validation results are recorded in
[VM validation](vm-validation.md); physical HDD qualification remains separate.


## Persistent automatic pool balance

[RFC 0022](rfcs/0022-persistent-pool-balance.md) adds a deterministic,
capacity-weighted policy over whole-zone extents, persistent campaign scope,
epoch-checked pause/resume/cancel, and CLI/private-control commands. Starting an
actual campaign opts the pool directory into version 2 permanently. Active
translated views retain fixed extents while ordinary zoned volumes participate.
The policy minimizes assigned-zone imbalance; it does not balance physical
bytes or access temperature.

Initial optimized Clang and ASan/UBSan behavior/format checks pass 170 assertions,
including malformed scope rejection and 64 maximum-length volume names. The
separate-process file harness passes all three layouts with 4/9/36 independent
maximum-loss combinations and reordered discovery. Both kernels also pass the paired zoned/block ublk matrix, including paused
move/SIGKILL/reassembly and concurrent disjoint traffic. All eight sanitizer shards passed. The optimized RAID6 cancellation shard
received SIGSEGV once and passed on replay. See the [core analysis](vm-validation.md#persistent-automatic-pool-balance).
Historical evidence for earlier directory-v1 implementations remains separate.

## Native member replacement

Larger replacements retain the original physical zone prefix through enrollment,
rebuild, restart and subsequent growth. All three layouts passed all-slot
replacement and maximum-loss readback in a disposable VM. See the
[larger-member validation](vm-validation.md#larger-replacement-members).

The active-pool control prototype in [RFC 0021](rfcs/0021-live-pool-member-replacement.md)
adds planned healthy-member replacement, group inspection and epoch-checked
pause/resume. A compound-transaction guard protects translated append/map
publication and GC against roster transitions. Initial Clang sequential and
concurrent coverage passes 1,477 assertions, also under Clang ASan/UBSan. The
combined suite now passes 5,818 assertions with 324 durable-step restarts and
210 enrollment-fault scenarios; both extra cases also pass ASan/UBSan. A
deterministic-overlap case passes TSan (85 assertions). Both kernels pass
conventional-pool and paired zoned/block replacement in all three layouts, with
foreground mutation during enrollment and 4/9/36 independent maximum-loss
combinations. M3 still needs the other operational/performance gates in the table.

Native rebuilding now has its own durable lifecycle; generic `file-replace` is
still only a checkpoint operation. Create a new zoned member file matching the
array geometry, then enroll it with `native-replace SLOT NEWFILE CURRENT_FILES...`.
The failed old member may be absent. Subsequent commands include the new member
and surviving current members. `native-inspect` distinguishes pending checkpoint
handoff, physical rebuild progress, persisted pause, and restored redundancy.

```sh
xmake run taushora native-replace 0 /tmp/new-member /tmp/member-b
xmake run taushora native-pause /tmp/new-member /tmp/member-b
xmake run taushora native-inspect /tmp/new-member /tmp/member-b
xmake run taushora native-resume /tmp/new-member /tmp/member-b
xmake run taushora native-scrub /tmp/new-member /tmp/member-b
python3 tests/integration/native-rebuild-file.py build/linux/x86_64/debug/taushora
```

Enrollment alone does not restore the original failure budget. Pending targets
cannot serve normal reads for a zone until its verified completion is durable.
Foreground I/O can run between copy steps after the short checkpoint handoff.
The VM frontend advances unpaused jobs in the background; SIGUSR2 resumes a
persisted pause while an export is active. Complete the job before claiming full
redundancy. [RFC 0007](rfcs/0007-online-native-member-rebuild.md) records the protocol
and remaining limitations, including CMR/tail/report overhead outside the stripe
budget, synchronous foreground remapping, exact geometry matching, and absence
of cancellation/failed-target retargeting. Prefix/source/final stripe checks now
yield between bounded quanta. Read-only scan progress is discarded on reopen;
the CLI's `native-step` keeps running microsteps until a durable checkpoint changes
so separate invocations can advance past a long prefix.

Add `rebuild` as the fifth argument of `tests/integration/block-filesystem.sh` to
exercise filesystem fsync while a member is rebuilt. This uses newly created
member files in the marked QEMU guest and never initializes a physical drive.

## Protected zoned XFS metadata

The paired VM frontend exports a native zoned volume and a different translated
metadata volume from one shared `NativeArray`. Both use the array's member
redundancy. Per-volume capabilities prevent conflicting live views or raw
mutations from bypassing the translation map. Details and lifecycle limitations
are in [RFC 0008](rfcs/0008-shared-native-and-block-exports.md).

```sh
# Marked disposable enhanced-profile QEMU guest only; IDs 28 and 29 must be free.
sudo bash tests/integration/protected-xfs.sh ./taushora ./ublk mirror /path/to/mkfs.xfs /path/to/xfs_growfs
# Manual export of already-created/formatted volumes:
sudo ./ublk --disposable-vm 28 --xfs data metadata /tmp/member-a /tmp/member-b
# Degraded read-only recovery; mount XFS with ro,norecovery:
sudo ./ublk --disposable-vm 28 --xfs-read-only data metadata /tmp/member-b
```

The first device is zoned realtime storage and the second is conventional XFS
metadata. Repeat the harness with `raid5` and `raid6`. It covers partial startup
rollback, clean-unmount daemon death, absent-member rebuild during fsync, realtime
dm-linear growth and one maximal-loss read-only mount per layout. This closes
the separate metadata-loopfile limitation of the earlier native XFS experiment;
it does not add physical disk support or qualify filesystem power-cut recovery.
Validation evidence and exact scope are recorded in [VM validation](vm-validation.md).

## Restartable native scrub and relocation

Native maintenance persists completed-zone progress and pause state. Each step
checks or copies a bounded stripe quantum, yielding the array lock between
steps. Interrupted work on the current zone restarts from verified source data.
`native-job-start rebalance` moves bands within one redundancy group. The
separate pool move API in RFC 0010 moves whole logical zones between groups;
RFC 0022 adds an opt-in capacity-weighted policy. [RFC 0009](rfcs/0009-native-scrub-and-relocation-jobs.md)
describes promotion, cancellation, foreground interference and I/O budget scope.

```sh
xmake run taushora native-job-start scrub /tmp/member-a /tmp/member-b
xmake run taushora native-job-step /tmp/member-a /tmp/member-b
xmake run taushora native-job-pause /tmp/member-a /tmp/member-b
xmake run taushora native-job-resume /tmp/member-a /tmp/member-b
xmake run taushora native-job-start rebalance /tmp/member-a /tmp/member-b
xmake run taushora native-job-cancel /tmp/member-a /tmp/member-b
python3 tests/integration/native-maintenance-file.py build/linux/x86_64/debug/taushora
```

The CLI step runs until a durable zone checkpoint changes; the core microstep
remains bounded. `native-inspect` reports the maintenance kind, next zone and
pause. Member replacement preempts an active maintenance job only after the
replacement intent is durable, including when the old member is absent; an invalid
enrollment leaves the maintenance job intact. A paused job can be exported through
ublk and resumed with SIGUSR2 while filesystem I/O continues. Append `scrub` or `rebalance` as argument 6 to the
protected-XFS harness (after both XFS tool paths) to exercise maintenance during
fsync and dm-linear realtime growth. The default remains member rebuilding.

## Reclaiming-workload measurement

The optional `taushora_block_steady` xmake target and
[benchmark runner](../benchmarks/README.md) measure a finite regular-file
translation workload after logical-volume population, cache saturation and at
least four segment reclaims. Measurements include request latency, GC work,
resident memory, bounded index-cache occupancy and time/reclaim windows. Each
successful result also requires cache-free full-data verification, scrub and
member-only reassembly. All six regular-file profiles completed 3,000 measured operations each, including
2,250 writes, with a full cache-free readback after restart. WSL2 used a warm
host page cache and concurrent fault tests and VM activity. The frozen binary
and source hashes, RSS samples, GC counts and 500-operation windows accompany
the [measurements](evidence/block-steady-matrix.jsonl).

| Layout | Cache slots | IOPS | Write p99 (ms) | Maximum write (s) | Reclaims |
| --- | ---: | ---: | ---: | ---: | ---: |
| mirror | 0 | 9.27 | 146.8 | 4.38 | 11 |
| mirror | 64 | 9.27 | 145.3 | 4.65 | 11 |
| raid5 | 0 | 6.94 | 278.0 | 10.60 | 5 |
| raid5 | 64 | 7.37 | 217.7 | 9.81 | 5 |
| raid6 | 0 | 6.08 | 349.9 | 12.26 | 5 |
| raid6 | 64 | 6.08 | 413.3 | 12.41 | 5 |

The 12.41-second maximum includes foreground GC retries. A strict write latency bound and physical HM-SMR measurements remain open.

### Packed RAID5 regression measurements

On Debian 13 with four 4Kn memory-backed zoned devices, the same 96 MiB ext4
direct write (1 MiB, QD16, end fsync) read 451.68 MiB from the legacy members
and 155.46 MiB from the packed members. Member writes totaled 448.47 and
155.08 MiB respectively. The Linux null_blk counters reported zero independent
flushes in both runs. A separate deterministic 1.875 MiB aligned transaction
test with a shared per-drive flush domain counted 16 versus 4 explicit member
flushes, 16 versus 4 durable certificate writes, and 5 versus 2.5 MiB of
verified stripe data. The transaction test starts after zone admission.

The Debian VM test `tests/integration/packed-raid5-ublk.sh` writes an ext4 file
with direct I/O, issues fsync and a 4 KiB dsync overwrite, kills the export
process, reassembles from the same members and compares the whole file.
The VM measurements and the physical benchmark harness are available in the
[regression log](evidence/packed-raid5-vm.log) and
[workload archive](evidence/packed-raid5-workloads.tar.gz).
