# tauSHORA

**Shingled Host-managed Operations & Resource Administration**

tauSHORA is an experimental C++20 storage system for host-managed shingled magnetic
recording (HM-SMR) disks, built with xmake and targeting Debian 13 first.

The project will share one storage foundation across three interfaces:

1. **Zoned RAID volumes** that preserve logical zone semantics for zoned-aware
   applications and filesystems. Mirroring and RAID5 are both first-release
   priorities; Btrfs integration starts early alongside the XFS target.
2. **Conventional block volumes** that translate random writes into sequential
   storage. External SSD and Optane devices are optional caches; all authoritative
   data, metadata, and logs reside on the HDD array.
3. **A native object and extent API** for future databases, file gateways, and
   object services that access HM-SMR without a filesystem or block translation
   layer in the data path.

These are product goals, not qualified features. The repository includes the
native zoned array engine (`stripe_array`) on memory, regular-file and Linux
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
XFS growth test. Broader filesystem qualification, live member replacement controls, scalable
metadata and physical
hardware/production qualification remain outstanding.
See the [implementation status and build guide](docs/implementation.md) for exact
M0–M5 scope, commands, limitations, and outstanding release gates.
The native-array/pool block path now also supports an optional
[disposable external file cache](docs/rfcs/0014-disposable-block-record-cache.md)
whose loss cannot replace or invalidate HDD authority.
[Incremental GC](docs/rfcs/0015-incremental-block-gc.md) now yields between bounded
scan/copy steps and lets disjoint VM reads progress while writes await space.
[Protected paged maps](docs/rfcs/0017-native-owned-paged-block-maps.md) now integrate
with array/pool block volumes through native-owned HDD arenas and checkpoint roots.
The new format bounds map-cache and replay memory, supports metadata-page
replacement, and removes the old block-map capacity ceiling.
[Paged native checksum tables](docs/rfcs/0018-paged-native-checksums.md) keep
per-stripe checksums out of RAM and out of the native checkpoint; every array
(native format v8) uses them. [Live pool control](docs/rfcs/0019-live-pool-control.md) now adds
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

Durable array metadata and deterministic failure simulation are foundational
release requirements. Writes follow standard volatile-write-cache semantics: a
write may complete while its data is still in tauSHORA's bounded RAM write-back
state or in a drive cache, and FLUSH and FUA are the only durability points.
Everything a completed FLUSH or FUA covers is recoverable from the HDD members
alone; see the [durability contract](docs/durability.md). This is the result of
[RFC 0023](docs/rfcs/0023-write-back-journal-and-async-io.md) (stage S1), whose
status is in the [roadmap](docs/roadmap.md).

## Project plan

| Document | Purpose |
| --- | --- |
| [Architecture](docs/architecture.md) | Module layering, storage model, write and read paths, journal and checkpoints, jobs, locks, and the I/O engine |
| [Durability contract](docs/durability.md) | When data is durable, what failures do, and what scrub checks |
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
