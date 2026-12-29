# tauSHORA

**Shingled Host-managed Operations & Resource Administration**

tauSHORA is an experimental C++20 storage system for host-managed shingled magnetic
recording (HM-SMR) disks, built with xmake and targeting Debian 13 first.

**S5 and S6** · [Offline checks, repair and growth](docs/shorafs-operations.md)
and [mounted maintenance](docs/shorafs-jobs.md) have passed software tests.
The [four-drive S6 comparison](docs/s6-hardware.md) completed **336 jobs
and 60 cold checks**. Each of the 112 cells has three verified runs.
With Optane, shoraFS met both the S1.5 rate and P99 targets in
[5 of 24 cells](docs/evidence/s6-hc620/comparison.zh-CN.md). Sequential
writes and [long waits at depth](docs/evidence/s6-hc620/tails.zh-CN.md)
remain open. The comparison uses a 32 GiB working set.

A [RAID10 follow-up](docs/s6-hc620-paths.md) measured 74.54 and
388.10 MiB/s before and after deferring zone CLOSE. FIFO admission
reduced the largest sequential read from 11.0 s to 110 ms with grouped
writes. These are single 4 GiB trials.

The [four-drive RAID10 fill](docs/s6-full-v9.md) reached **23.949 TiB**
of live data on native v9 with shoraFS Format 3, or 95% of usable capacity.
Including 767 syncs, the fill averaged 329.37 MiB/s. The final 90–95%
range averaged 229.01 MiB/s.

**[Four-drive HC620 measurements](docs/hc620-batch.md) and [S2 experiments](docs/hc620-cmr.md)
are recorded.** The write-back engine is implemented. The [completion queue
retest](docs/hc620-queue.md) reduced gaps over one second from 23 to one across
nine fills. Per-write p99 still exceeded a second. [Software fault injection](docs/hc620-power.md)
passed. Physical power-loss testing is still pending. Use disposable media for experiments.

1. **Native zoned RAID** is the main storage interface. Opt-in [v9](docs/native-v9.md)
   reached 51,628 logical zones on four sparse HC620-sized members across RAID0,
   RAID10, RAID5 and RAID6. New arrays default to v8. The VM lab exercises
   zoned Btrfs and XFS, including paired HDD-backed XFS metadata.
2. **Translated block volumes** support random overwrites and remain in maintenance.
3. **[shoraFS](docs/shorafs.md)** has an experimental low-level FUSE mount on
   native RAID over Linux HM-SMR members or file emulators. It supports nested directories, sparse
   files, CoW extents, idle and pressure-driven zone collection, and a
   read-only checker with [explicit offline repair](docs/shorafs-operations.md).
   [Format 3](docs/rfcs/0041-shorafs-format3.md) adds
   an on-disk extent tree, [persistent attributes](docs/shorafs-attributes.md)
   and explicit upgrade from format 2. See [moving a member set](docs/whole-array-portability.md)
   and [FUSE concurrency and read-ahead](docs/shorafs-frontend.md).
   [RAID partial-stripe staging](docs/rfcs/0040-raid-stripe-staging.md) is independent
   of file-level caching.
   The [mounted cache controls](docs/shorafs.md#cache-and-collection) let
   callers warm and pin files or ranges alongside automatic hot-page admission.
   An optional SSD tier stores verified clean copies. A separate
   [Optane staging area](docs/rfcs/0034-shorafs-t1.md) can absorb small
   overwrites before HDD publication. The [four-HC620 retest](docs/shorafs-optimized.md)
   measures opt-in append batching, page verification and sync delays.
   The [write pipeline study](docs/shorafs-capacity.md) compares three
   Optane capacities and tests sustained overwrites at 95% live space.
   The [95% soak](docs/shorafs-soak.md) measures long writes and burst
   syncs with incremental GC and 512 MiB of Optane staging.
   The [reserve retest](docs/shorafs-reserve.md) checks whether starting
   earlier and evacuating partially filled zones avoids synchronous GC.
   The [concurrent write test](docs/shorafs-concurrent.md) compares
   hot-page latency and bursts and adds four and eight writers.
   The [next two runs](docs/shorafs-admission.md) separate queueing,
   GC, writeback and sync timing under the same sustained workload.
   Writable mounts can
   [defer physical reset](docs/rfcs/0029-shorafs-deferred-reset.md) after
   durable release. [95% occupancy tests](docs/shorafs-schedule.md) track
   grouped resets, physical headroom, journal FUA and checkpoint latency.
   The [longer pressure study](docs/shorafs-pressure.md) traces stalls
   by member and evaluates optional adjacent flush merging.
   The [writeback retest](docs/shorafs-writeback.md) compares early
   payload submission with demand flushing at the same occupancy.
   The [NAS simulation](docs/shorafs-pacing.md) measures pointer and
   payload times and their overlap with physical reset dispatch.
   Network export and the object/extent API remain future work.

Ordinary writes can complete in volatile memory. A successful FLUSH or FUA
protects the covered data on HDD members. See the [durability contract](docs/durability.md).

## Storage laboratory

The repository includes the native zoned array engine (`stripe_array`) on memory, regular-file and Linux
HM-SMR members, with single, RAID0, mirror, RAID5, RAID6 and RAID10 layouts,
crash recovery and resumable member replacement, plus translated block volumes
on top of it. The engine supports sequential placement, partial-stripe tails
protected by a per-member metadata journal and replicated tail slots,
pointer-divergence recovery and isolated volume growth on memory and
persistent file-backed zoned devices. An experimental Linux adapter now provides
direct I/O and zone management for explicitly initialized, empty whole
host-managed devices with a conventional metadata prefix. Conventional translation now stores versioned
records on those native data zones and reclaims obsolete segments after durable
copying. An optional VM-only ublk transport exports both native zoned and ordinary
block volumes for filesystem validation. Paired exports place zoned XFS realtime
data and conventional metadata on the same protected array. Native members can now be rebuilt with
persistent pause/resume and verified per-zone promotion while foreground I/O
continues between bounded stripe-copy and verification steps. Native scrub and
intra-group relocation jobs also persist pause and completed-zone progress.
A bounded multi-group pool now provides stable volume growth and restartable
cross-group zone migration through the core and CLI. Conventional translation
also uses pool volumes, and paired VM exports share zoned data and protected
ordinary metadata through one pool session. Its VM zoned export defers
writes to a migrating source while other zones can continue. Mirror, RAID5 and
RAID6 have passed Btrfs growth onto an added group with offline enrollment;
all three layouts have also passed the corresponding protected paired-device
XFS growth test. Mounted shoraFS supports planned member replacement on
a healthy array. An unexpected loss still requires reassembly. Broader
filesystem and physical hardware qualification remain open.
See the [build guide](docs/implementation.md#build-and-run) and the
[roadmap](docs/roadmap.md) for commands and release gates. M0–M5 identify earlier experiments.
The native-array/pool block path now also supports an optional
[disposable translated-record cache](docs/rfcs/0014-disposable-block-record-cache.md)
whose loss cannot replace or invalidate HDD authority.
[Incremental GC](docs/rfcs/0015-incremental-block-gc.md) now yields between bounded
scan/copy steps and lets disjoint VM reads progress while writes await space.
[Protected paged maps](docs/rfcs/0017-native-owned-paged-block-maps.md) now integrate
with array/pool block volumes through native-owned HDD arenas and checkpoint roots.
The new format bounds map-cache and replay memory, supports metadata-page
replacement, and removes the old block-map capacity ceiling.
[Paged native checksum tables](docs/rfcs/0018-paged-native-checksums.md) keep
per-stripe checksums out of RAM and out of the native checkpoint; every array
(native formats v8 and v9) uses them. [Live pool control](docs/rfcs/0019-live-pool-control.md) now adds
same-owner enrollment, migration controls and fixed-range tail exports without
closing the original device. Both kernel profiles pass its three-layout control
and crash-recovery matrix; mounted filesystem qualification is recorded in the
[VM results](docs/vm-validation.md#live-pool-administration).
[Persistent automatic balance](docs/rfcs/0022-persistent-pool-balance.md) adds
capacity-weighted whole-zone placement with durable pause/resume/cancel, stored
in pool directory version 2, the only pool directory format. Active translated
extents stay fixed.
Both kernel profiles pass its paired zoned/block traffic matrix; the sanitizer fault matrix passed. The original optimized failure and replay
are documented in [VM validation](docs/vm-validation.md#persistent-automatic-pool-balance).
[Checkpointed block recovery](docs/rfcs/0020-checkpointed-block-recovery.md)
(translation format v3, the default; only the v4 packed format is opt-in) adds
protected segment summaries: clean block-layer recovery skips historical
records, and interrupted publication replays at most 32 records. Kernel and sanitizer results are recorded in the validation matrix. Live translated-volume growth
and sustained performance qualification remain open.

## Project plan

| Document | Purpose |
| --- | --- |
| [Architecture](docs/architecture.md) | Module layering, storage model, write and read paths, journal and checkpoints, jobs, locks, and the I/O engine |
| [Durability contract](docs/durability.md) | When data is durable, what failures do, and what scrub checks |
| [File cache API](docs/file-cache.md) | Hot reads, prefetch, pinning, version changes and memory limits |
| [Platform compatibility](docs/compatibility.md) | Verified upstream constraints and required platform experiments |
| [Development roadmap](docs/roadmap.md) | Stage status, pending acceptance runs, deferred work, and release gates |
| [中文规划摘要](docs/overview.zh-CN.md) | Chinese companion to the English design |

Debian 13's default kernel and the enhanced kernel profile have different
capabilities. Native zoned XFS, logical volume growth, and ordinary GPT
partitioning must follow the [compatibility plan](docs/compatibility.md).

Documentation, source comments, identifiers, and command help default to English.
Chinese companion documents are supplementary; the English design is authoritative
when a translation has not yet caught up.

## License

See [LICENSE](LICENSE), the repository's existing GNU AGPL version 3 text.
