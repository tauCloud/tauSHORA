# Development roadmap

**2026-12-27 · [Native RAID v9 full-drive support](#native-raid-v9).**
The [four-drive RAID10 test](s6-full-v9.md) reached 95% of the physical
array's usable capacity. The 23.949 TiB fill averaged 329.37 MiB/s,
including 767 syncs. The 90–95% range averaged 229.01 MiB/s. Qualification
of other layouts, sustained GC under pressure and physical power
interruption remain open.

[Native v9 and shoraFS format 3](native-v9.md) reached the last logical
zone on all four sparse HC620 geometries. All four also recovered
[51,628 simultaneously assigned bands](native-v9-capacity.md#complete-ownership-and-reset-replay).
A separate
[dense checksum test](native-v9-capacity.md#dense-checksum-index) reopened
and checked all 211,468,288 entries. The
[four-layout recovery tests](native-v9-dense-layouts.md#full-geometry-on-all-four-layouts)
validated every reachable page and sampled user data after an interrupted
checkpoint. Redundant layouts also recovered with missing members.
The prefix data in these simulations was generated on demand.

**2026-12-26 · S5 software operations and S6 comparison.**
[Offline checks, repairs and growth](shorafs-operations.md) and
[mounted jobs](shorafs-jobs.md) passed software tests. The
[four-drive campaign](s6-hardware.md) completed the [S6 matrix](s6-method.md)
with 60 verified groups and 336 timed jobs. Against the S1.5 controls,
T1 met the rate criterion in 12 of 24 cells, P99 in 10, and both in 5.
Native XFS and Btrfs each met eight of eight sequential rate targets.
The [three-run comparison](evidence/s6-hc620/comparison.zh-CN.md) uses
32 GiB per file. A [separate RAID10 diagnostic](s6-hc620-paths.md)
measured the time in zone CLOSE and the number of callbacks acquiring
the guard while an earlier arrival waited. The [two-guest handoff](whole-array-portability.md)
now covers v8 and v9. Physical recovery still needs on-site tests.
The [72 Linux zoned trials](s6-zoned-results.md) isolate close and
report counts and measure callback waits on four simulated members.

The earlier S1.5 raw layouts met their write targets in the extended runs. High-occupancy
fill latency remains a performance issue. S1.5-D requires a separate attended
power interruption before hardware qualification. The scale prototype does not change the v8 format.
[Implementation history](implementation.md) and [VM results](vm-validation.md) identify the versions
and environments behind earlier results.

## Stages

S0 completed the module, tooling and CI reorganisation. S1 delivered the write-back engine,
journal and asynchronous I/O specified by [RFC 0023](rfcs/0023-write-back-journal-and-async-io.md).
S1.5 brings its correctness, observability and hardware acceptance work together before S2.
S2 evaluates CMR and caching. S3–S5 build shoraFS in userspace. S6–S8 cover comparative
measurements, hardening and a kernel implementation. The earlier M0–M5 names identify historical
experiments. Conventional translation stays in maintenance and supports protected XFS metadata.

## S1: delivered increments

S1-1 to S1-16 and S1-19 are delivered on branch `s1`. Section 11 of RFC 0023 gives each increment's
scope, tests and acceptance; the "as delivered" notes in its sections 4–8 record deviations.

| # | Increment | State |
|---|---|---|
| S1-1 | Exception-free core error model and the freestanding core check | Delivered |
| S1-2 | Volatile device caches, FUA and power-cut policies in the simulator | Delivered |
| S1-3 | Timing model and exact I/O counters (`shora_native_model`) | Delivered |
| S1-4 | Journal format: codec, scan with resync, merge with proof of loss | Delivered |
| S1-5 | Journal runtime: rings, group commit, epochs, recovery reader | Delivered |
| S1-6 | Deferred publication for `paged_index` | Delivered |
| S1-7a–e | Native format v8, in-place zones and band allocator, journaled zone deltas and replay, tails only at checkpoints, journaled block-map deltas | Delivered |
| S1-8a1, S1-8a2 | Journaled band releases; the write-back contract for native arrays and D8 `per_request_durability` | Delivered |
| S1-8b | The write-back contract for pools and translated volumes | Delivered |
| S1-9 | `io/` queue interface: inline, thread and simulated queues | Delivered |
| S1-10 | io_uring queue backend | Delivered; null_blk VM run passed |
| S1-11 | Lock split, ranked locks and the commit thread | Delivered |
| S1-12a | Pipelined writes through per-zone tickets and admission budgets | Delivered |
| S1-12b | Write-back staging with the 50 ms staging timer; the lab write buffer removed | Delivered |
| S1-13 | Background recovery remap | Delivered |
| S1-14 | GF-table parity; documents the CRC-only rule for normal reads (in force since S1-8a) | Delivered |
| S1-15 | Parallel member reads without holding L4, `stripe_cache`, read-ahead, RAID10 copy choice | Delivered |
| S1-16 | Asynchronous ublk lab: one `volume_request` per tag | Delivered; VM acceptance passed |
| S1-19 | Documentation (this page, [architecture](architecture.md), [durability](durability.md)) | Delivered |

## S1: not done

| # | Item | State |
|---|---|---|
| S1-17 | Journal entries for job progress, so rebuild, maintenance and balance stop publishing checkpoints | Optional; not done |
| S1-18 | Stripe intents, so recovery can adopt verified stripes instead of remapping them | Optional; not done |
| S1-20 | Four-drive HC620 acceptance, tracked under [S1.5-C](#s1-20-hc620-acceptance) | Measurements complete, fill stalls remain |

The S1-10 and S1-16 VM acceptance runs passed on 2026-12-12 under QEMU (TCG): `linux-zoned.py
--require-uring` on null_blk, and `ublk-async.sh` on zoned Btrfs and zoned XFS with fsx, fsstress and
the killed daemon, plus the regression scripts. Logs and the environment are in
[VM validation](vm-validation.md#rfc-0023-acceptance-2026-12-12).

## S1.5 correctness and hardware acceptance

| Step | Exit condition | Evidence and remaining work |
|---|---|---|
| S1.5-A · Capacity and recovery | Every admitted redundant layout retains space for replacement after growth or index changes. Frontends honour persisted resource limits. Both orders of a FLUSH racing replacement preserve the completed data. | v8 budget, read-only `native-inspect` preflight, in-flight index reservations, native and pool export checks and isolated drain tests implemented. [Boundary tests](../tests/array/band_test.cpp), [replacement tests](../tests/array/concurrency_test.cpp), [export tests](../tests/array/ublk_tags_test.cpp), [Linux VM](vm-validation.md#s15-zone-limits-and-recovery). |
| S1.5-B · Four-drive rehearsal | Run raw zoned I/O, zoned Btrfs and zoned XFS on four members in each of RAID0, RAID10, RAID5 and RAID6. Verify reported length, writable capacity and the unwritable tail of three-data-shard RAID5. Use same-array metadata for XFS with the layout's protection. | [Device limits](../tests/integration/native-zone-limits.py) and the [12-case VM matrix](vm-validation.md#s15-four-drive-matrix) passed, including eight filesystem restarts after SIGKILL and six online replacements. [Pool migration, balance, translated GC and external-cache loss](vm-validation.md#s15-pool-and-block-recovery) passed with write-back enabled. [Small Btrfs volumes](vm-validation.md#btrfs-small-volume-retest) passed with DUP on Debian 6.12 and with opt-in finite limits on Backports 7.3.4. Default Backports RAID5 still stalls. Keep the loop-backed XFS control separate. |
| S1.5-C · S1-20 | Publish the matched hardware runs below with environment, inputs, raw output and repeatability. | [Media](hc620-media-ceiling.md) and [native raw](hc620-raw.md) short runs complete. All four median write rates met the targets on [retest](hc620-raw-retest.md). [XFS, Btrfs and dm-zoned controls](hc620-filesystems.md) complete. All 16 filesystem rate comparisons passed. [Translated RAID10 cache and GC](hc620-steady.md) measured. [Extended runs](hc620-batch.md) cover four raw layouts, Btrfs, three modes at two sizes, member latency and three online rebuilds. |
| S1.5-D · Recovery and scale | Record a real power interruption on a designated disposable array. Design and simulate the full-drive metadata layout before freezing the shoraFS format. | [RFC 0024](rfcs/0024-hc620-paged-recovery.md) and the [51,632-zone simulator](../benchmarks/hc620/fullscale.py) cover capacity, progress and recovery budgets. The [software rehearsal](hc620-power.md#software-fault-injection) passed 4,864 cases per build, including 1,784 advanced-pointer cases after FUA. The [attended power test](hc620-power.md#physical-interruption-run-sheet) remains open. S3 prototyping proceeds on emulators. |

The [v8 cross-version regression](evidence/s15-v8-upgrade.log) passed on seven arrays
created by `0959f6a`. The candidate completed replacement and recovered the original bytes
after a second member was removed following rebuild. The 940-zone mirror required 196,496
of 196,608 budgeted bytes. Additional indexes change the boundary.

The [S1.5-B timing model](../benchmarks/README.md#s15-b-publication-and-durability-accounting)
separates full checkpoints, journal transactions and logical groups. The VM run records actual
member queues, FLUSH/FUA waits, reopen time and foreground read p99 during rebuild. Use matched
physical runs to decide on S1-17 and S1-18. The guest uses software emulation and file members.

### S1-20 HC620 acceptance

On 2026-12-18 the [three-pass media measurements](hc620-media-ceiling.md)
gave median sequential writes / reads of **227.29 / 227.62 MiB/s** on one
member and **915.19 / 916.74 MiB/s** on four in parallel. These are raw
member rates over the selected empty zones. The [native raw measurements](hc620-raw.md)
used the same drives and three 32 GiB write/read pairs per layout. The table
shows medians from the [larger member write retest](hc620-raw-retest.md).
One RAID10 write fell just below 400 MiB/s. On December 21, all twelve
[64 GiB writes](hc620-batch.md) met their targets. Medians were 820.05,
413.31, 626.45 and 411.85 MiB/s in table order. The 48 GiB RAID10 Btrfs
runs reached 392.16 MiB/s write and 678.82 MiB/s read. Peak export RSS
was 1.76 GiB. The longer runs used the same drives without a new parallel
media reference.

On 2026-12-19, all 48 [filesystem write/read pairs](hc620-filesystems.md)
passed the sampled reassembly check. Native medians beat the faster matching
dm-zoned control by 32.5%–180.9% in the [short matrix](../benchmarks/results/s15-hc620-short.csv).
The [follow-up controls](hc620-dm-controls.md) cover both filesystems with
and without dm-cache plus cached 4 KiB random I/O at QD1 and QD32. Comparing
the previous native results against the faster uncached control gives 14/16.
Both previous RAID10 reads trailed the 502.65 MiB/s reference by about 8.5%.
The [RAID10-only retest](hc620-raid10.md) reached 688.215 MiB/s raw,
688.765 MiB/s on XFS and 670.089 MiB/s on Btrfs. Both filesystems now
beat that reference. The table below preserves the earlier four-layout run.
Track higher raw and Btrfs read p99, RAID0/10 write tails, sustained runs
after dm-zoned buffer saturation and Btrfs RSS under long loads.

The [translated RAID10 series](hc620-steady.md) covers three rotated rounds
with and without Optane and [volatile write batching](durability.md#experimental-ublk-cache-policy).
At 93.75% occupancy, batching improved QD1 short writes but sustained QD32
writes reached 417 IOPS against 433 uncached. All ten HDD-only sample checks
passed. In the [HC620 stall retest](hc620-stalls.md), the longest completion
gap across nine small GC windows fell from 10.257 s to 0.666 s. The timed
16 GiB pair saw no GC. Queued checkpoints reduced the worst fill gap from
11.783 s to 3.418 s, with 18 of the 21 gaps over 1.5 s in the last quarter.
The subsequent 4 KiB overwrite gap grew from 2.277 s to 3.155 s.
[Checkpoint timing](hc620-checkpoints.md) traced all 30 baseline gaps over
one second to overlapping publications. Readback and page writes dominated
the last fill. Checking fragmentation at commit boundaries reduced the longest
fill gap from 3.599 s to 0.997 s in one run. The subsequent 4 KiB overwrite
had six gaps over one second and reached 1,111 IOPS versus 2,063 at baseline.
The [combined validation](hc620-batch.md) kept compact overwrites in the
journal, read leaf pages in bounded physical order on reopen and dispatched
cache misses concurrently. In three rotated rounds, the active batching mode
reached 2,043 IOPS for 4 KiB overwrites, with a worst gap of 661 ms and a
median HDD-only reopen of 14.00 s. The previous single run took 111.37 s
to reopen. All nine GC windows stayed below one second between completions.
The last quarter of the 64 KiB fills still had 23 gaps over one second.
The [queue retest](hc620-queue.md) returned a completed head write before
retrying the remaining batch and triggered fragmented checkpoints earlier.
Nine fills had one gap over a second, down from 23. It lasted 1.118 s at
the final fio drain. The longest streaming gap was 690 ms. Throughput fell
1.4–1.7% and per-write p99 remained above one second. Flush completion
accounted for half the measured checkpoint I/O waits in the last quarter.
The [index placement replay](../benchmarks/README.md#checkpoint-placement) reduced
hot overwrite fragmentation. New standalone maps can opt into extra page
space. Confirm HC620 flush waits and 4 KiB outliers with and without the
reserve, and repeat the RAID0 read outlier before tuning that path.
Three online rebuilds on reinitialised members recorded foreground read p99
of 114–117 ms. Physical removal and power loss remain separate.

Use the [run sheet and fio templates](../benchmarks/hc620/README.md) for the
short sequential matrix. The preflight and sparse-file layout checks do not
count towards the hardware thresholds.

Use the same four drives for the member ceiling, tauSHORA and dm-zoned runs. Measure one drive,
then four in parallel, then each layout. Report efficiency against the same run's media ceiling
alongside the original absolute targets.

| Layout | Write target (MiB/s) | Write (MiB/s) | Read (MiB/s) | Write target met |
|---|---:|---:|---:|---|
| RAID0 | ≥ 800 | 834.407 | 856.635 | Yes |
| RAID10 | ≥ 400 | 408.793 | 457.922 | Yes |
| RAID5 | ≥ 550 | 630.311 | 666.802 | Yes |
| RAID6 | ≥ 400 | 413.831 | 460.218 | Yes |

1. Run at least three repetitions per case. The short filesystem test uses a 32 GiB file,
   1 MiB direct I/O at QD16 and a final fsync. Compare each zoned filesystem's sequential read
   and write rates with the matching dm-zoned baseline, targeting an improvement in both.
   Use the same request semantics for raw `fio --zonemode=zbd` runs. Measure random overwrite
   only on a layer supporting it.
2. Archive a sanitised fio job and summary, kernel and binary hashes, firmware, zone range,
   drive write-cache state, queue backend, layout and cache configuration. Reset or rotate
   baseline buffer state between groups. Separate application completion, final persistence
   and cache-drain times.
3. Repeat after caches fill and at 90–95% occupancy with reclamation active where supported.
   Report spread, sustained throughput, p99, write amplification, foreground latency during
   rebuild, peak memory and recovery time. State the size of the tested volume.

### Recovery and full-drive design

Before qualifying shoraFS on hardware, verify the last completed FLUSH and FUA, an advanced device write pointer, partial
stripes and HDD-only reassembly after a physical power cut. Keep process-kill and simulated cuts
as separate evidence. S7 extends this experiment across GC, rebuild and checkpoint rotation.

#### Native RAID v9

The v8 table caps one array at 1,024 logical zones. Its 192 KiB checkpoint
budget can reduce that further. [RFC 0024](rfcs/0024-hc620-paged-recovery.md)
and its simulator establish a design baseline. Acceptance requires the native
reader, writer and recovery code to handle 51,632 sequential zones per HC620,
with 51,628 logical zones in the four-band reserve profile.

[RFC 0042](rfcs/0042-native-map-pages.md) records the implemented format.
The [capacity report](native-v9-capacity.md) measures sparse cold opens,
the [integration report](native-v9.md) covers recovery and the filesystem,
and the [test log](evidence/native-v9.log) separates each validation environment.
The following results cover software acceptance.

- [x] **Array metadata.** Page the zone map, volume ownership and maintenance
  progress. Publish changed pages and allocator state through a small
  certified root. Scale checksum coverage and partial-tail allocation beyond
  v8. Budget all index overlays, active tails and recovery I/O. Reject
  insufficient reserves before mutation. Preserve v8 recovery and test
  version rejection and offline migration to a separate empty destination.
- [x] **Format 3 integration.** Exercise volume creation and growth, sparse
  and dense extents, sync, GC, remount and read-only checking above the old
  address limit. Verify file bytes and attributes after HDD-only recovery.
  Keep array and filesystem versions independently selectable and tested.
- [x] **Capacity regressions.** Run RAID0, RAID10, RAID5 and RAID6 against
  sparse full-geometry members. Cross the v8 checkpoint and 1,024-zone
  boundaries, exercise the last usable zone and reject the first invalid
  one. Verify data, tails and checksums after growth, checkpoint rotation,
  replay and replacement where supported. Report memory, CMR usage, cold
  recovery reads and time. Preserve the existing v8 regression suite.
- [x] **Fault injection.** Cut at page, log, root certification and reuse
  boundaries, including interrupted GC and rebuild. Inject torn or stale
  metadata, I/O errors, write-pointer drift, lost Optane and member loss
  within each layout's fault budget. Compare with an independent durability
  model after FLUSH, FUA and fsync. Require safe refusal when recovery is
  ambiguous. Check for double allocation and resurrection of freed data.
- [x] **Dense recovery.** Repeat the [RAID10 prototype](native-v9-dense.md)
  on [all four layouts](native-v9-dense-layouts.md#full-geometry-on-all-four-layouts)
  with 51,628 owners, 211,468,288 checksum keys, torn checkpoint recovery,
  read-only replay and final writable and cold opens.

The v9 reader still validates the entire map and all reachable radix pages
at assembly. The lazy recovery and process memory estimates in RFC 0024
remain design targets. Offline migration currently supports regular-file
members and a separate destination directory.

Report sparse full-geometry coverage, physically filled 95% HC620 workloads
and attended power cuts separately. Record actual usable capacity and
reserves at each layer. Keep the existing checkpoint timer policy pending
cold recovery measurements.

## Deferred until after S1-20

RFC 0023 records these for after the HC620 runs (section 13 and the "as delivered" notes):

- **Encode outside the zone lock.** A write encodes its stripes, computes shard CRCs and copies them
  into member runs while holding its zone's lock (39–107 µs per 64 KiB-unit stripe on one core since
  S1-14). Moving the encode out of the lock waits until S1-20 shows contention on a zone (5.2).
- **Non-blocking FUA and FLUSH in the ublk lab.** A FUA write or a FLUSH currently stalls its whole
  ublk queue while it commits. Such tags should complete once their target is durable while new tags
  start, and an eventfd signalled by the array should replace the 100 µs poll (7.5).
- **Measurements on HC620.** Quantify the queue stall and measure RAID10 read tails
  with concurrent streams and a missing member.
- **Array-wide overlay memory budget.** V9 divides at most 16,384 fresh dirty nodes
  among all radix indexes. Measure total memory including captures, replay,
  namespace and caches on densely populated volumes. V8 retains per-index quotas.
- **`zone_write_depth > 1`.** S1 keeps one write in flight per member band with large transfers;
  zone write plugging on newer kernels is to be measured first (open question 2).

Also open in RFC 0023 section 13: the default `logical_max_active` for unlimited devices (128), the
recovery read amplification of a large journal ring, the 30 s checkpoint timer that the RFC specifies
and the code does not implement, and the CLI flag for `accept_journal_loss`, which is not wired.

## S2 — CMR and file caching

- **CMR decision.** Prioritise [C2, C4 and C5](../benchmarks/cmr/README.md) for commit latency,
  shared-head interference and redundant writes. Repeat protected commits under mixed load.
  Consider CMR small-write staging only with commit p99 ≤ 20 ms and SMR throughput loss ≤ 15%.
  Otherwise keep CMR for metadata and the necessary journal. C1, C3 and C6 provide controls.
  The harness now gates the decision on [protected mixed commits](../benchmarks/cmr/README.md)
  at each selected width. [Three HC620 rounds](hc620-cmr.md) covered 486
  runs with verified WCE restoration. None of the protected mixes reached
  the prescribed rate. Keep metadata and essential logging only.
- **Clean reads.** The [C++ file cache](file-cache.md) already supports automatic second-touch
  promotion, explicit whole-file and range prefetch, pin and unpin in RAM. Measure cold scans,
  repeated hot sets, manual selection and a mixed workload with and without it. Track page hits,
  backing bytes, eviction, memory and p99. The [optional SSD/Optane tier](file-cache.md#optional-clean-tier)
  checks file identity, version and a trusted snapshot checksum. [Three file-cache rounds](hc620-file-cache.md)
  reduced hot-set backing reads by 55.3% with the optional tier versus
  automatic RAM alone. Hot p99 rose from 240 to 268 µs. Keep the tier opt-in. The HDD members remain the sole durable authority.

## S3 to S8

The [S3 prototype](shorafs.md) implements [format 2](rfcs/0026-shorafs-extents.md)
with nested directories, sparse files, 64-bit offsets, extent splitting and
coalescing, and atomic cross-directory replacement. Format 1 mounts read-only.
Four layouts passed FUSE crash and remount tests. Simulated mirror cuts cover
multi-zone writes, subtree moves, truncation, slot reuse and subsequent member
loss. The format remains experimental. Physical power testing, namespace memory
at large file counts and broader POSIX coverage remain open.

[S4](rfcs/0027-shorafs-gc.md) adds per-file and range cache controls.
[Batch GC](rfcs/0028-shorafs-batch-gc.md) adds shared publication,
idle maintenance, adaptive reserves and region-based write history. All four emulated layouts
passed the mounted cache-loss test and 95% occupancy regression. The
[batch GC retest](shorafs-gc.md) motivated [deferred physical reset](rfcs/0029-shorafs-deferred-reset.md).
The [paired 80 and 320 MiB runs](shorafs-reset.md) split write, sync and
reset costs. At 95% on the larger volume, uniform throughput improved
35% and write p99 fell 21%. Hot write p99 regressed. A small-volume sync
still stalled for 2.13 s. The [scheduling retest](shorafs-schedule.md)
compares grouped resets, adaptive physical headroom, range FUA and
earlier checkpoints at the same queue depth. Large-volume uniform
throughput improved 53% and write p99 fell 51%. Checkpoints shifted
to sync calls. The [640 MiB study](shorafs-pressure.md) adds competing
I/O, per-member phase timing and optional adjacent flush merging.
Second-scale stalls recurred even without the competing writer.
The [writeback retest](shorafs-writeback.md) separates the merge lock,
worker wait, kernel page writeback probes and host fsync. Early payload
submission still left 16 second-scale writes. Keep both options off by
default. The [NAS simulation](shorafs-pacing.md) measures member
pointer and payload writes against actual reset service intervals.
[Bounded reset pacing](rfcs/0033-shorafs-reset-pacing.md) can defer
groups of fully written bands even under finite zone limits.

**S4 hardware prototype.** The [Linux mount](shorafs.md#linux-hm-smr-and-optane)
opens native HM-SMR members directly. The [staging policy](rfcs/0034-shorafs-t1.md)
absorbs small overwrites, bypasses larger writes and extensions, and
drains dirty runs according to age, occupancy and previous publication
time. Successful sync requires HDD durability. The [RAID10 comparison](shorafs-tiers.md)
covers HDD alone, direct clean reads and added dirty staging, with
HDD-only reassembly. The [retest](shorafs-optimized.md) adds opt-in
append batching, bounded partial verification, dense writeback, 64 KiB
bypass for small staging budgets and separate sync drain and barrier
timing. The [write pipeline](rfcs/0035-shorafs-pipeline.md) groups
same-zone updates and packs scattered dirty runs. The [capacity study](shorafs-capacity.md)
compares 64 MiB through 4 GiB of staging and exercises GC at 95% live
space on a bounded logical volume. Keep the write modes opt-in.
The [incremental collector](rfcs/0036-shorafs-gc-slices.md) separates
victim reads from publication, yields between relocation groups and
schedules writeback against estimated drain time. The [95% soak](shorafs-soak.md)
includes repeated bursts with 512 MiB of Optane staging. Assistance
lowered the stall count but increased the longest write to 2.45 s.
The [reserve retest](shorafs-reserve.md) used earlier GC and a
conservative bound on writable source tails. It recorded no synchronous
fallback or one-second calls. [Grouped staging and concurrent writes](shorafs-concurrent.md)
improved serial hot-write p99 and burst throughput. With wider ranges
and four or eight writers, 170 writes and five syncs took at least a
second. All affected phases recorded relocation. [Admission and collection](rfcs/0039-shorafs-admission.md)
now use contiguous loan capacity and measured source read cost.
The [hardware follow-up](shorafs-admission.md) separates callback delay,
lock wait, collection, drain and barrier times. Its final concurrent run
had 18 writes over one second, all with eight writers, and no slow syncs.
Serial throughput regressed and the longest write took 3.23 s. Investigate
queueing before callback entry and compare identical initial fragmentation
before enabling these policies by default. The [full-volume fill](s6-full-v9.md)
uses one writer. A sustained, multi-writer GC test at that scale remains open.
The [four-layout recovery tests](evidence/s4-optimized.log) include Linux
null_blk and staged GC in simulation. Physical power testing remains open.

| Stage | First deliverable and acceptance |
|---|---|
| S3 · Minimal shoraFS | Specify transaction ordering between the array journal, CoW root publication and space reuse. With FUSE, create, append and overwrite a file, fsync it, rename atomically, fsync its directory, cut power in simulation, remount and verify bytes with a read-only checker. Cover stale-data resurrection, nested moves, large and sparse files, metadata exhaustion and member loss. |
| S4 · File caching and GC | Bind file IDs and versions to shoraFS transactions, expose selective caching to mounted clients, pack by temperature and apply backpressure. The [19 GiB worker study](s6-worker.md) checked every byte after cache loss at 95% logical occupancy. In the final eight simulated runs no write reached one second, but two FIFO syncs did. Full-drive hardware qualification remains open. |
| S5 · Operations | [Offline status and fsck](shorafs-operations.md) include explicit repair of derived metadata and interrupted-repair tests. [Growth](rfcs/0046-shorafs-growth.md) publishes data and metadata capacity together. [Media repair](rfcs/0043-native-repair.md) handles failed native replicas and bands. [Mounted tests](shorafs-jobs.md) passed on RAID10, RAID5 and RAID6 with scrub, member replacement, persisted pause, foreground writes and capacity changes. Planned replacement requires a healthy mount. An unexpected member loss requires reassembly. |
| S6 · Comparison | [S6 workload and evidence tooling](s6-method.md) defines 336 fio jobs across four layouts, shoraFS with and without Optane, native XFS/Btrfs and comparable raw workloads. Require three verified repetitions per cell. The [ordered Format 3 verifier](shorafs-verify.md) reads all live extents in physical order and compares reproducible file samples. The [FUSE rehearsal](s6-guest.md) and [XFS, Btrfs and raw rehearsal](s6-native.md) passed in QEMU. [Large-volume simulation](shorafs-v9-perf.md) measures placement and overwrite costs. The [95% pressure trace](s6-pressure.md) checks cache-free recovery after 96 small-volume GC windows. Keep those workloads separate from hardware results. Keep translated volumes in compatibility regressions. |
| S7 · Hardening | Complete the power-cut matrix, xfstests coverage, Debian packaging and operator recovery procedures. |
| S8 · Kernel | Port the shared C++ core and RAID with a kernel adapter. Require matching format vectors, crash outcomes and performance comparisons with FUSE. Keep the freestanding build check active throughout. |

Network exports and the object/extent API remain deferred. If a network frontend needs PACE,
start evaluation at 1.2.0. Disk queues and the file-cache API have no PACE dependency.

### Planned S4 extensions and S5 handoff

The following acceptance criteria retain the [durability contract](durability.md).
See the [integrated regression log](evidence/s4-integrated.log) for the
release, durability, sanitizer and mounted tests.

| Work | Evidence | Still open |
|---|---|---|
| Partial stripes | [Protected journal](rfcs/0040-raid-stripe-staging.md), [four-layout model and faults](raid-staging.md) | Physical Optane comparison. Equal sync intervals gave the same modeled HDD traffic. Keep off by default. |
| Format 3 | [Growth and restartable upgrade](rfcs/0041-shorafs-format3.md), [tree measurements](shorafs-tree.md), [attributes](shorafs-attributes.md), [bounded read-only access](shorafs-bounded.md) | Default stays at format 2. Writable namespace memory still grows with inode count. Bounded read-only access trades repeated scans for lower memory use. Growth requires a free suffix. Use [v9](native-v9.md) for volumes beyond the v8 limit. |
| Whole sets | [Two independent boots](whole-array-portability.md) across four layouts and both writable formats, including missing caches and conflicting sets | A physical transfer between two hosts and a real power interruption are separate tests. |
| Foreground I/O | [Dispatch and read-ahead](shorafs-frontend.md), [long sequential runs](shorafs-sequential.md), [20 GiB Format 2 pressure](shorafs-admission.md), [full-volume Format 3 fill](s6-full-v9.md) | Transactions still serialize. Isolate the effect of each staging tier and repeat concurrent GC on a physically filled array. |

1. **RAID partial stripes on Optane.** Add optional staging below shoraFS,
   distinct from its file cache. Combine short writes, bypass staging for
   full stripes and drain on age or space pressure. Keep uncommitted tails
   readable. FLUSH, FUA and filesystem sync must wait for all covered data
   and dependencies to be recoverable from HDD, including protected journal
   records for outstanding tails. Never require Optane for replay. Test
   removal, corruption, saturation and crashes around drain, journal commit
   and checkpoint rotation. Compare with RAM alone across all four layouts,
   including small writes, sync p99 and HDD bytes per logical byte.
2. **shoraFS format 3.** Specify a paged CoW extent tree with on-demand
   lookup, bounded memory, larger contiguous extents with partial verification
   and growable metadata space. Persist UID, GID, mode, atime, mtime and
   ctime per inode. Define creation, permission checks and timestamp policy
   through FUSE. Test chmod, chown, time changes, rename, GC, remount and
   crash recovery. Provide an explicit, restartable format 2 migration with
   documented defaults for missing attributes and no silent conversion.
   Keep format 1 read-only. Measure mount memory, recovery I/O and large
   sparse and dense file access. Full-drive claims also require the separate
   [native RAID v9 tests](#native-raid-v9).
3. **Whole-array portability.** After sync, clean unmount and exclusive
   release on the source, assemble all healthy HDD members in a fresh host
   environment with changed paths and order, no host state and no external
   cache. Verify read-only first, then write, sync, remount and compare
   contents and inode attributes. Cover all four layouts, reject foreign or
   duplicate members and test conflicting histories. Record simulated host
   changes and a two-machine physical transfer separately from pool migration
   and from power-loss tests.
4. **Foreground I/O and measurements.** Evaluate concurrent FUSE dispatch
   and bounded sequential read-ahead with ordering and memory tests. Compare
   long sequential reads and writes with the raw volume under matched
   conditions, separating cold and warm reads. Repeat the 95% concurrent
   overwrite soak and report throughput, p99, maximum latency, one-second
   stalls and GC activity. State the logical and physical capacity tested.

## Release gates

These requirements from the original plan still apply to any release, whatever the stage:

- **Durability.** Every acknowledged durable write survives within the advertised fault model, and
  unacknowledged writes never corrupt other data. A crash is injected at every persistence boundary
  and the result compared with an independent reference model. Hardware power-cut tests are required
  before durability claims for real disks; a clean daemon exit or a process kill does not emulate
  volatile device-cache loss.
- **Assembly.** HDD-only assembly with an empty host configuration and all external caches absent.
  Missing or corrupt metadata copies, foreign or duplicate members and divergent epochs are rejected
  or resolved by documented rules.
- **Layouts.** Mirror, RAID5 and RAID6 each pass crash plus member loss up to their budget,
  reconstruction, rebuild during foreground I/O, and scrub.
- **Filesystems.** Zoned Btrfs and zoned XFS (enhanced kernel) on native volumes; ext4 and XFS on
  translated volumes; growth through the qualified path in [compatibility.md](compatibility.md).
- **Tooling.** ASan/UBSan and ThreadSanitizer runs, fuzzing of on-media parsers, and privileged
  suites that refuse undesignated devices.

## Performance evaluation

Compare native single-disk access, tauSHORA layouts and translation against an appropriate
dm-zoned baseline, and record each layout separately. Do not compare redundant storage with
unprotected disks without stating the cost. Measure sequential streams across one and many zones,
random reads, small writes through translation, mixed I/O, tail latency, CPU per I/O, memory, write
amplification, recovery time and foreground latency during rebuild. Report logical and physical bytes,
cache size, warmup, run length, firmware and geometry, and include steady state after caches fill and
reclaim starts, not only initial ingestion.

## Documentation policy

English is the source language for design documents, RFCs, API documentation, comments, command
help and error identifiers. Chinese companions use `.zh-CN.md` and link back to the English
document, which is authoritative. On-disk format and recovery rule changes are recorded in versioned
specifications and test vectors.
