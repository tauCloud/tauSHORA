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

These are product goals, not qualified features. The repository now includes a
bounded CMR storage laboratory with memory and persistent file adapters,
mirror/RAID5/experimental RAID6, crash recovery, resumable member replacement,
logical zoned volumes, and conventional block translation.
A native stripe engine supports sequential placement, replicated partial-stripe
logs, pointer-divergence recovery and isolated volume growth on memory and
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
[Paged native checksum tables](docs/rfcs/0018-paged-native-checksums.md) additionally
remove per-stripe checksum vectors from RAM and the native checkpoint in the new
opt-in format. [Live pool control](docs/rfcs/0019-live-pool-control.md) now adds
same-owner enrollment, migration controls and fixed-range tail exports without
closing the original device. Both kernel profiles pass its three-layout control
and crash-recovery matrix; mounted filesystem qualification is recorded in the
[VM results](docs/vm-validation.md#live-pool-administration).
[Persistent automatic balance](docs/rfcs/0022-persistent-pool-balance.md) adds
capacity-weighted whole-zone placement with durable pause/resume/cancel. It opts
the pool directory into version 2 and keeps active translated extents fixed.
Both kernel profiles pass its paired zoned/block traffic matrix; the sanitizer fault matrix passed. The original optimized failure and replay
are documented in [VM validation](docs/vm-validation.md#persistent-automatic-pool-balance).
Opt-in [checkpointed block recovery](docs/rfcs/0020-checkpointed-block-recovery.md)
adds protected segment summaries: clean block-layer recovery skips historical
records, and interrupted publication replays at most 32 records. Kernel and sanitizer results are recorded in the validation matrix. Live translated-volume growth
and sustained performance qualification remain open.

Durable array metadata and deterministic failure simulation are foundational
release requirements. The default completion policy persists recoverable data
and metadata to protected HDD storage before reporting success.

## Project plan

| Document | Purpose |
| --- | --- |
| [Architecture](docs/architecture.md) | Storage model, RAID, volumes, durability, translation, object API, and PACE integration |
| [Durability and failure testing](docs/durability.md) | HDD authority, array assembly, cache semantics, and in-memory fault simulation |
| [Platform compatibility](docs/compatibility.md) | Verified upstream constraints and required platform experiments |
| [Development roadmap](docs/roadmap.md) | Milestones, acceptance criteria, repository structure, and validation |
| [中文规划摘要](docs/overview.zh-CN.md) | Chinese companion to the English design |

Debian 13's default kernel and the enhanced kernel profile have different
capabilities. Native zoned XFS, logical volume growth, and ordinary GPT
partitioning must follow the [compatibility plan](docs/compatibility.md).

Documentation, source comments, identifiers, and command help default to English.
Chinese companion documents are supplementary; the English design is authoritative
when a translation has not yet caught up.

## License

See [LICENSE](LICENSE), the repository's existing GNU AGPL version 3 text.
