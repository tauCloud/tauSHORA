# tauSHORA storage architecture

Status: initial proposal, 2026-11-20. This defines intended contracts and
implementation order; the on-disk format and API are not frozen.

## Scope and design choices

Build one single-host storage engine in C++20 with xmake. Debian 13 is the first
userspace platform. The [compatibility plan](compatibility.md) distinguishes
stock-kernel operation from the enhanced profile required by the native XFS
target. Networking code uses PACE.

Mirroring and RAID5 are equally high-priority native RAID deliverables. Btrfs
integration starts in the initial feasibility stage; XFS remains a primary
target on a user-managed upgraded kernel. Whole-zone logical volumes are the
accepted allocation model. External SSD/Optane devices are caches only: the HDD
array must contain all authoritative data, metadata, and recoverable log state.
The [durability specification](durability.md) defines the corresponding release
gates and deterministic in-memory failure simulator.

The three products share device discovery, allocation, redundant placement,
metadata transactions, recovery, checksums, and background scheduling. Their
logical write contracts differ and must remain explicit:

| Interface | Write contract | Owner of reclaim decisions |
| --- | --- | --- |
| Native zoned volume | Sequential writes within each zone, explicit zone reset | Filesystem or raw zoned client |
| Conventional block volume | Random logical block overwrite | tauSHORA translation layer |
| Native object/extent API | Append immutable records and publish object versions | tauSHORA object engine |

```mermaid
flowchart TB
    X[Zoned XFS / Btrfs / raw clients] --> Z[Zoned volume frontend]
    E[ext4 / conventional XFS / remote block clients] --> B[Conventional block frontend]
    B --> T[Random-write translation]
    A[Databases / future NFS, SMB and object gateways] --> O[Object and extent engine]
    T --> L[Shared segment services]
    O --> L
    Z --> P[Pool allocation and redundant placement]
    L --> P
    P --> D[HM-SMR HDD array including protected metadata]
    M[Metadata transactions, recovery and scheduling] --- P
    M --- L
```

No extent may be owned simultaneously by a mounted filesystem and the object
engine. Protocol gateways consume a defined interface; they do not bypass its
ownership rules. Cluster replication, multi-host active/active access, boot/root
volumes, snapshots, deduplication, and compression are outside the first release.

## Storage model

- **Device:** a stable identity, block geometry, zone descriptors, health, and
  capabilities. Discover SATA/SAS HM-SMR first. Reject drive-managed SMR as a
  native zoned member; reserve NVMe ZNS for later qualification.
- **Member:** a device enrolled with a pool UUID and generation. Discovery uses
  persistent identifiers, never `/dev/sdX` names as identity.
- **Redundancy group:** a fixed-width mirror or RAID5 group, with members in
  separate device failure domains. RAID6 is a subsequent extension.
- **Zone set:** physical zones that implement one redundant allocation unit.
- **Pool:** groups plus protected metadata and reserved repair capacity.
- **Volume:** a stable UUID, logical address space, immutable geometry, ownership
  mode, allocation extents, and protection policy.
- **Segment:** an append-only record container used by translation and object
  modes, with checksummed records, generations, and a recoverable index.

Use explicit sector, byte, zone, and device identifier types. Linux zone UAPI
sector units must not be confused with device logical block size. Initial
members have matching logical block size and zone size, compatible capacities,
and a tested maximum I/O size. Reject incompatible devices rather than silently
changing the exported geometry. A mirrored virtual zone's capacity is no larger
than the minimum mapped member capacity; parity geometry requires its own
validated mapping and capacity accounting. Zone length and writable capacity
are distinct. Exclude unusable tail fragments.

Report usable capacity after redundancy, metadata, repair spares, and reclaim
reserves. Never advertise reserve space as freely writable. For equal devices
of capacity C, idealized mirror and k+m parity capacities are n*C/2 and k*C;
actual advertised capacity is smaller. New protection layouts are selected per
group or volume, not changed implicitly for existing data.

## Native zoned RAID

### Mirror layout

The mirror path starts with two members. Each virtual zone maps to a zone on both
members, with identical logical offsets. Scale to multiple mirror groups by
distributing whole virtual zones across groups. This provides a RAID10-style
capacity and failure model, but is explicitly **zone-granular placement**, not
compatibility with an md RAID10 on-disk format or small-block stripe layout.
Two failed members of the same mirror lose availability even when other groups
are healthy.

A sequential stream within one virtual zone initially uses one mirror group's
bandwidth. Multiple active zones can use multiple groups. Fine-grained striping
is a separate performance decision, not an assumed benefit.

Mirror and RAID5 share the durability contract described below. A small mirror
prototype can exercise the common infrastructure first, but RAID5 design and
failure tests start in the same initial implementation phase; neither layout
waits for completion of all operations on the other.

Healthy writes complete only after the configured HDD protection policy is satisfied.
The first release uses durable completion: data and required recovery metadata
are persisted on the HDD array before success. Batching is allowed without weakening this
contract. Optional degraded writes require a recorded membership transition,
explicit policy, and clear reduced-protection reporting; fail closed by default.

Do not derive the virtual write pointer by simply taking the minimum or maximum
physical pointer. An error or power loss may advance one member only. Committed
transaction state determines the logical prefix; physical pointers are recovery
evidence. A damaged or divergent zone is reconstructed into fresh reserved zones
and remapped transactionally before normal writes resume. Never rewind a device
pointer or reset the only valid copy to make pointers match.

### Exposed contract

| Operation | Required behavior |
| --- | --- |
| Report zones | Stable virtual boundaries, types, capacities, conditions, and committed write pointers |
| Read | Return verified committed data, reconstructing from parity when necessary; define zero reads for unwritten logical ranges |
| Sequential write | Validate offset, alignment, capacity, and ordering; serialize conflicting operations per virtual zone |
| Zone append | Allocate one logical offset, protect the write through the selected layout, and return one virtual completion LBA |
| Open / close / finish | Apply virtual state transitions consistently with device resources and persistent state |
| Reset | Establish a new zone generation atomically; old data must never reappear after recovery |
| Flush / FUA | Persist all data and metadata required by the barrier across the relevant failure domains |
| Discard / write zeroes | Advertise only implemented semantics; partial discard is not an implicit zone reset |

HM-SMR need not supply a native append command. A zone owner can emulate append
with ordered writes at the selected offset. Do not independently append to two
members and assume they choose the same address. Physical management commands
such as firmware updates and vendor passthrough stay in the management plane;
“preserve interfaces” means a truthful virtual zoned block contract, not exposing
destructive member commands through the RAID device.

Calculate open/active-zone admission per physical device and placement group,
subtracting resources reserved for recovery, metadata, and background work.
Closing a zone does not necessarily release active-zone resources. Export limits
that remain valid under the supported failure policy; queue with bounded
backpressure or return the appropriate resource error when exhausted.

### RAID5 as an initial layout

RAID5 uses fixed-width k+1 groups (k >= 2) and must be qualified in the initial
native RAID release alongside mirroring. Its single-member-failure tolerance
must include metadata, partial-stripe logs, and mappings, not just sealed data
stripes. The initial redundancy service isolates encoding so the object engine
and block interfaces can share it. Conventional in-place parity updates are not
a viable default for sequential-write-required zones.

Evaluate append-only full-stripe segments with a partial-stripe redo log protected
on distinct HDD members. Persist payload, logical identity, and the recovery
commit on HDD before acknowledging an incomplete stripe. Reads must resolve that
committed log state until sealing. Seal, encode, and place the stripe before
committing the transition to its final mapping. Reclaim the log only after the
stripe and mapping are durable on HDD. SSD/Optane may cache these records but
cannot be the only durable log. Budget the log and enforce backpressure when full.

For a native zoned export, prove how arbitrary aligned small writes, flushes,
finish, reset, reads, and reported logical pointers map onto that physical log.
Padding must not consume unreported logical capacity. Validate virtual zone size
against kernel and filesystem geometry constraints: k times a physical zone is
not automatically a supported geometry. Parity cannot be enabled by merely
adding XOR to the mirror write path.

Before RAID5 release, specify its complete record format, stripe commit protocol,
degraded-read reconstruction, partial-write recovery, mapping memory cost, and
behavior beyond the single-failure budget. Failure injection must cover a crash
combined with one missing member. RAID6 and its two-failure behavior follow as a
separate extension; they are not prerequisites for initial RAID5 qualification.
RAID0 may be a clearly labelled benchmark mode, never the default protection.

## Logical volumes and partition-like allocation

Provide a native volume allocator with whole-zone extents. A user can dedicate
part of a pool to a filesystem and leave the rest unformatted or assigned to
other volume types. Do not require XFS to own the pool before allocation.

Native volumes have disjoint zone ownership and volume-relative zone reports.
Never allow a reset on one volume to touch another volume or pool metadata.
Logical volume maps live in replicated pool metadata. Use dm-linear where its
verified semantics fit; direct per-volume ublk exports remain an option.
The [platform constraints](compatibility.md) govern ordinary partition tables.

Conventional space is separately budgeted for pool metadata, XFS metadata,
translation logs, and optional conventional data volumes. A leading CMR region
belongs to the physical disk's failure domain; it is not an independent replica.
Pair each native XFS data volume with its own protected metadata allocation.
The metadata device must not depend on the XFS instance it is supporting, and its
durable backing must be on HDD. An external SSD-only XFS metadata device would
violate the cache-only requirement. If suitable HDD conventional space is absent,
defer that XFS configuration until an HDD-backed random-write metadata adapter is
qualified; continue early Btrfs work independently.

## Metadata and crash consistency

Array information, mappings, logs, checkpoints, and job state must be recoverable
from HDD members without the host configuration directory or external caches.
Use reserved CMR regions on distinct HDD members for the first metadata profile.
Design an append-only journal/checkpoint profile for disks without enough CMR;
qualify it independently with rotating bootstrap locations and crash-safe reset.
Reject unsupported geometry until that profile passes. External SSD storage is
never the fallback authority. See [HDD metadata and assembly](durability.md).

Separate three roles even when they share hardware: pool control metadata,
acknowledged-but-not-destaged user data, and filesystem metadata. Each must have
an explicit HDD redundancy and durability policy. Even mirrored external SSDs
cannot be the sole durable home of array information or acknowledged writes.

Persist versioned, checksummed superblocks with pool/member/volume UUIDs,
membership epochs, geometry, feature bits, and metadata locations. Use bounded
write-ahead logs and alternating checkpoints; encode fields explicitly rather
than serializing C++ object layouts. Keep bootstrap locations discoverable after
loss of the host configuration directory.

A typical mutation is:

1. Validate the current generation and reserve destination space and resources.
2. Persist recovery intent, including enough payload or surviving-copy evidence
   to recover from an interrupted overwrite or replica divergence.
3. Write data and checksums; issue the required persistence barriers.
4. Persist the mapping/state commit on the required metadata replicas.
5. Complete the request, then retire old space only after no reader references it.

The exact protocol differs for sequential writes, conventional overwrites, and
resets and must be specified before coding the disk format. Conventional mirror
writes need their own write-hole protection, including XFS metadata writes.

Recovery validates checksums and sequence numbers, replays only committed
transactions, reconciles physical zone reports, repairs incomplete operations,
and establishes ownership before exposing writes. Reset uses a new generation
and durable intent; replay cannot turn an old write into data in a reused zone.
A journaled reset with no completion may resolve to either pre-reset or reset
state, but never a mixture presented as consistent.

One host and one daemon own a pool. Use exclusive opens and host-level ownership
controls; metadata epochs alone do not fence another host. Do not automatically
assemble conflicting members by choosing the numerically largest generation.
Degraded membership and stale-member rejoining need a documented authority rule;
ambiguous recovery stops for operator selection. No multi-host failover claim is
made without an external fencing design.

CRC/checksum detection and replicas serve different roles. A mirror disagreement
without trusted checksum/version evidence is not permission to choose a copy
silently. Corruption beyond the protection policy yields an explicit I/O error.
Checksums should cover payload, logical identity, and generation to detect
misdirected writes as well as bit corruption.

## Expansion, replacement, rebuild, and scrub

Implement these as persistent jobs with progress, pause/resume, bounded I/O,
and restart recovery. A paused job does not abandon its allocation reservations.

| Feature | Initial policy | Later work |
| --- | --- | --- |
| Add capacity | Add complete mirror or RAID5 groups; retain old address mappings | Additional qualified group layouts |
| Grow a volume | Append zone extents after successful platform and filesystem tests | More frontend combinations |
| Replace a disk | Equal or larger compatible geometry; reconstruct into new zones | Heterogeneous capacity policies |
| Rebuild | Mirror copy or RAID5 reconstruction, including committed log state; verify before promotion | RAID6 reconstruction |
| Rebalance | Move whole virtual zones with stable logical addresses | Policy-based placement optimization |
| Scrub | Check payload, metadata, and RAID5 parity; repair only with authoritative evidence | RAID6 consistency checks |
| Shrink / change RAID width | Excluded from first release | Explicit evacuation and reshape protocols |

Growing the pool, exposing a larger device, and growing the filesystem are
separate transactions with separate status. No automatic restriping of existing
groups is required when adding capacity. Expanding a zoned filesystem remains
a qualification gate even if the underlying mapping grows successfully.

For rebuild of a busy zone, serialize writes to that zone while copying its
committed prefix, or implement a proven tail-catchup log. Start with bounded
per-zone quiescence and let unrelated zones continue. Publish the replacement
mapping only after verification and a durable commit. Rejoining stale members
are rebuild destinations, never immediately trusted read sources.

A spare is capacity within the correct failure domain and geometry, not just a
free byte count. Reserve independent space for rebuild and reclaim so background
jobs can progress near full capacity. If reconstruction cannot meet redundancy,
report degraded or unavailable state rather than marking the job complete.

Native zoned mode does not know which filesystem blocks are dead. It may copy a
zone's committed prefix during relocation, but may not perform filesystem-aware
compaction. The upper client releases data by reset; only translation/object
owners can use record liveness for garbage collection.

## Conventional block translation

The second product exports a normal random-write block device over protected
segments. Choose 4 KiB logical blocks initially unless device compatibility
requires a different explicit profile. Translate writes using an LBA-to-record
map, checksummed append records, a persistent transaction log, and checkpoints.

External SSD/Optane storage is an optional cache, never a permanent metadata or
log tier. Every journal record must reach protected HDD storage, or be superseded
by an equivalent durable HDD checkpoint before it is retired. HDD-only assembly
must succeed after removal of all external caches. The default policy also
preserves every successful write under such cache loss.

Cache modes have explicit completion contracts:

| Mode | Completion rule | Failure consequence |
| --- | --- | --- |
| Disposable read cache | Authoritative data remains on protected HDD storage | Cache loss only affects performance |
| Write-through or batched staging, default | Success after recoverable data and mapping/log state are protected on HDD | Cache loss cannot lose successful writes |
| Optional future volatile write-back | Ordinary completions are explicitly non-durable; flush/FUA must commit to HDD | Cache loss may lose writes since the last successful durability barrier; not enabled in the first release |
| HDD CMR buffering | Protected HDD CMR log may establish durability before final SMR placement | Shares HDD failure domains and bandwidth; limited capacity |

Optane means an ordinary supported persistent block device in this design; DAX
and persistent-memory programming are separate work. Validate persistence
behavior for each device, but cache power-loss protection does not change the
requirement that successful durability barriers reach the HDD array.

Destage writes sequential HDD segments, persists their HDD mappings, and then
retires cache records. Reads may use a validated cache copy of the latest
committed version. With default durable completion, acknowledged records still
awaiting final segment placement already have sufficient protected HDD log data
for recovery. Startup invalidates stale cache generations; a cache must never
overwrite newer HDD state.
Discard invalidates mappings transactionally; it does not reset zones containing
other live records. Write-zeroes must preserve the advertised zero-read contract.

GC copies live records, commits new mappings, waits for readers, then resets the
old zones. Budget hot/cold separation, cleaning bandwidth, emergency free zones,
and metadata space. Cache exhaustion triggers bounded backpressure; cache failure
never silently converts dirty data to a disposable read cache. Planned cache
removal drains pending work and commits the transition on HDD. Unexpected cache
loss recovers from HDD; only an explicitly selected future volatile policy may
lose unflushed writes. No cache record may be pinned forever as sole metadata.

Keep the mapping scalable. A flat 8-byte entry per 4 KiB block costs 2 GiB per
TiB of exported capacity, before indexes and replication. Use extent compression,
persistent multilevel mapping, and a bounded RAM cache; measure worst-case random
workloads before choosing the final format.

Benchmark sustained behavior after the fast tier fills, near-full GC, mixed
reads/writes, recovery, and concurrent rebuild. Burst SSD throughput is not an
HM-SMR throughput guarantee.

## Native object and extent engine

The third product calls the storage engine directly, bypassing ublk, filesystem
allocation, and random-write block translation. Reuse segment framing, recovery,
checksums, placement, and scheduling; keep object keys independent of block LBAs.

Proposed embedded API concepts are `put`, `get`, `read_range`, `delete`, `list`,
`append_extent`, `commit_manifest`, and `sync`. These are design vocabulary, not
existing C++ symbols. Expose opaque stable object/extent handles rather than
physical LBAs so compaction and rebuild do not break clients.

Begin with immutable extent writes and atomic publication of one object's
manifest. Add version checks for conditional replacement. A successful durable
commit survives restart; an unpublished extent is reclaimable. Large objects
span multiple segments, and small objects are packed into shared segments.
Define deletion, tombstone retention, listing consistency, and interrupted
uploads before publishing a stable API.

Future database clients may supply lifetime hints, ordered streams, and explicit
transaction boundaries. Do not promise arbitrary multi-object transactions,
POSIX semantics, S3 compatibility, or a distributed consensus system as a
consequence of having an object API. NFS and SMB gateways additionally need
directories, permissions, locks, leases, and protocol-specific recovery.

## Networking and PACE

PACE is the required networking dependency for tauSHORA-owned network code.
The local checkout reviewed for this plan is
`8c2a4c2b82807249074692662db4be7e36a1be0b` and declares version 0.6.0. Pin and test
the revision selected for integration rather than relying on a moving branch.
[PACE repository](https://github.com/TabNahida/PACE)

Use its modular targets: `pace_net` for custom TCP protocols, and appropriate
HTTP/TLS modules for management or object gateways. Storage uses a separate
completion-I/O abstraction over liburing. PACE's current io_uring backend is
socket readiness polling, not a disk-I/O engine or automatic zero-copy path.
[PACE backend contract](https://github.com/TabNahida/PACE/blob/8c2a4c2b82807249074692662db4be7e36a1be0b/docs/reference/io-backends.md)

Initial administration uses local IPC and a CLI. For remote block access,
qualify conventional volumes first. Consider existing Linux target stacks as
an interoperability path, with lifecycle orchestration in tauSHORA; their
kernel transports are not replaced by PACE. Any native tauSHORA target implements
its transport with PACE. Begin with one of iSCSI/TCP or NVMe/TCP after a protocol
cost comparison, rather than implementing both before storage recovery works.

Protocol work includes command parsing, negotiated limits, flush/FUA mapping,
task aborts, disconnect recovery, authentication, access control, bounded memory,
and standard initiator tests. One writable initiator owns a non-clustered
filesystem volume. Multi-initiator writes require reservations/fencing and a
compatible upper layer. TCP transport does not imply NVMe/RDMA support; PACE
capability work and RDMA libraries would need a separate decision.

Remote export of native zoned semantics is a later interoperability experiment:
do not assume an iSCSI LUN or NVMe-oF namespace automatically propagates every
local zoned operation. Reject unsupported commands and advertise actual limits.

## Runtime and management

Use a bounded per-zone ownership model and sharded queues, with explicit buffer
lifetimes across submission, cancellation, and completion. A coroutine timeout
does not undo a submitted disk write. Keep slow zone management ioctls away from
PACE's network reactors, and return completions through a bounded adapter.

Provide `taushorad` for ownership and job execution and `taushora` for inspection
and administration. Planned CLI areas are device, pool, volume, job, scrub,
cache, export, and diagnostics. Mutating operations validate device identity,
mounted/held state, ownership, and requested protection before execution.
Produce machine-readable output alongside readable summaries.

Monitor degraded groups, checksum errors, write-pointer divergence, free/dirty
space, journal pressure, per-device open/active zones, GC amplification, I/O
latency, rebuild progress, and stalled jobs. Keep diagnostic logging bounded.
Package a systemd service and udev rules only after the daemon recovery contract
is tested; daemon restart must never cause automatic reformatting or re-enrollment.
