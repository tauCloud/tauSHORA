# HDD durability and failure simulation

Status: initial design requirements, 2026-11-20. These are implementation and
release gates, not claims of completed validation. This specification applies
to native mirror and RAID5 volumes from their first implementation, and later
to block translation and the object engine.

## Safety contract

1. HDD members are the durable authority for array identity, membership, volume
   allocation, layout, data, logs, checkpoints, and resumable jobs. A new host
   must be able to assemble a supported healthy array using only its HDD members.
2. Writes follow standard volatile-write-cache semantics ([RFC 0023](rfcs/0023-write-back-journal-and-async-io.md)
   section 2). A write completes once its bytes are held by the members, possibly
   in a volatile drive cache, or by tauSHORA's bounded RAM write-back state. FLUSH
   and FUA are the only durability points: everything completed before a
   completed FLUSH, and every completed FUA write, is recovered from HDD members
   alone within the member-failure budget. Writes completed after the last FLUSH
   may be lost as a suffix per zone (see "Write-back contract" below).
3. A successful flush/FUA must persist its required data, mapping, and ordering
   dependencies on HDD. It is not satisfied by flushing an external cache.
4. No sole durable state may remain permanently on SSD/Optane. Caches must be
   drainable, removable, and reconstructible from HDD. Historical log bytes need
   not be retained forever: a committed HDD checkpoint may replace their state.
5. Recover acknowledged data within the specified fault model. Beyond it, detect
   uncertainty and stop or return explicit errors; never manufacture successful
   reads, silently select conflicting history, or repair from untrusted data.
6. Reclaim/reset may not destroy the last recoverable committed version. Metadata
   protection must be at least as strong as the advertised data protection.

## Write-back contract

Native zoned volumes (`stripe_array` and pool zoned volumes) give these
guarantees after power loss with up to `parity()` lost members, per logical zone
(RFC 0023 2.2):

- The recovered write pointer is at least the pointer after the last write that
  completed before the last completed FLUSH, and at most the largest pointer any
  completed or in-flight request would produce. It may fall inside a request, at
  a stripe boundary or at a tail boundary that is a multiple of the block size.
- Data below the recovered pointer is the data written there, in submission
  order, verified by stripe checksums, parity and tail CRCs. Each logical block is
  atomic. Unrecoverable data is an explicit error. Above it, reads return zeros.
- An append that completed is either wholly present, absent, or present as a
  prefix. Writes in different zones have no ordering guarantee before a FLUSH.
- Reset, finish, volume allocation and growth, index creation, jobs and
  membership changes are durable on completion. Open and close are volatile: an
  open zone comes back closed or empty.

Partial-stripe tails live in RAM until a FLUSH or FUA journals them, and reach
their tail slots only at checkpoints. A write's full stripes are staged in RAM
too: a write that is not FUA and changes no block map completes once its stripes
join its zone's batch (RFC 0023 5.2, S1-12b). A batch goes to the members'
volatile caches when it reaches its size (by default min(8 MiB per data member,
writeback_bytes / 16)), when its zone fills or drains, under write-back memory or
queue-depth pressure, by the staging timer once it heads its zone's queue (up to
about two `staging_interval`s of 50 ms after it opened with a commit thread; in
inline mode only when `tick()` runs), or when a FLUSH or FUA forces it. A FLUSH forces every batch holding a
request completed before it, in every zone of the array, waits for them, then
commits; it needs at most two such rounds per zone. A reset drops its zone's
staged batch with the data. A commit flushes each written flush domain once,
then writes the journal group with FUA (`replicas` writes). A 4 KiB write
without FLUSH issues no flush; a FLUSH costs at most one flush per data flush
domain plus `replicas` FUA writes, unless it becomes a checkpoint. A 5 s timer
(`tick()`) commits written state on its own, batches the staging timer wrote
included, so unflushed data rarely stays in RAM for more than a few seconds; that
is never promised. Starting a member replacement, rebuild or maintenance step, or
`close()`, writes every staged batch first.

Process death equals power loss for RAM state. If the process dies, or a failed
mutation poisons the array, completed but unflushed data is lost even though the
disks keep power. A poisoned array fails every later request, FLUSH included,
with EIO until reassembly; it never reports a successful FLUSH. Destroying an
array issues no I/O; `close()` is the clean shutdown, which commits and
checkpoints. Frontends advertise a volatile write cache and FUA.

Translated block volumes (`block_volume`, on an array or a pool) follow the same
write-back contract per 4 KiB block (RFC 0023 2.3): after power loss each block
holds the value of the last write or discard completed before the last completed
FLUSH, the value of a later completed one, or the value of one in flight, and
never another block's data or a torn block. Unflushed blocks have no ordering
guarantee. Creating a translated volume is durable on completion. GC never
resets a segment the durable map references: on a pool it flushes the pool first.

A pool commits its groups separately. A translated write whose data lies
outside group 0 writes the data with FUA in its group, then applies the map
change in group 0, which waits for the next FLUSH. A pool FLUSH commits data
groups 1..n, then the anchor group 0, whose block maps may reference their
records; since cross-group data is already durable before its map change
exists, committing the anchor last is defence in depth, and no test can tell
the two orders apart.

Dead-space rule: after a crash, records past the durable map's summary of a
segment are dead space, whatever group holds the segment by then (a pool move
may carry it into group 0). They are never replayed or read, and GC reclaims
them. Only a data group can commit records ahead of the map, and no completed
FLUSH covered them, so 2.3 allows the old values. On one array, and in group 0,
a record and its map change share one transaction (J3).

A pool migration or balance step flushes the source before the catalog freezes
it and the destination before the catalog points to it. Catalog commits flush
the catalog, so pool administration stays durable on completion. A failed group
flush or close poisons the pool: every later pool I/O fails with EIO until
reassembly. `close()` of a pool or array is the clean shutdown; destroying one,
or a block volume, issues no I/O.

The compile-time option `per_request_durability` (xmake
`--per_request_durability=y`, decision D8) makes every write FUA, so every
acknowledged write is durable on completion, and keeps on-commit stripe readback.
Nothing is staged in that build. It is experimental, gets no performance work
and has no runtime switch.

Mirrors tolerate one lost member per two-way group. RAID5 tolerates one lost member
per group, including a crash at any supported persistence boundary. Additional
unrecoverable sectors or corruption can exceed that budget. Multiple metadata
copies on the same HDD do not create independent member-failure protection.
The initial design assumes devices honor successful persistence barriers;
simulate dishonest barriers as an out-of-contract detection experiment, without
claiming software alone can guarantee data that the hardware never persisted.

## Array metadata on HDD

The first format RFC must describe byte layouts, checksums, update ordering,
validity rules, and recovery decisions for each record below.

| Record family | Required durable information |
| --- | --- |
| Bootstrap/superblock | Magic, format version, incompatible features, array/member UUIDs, device identity, geometry and metadata locations |
| Membership | Group membership, slot/role, layout version, epochs, committed transitions and stale/removed member status |
| Volume map | UUID, mode, logical geometry, ownership, extent map and allocation generation |
| Zone/stripe map | Physical placement, logical generation, committed prefix, stripe membership, checksum locations and pending log-backed data |
| Journal/checkpoint | Transaction identity, predecessor/sequence, record length/checksum, commit state, checkpoint roots and covered log range |
| Background jobs | Operation identity, source/destination generation, progress, reservations and publication state |

Reserve metadata and recovery capacity before advertising usable volume space.
CMR metadata regions on HDD members are the first profile. Disks without enough
CMR need a separately qualified append-only metadata profile: discoverable
rotating anchors, at least two checkpoint areas, and log-zone reclamation that
always leaves a recoverable root. Cache devices cannot supply missing HDD space.

Replicate bootstrap and recovery-critical records across independent HDD members.
For the initial one-member-failure policy, a committed redo payload and its map
must retain a complete recoverable copy after any one member is removed; two
independent copies are a lower bound, not a substitute for a full commit protocol.
Metadata placement, record generations, and degraded-mode rules must be specified
alongside the data layout. Reserve resources for repairing metadata itself.

Prefer explicit binary encodings and bounded lengths. Validate arithmetic,
addresses, format features, and checksums before allocating memory or issuing
I/O from an on-disk record. Unknown incompatible versions fail safely. Checksums
include logical identity and generation so a valid record at the wrong address
cannot be mistaken for the intended one.

## Assembly and recovery

Assembly begins read-only. Inspect independent bootstrap copies, identify pool
and member identities, validate geometry and format compatibility, and establish
the authoritative committed history before enabling writes. Device path changes
or cable reorder must not change member roles. Reject foreign or duplicate member
identities and quarantine stale members instead of automatically incorporating
them into reads or rebuild sources.

Do not use the largest generation number or a checksum-valid isolated record as
sufficient proof of authority. The M1 RFC must specify commit evidence, expected
participants, and the rules for interrupted membership transitions. If surviving
evidence cannot distinguish histories, refuse writable assembly and preserve
diagnostics for operator-directed recovery. Initial degraded writes are disabled
unless their authority and recovery rules have separately passed testing.

Select a consistent checkpoint and replay its valid committed log. Reconcile
each logical zone with the physical write pointers and pending intents. Resolve
or quarantine partial writes/resets before exposing the volume. Incomplete
transactions can leave orphan records; they must not publish a mixed mapping or
overwrite an unrelated committed version. Repeated recovery must be idempotent.

An offline inspector must report members, metadata copies, rejected records,
and recovery decisions without modifying disks. Repair writes are explicit and
preserve the original evidence where possible. Losing the host configuration or
external cache must not force array creation, formatting, or data initialization.

## Mirror and RAID5 transaction boundaries

The shared transaction protocol records intent, protects payload/recovery
evidence on HDD, publishes committed mappings, and retires obsolete records only
after readers and recovery no longer need them. Conventional HDD metadata
overwrites require journaling too; mirroring alone does not make an interrupted
overwrite atomic.

For RAID5, the protocol must distinguish log-backed committed partial stripes
from sealed parity stripes. A small write may complete from a replicated HDD
redo log before the final stripe fills. Its published state must identify which
bytes are authoritative and how they are recovered with any one member absent.
On sealing, persist data/parity/checksums, then the mapping transition, then retire
the redo log. A crash at each step must recover either the log-backed state or
the sealed state without losing an acknowledged update.

Parity consistency alone cannot identify the correct history or always locate
corruption. Use checksums and transaction versions; if reconstruction exceeds
the available redundancy, return an explicit error. Rebuild and scrub cannot
silently declare success while dropping unreadable ranges.

## External cache semantics

The default cache can accelerate reads, coalesce writes, and stage transfers.
Write completion still waits for recoverability on HDD. This can reduce random
work and improve batching, but does not promise SSD-only durable write latency.
Disk CMR regions may hold the protected redo log and later destage into SMR.

Every cached entry carries array/volume identity, logical generation, version,
and integrity information. On restart or reattachment, validate it against HDD
authority; invalidate stale or foreign entries. Dirty eviction may occur only
after the required HDD state is durable. Use bounded occupancy and age policies
for destage. If HDD destage is blocked or space is exhausted, apply backpressure
or fail pending operations; never discard the only recoverable payload.

If a future optional volatile write-back mode is introduced, ordinary completion
must explicitly mean accepted into a volatile cache. Flush/FUA and any explicit
durable acknowledgement still require HDD persistence. Cache loss may lose
unflushed writes in that mode, even if the SSD had power-loss protection. It is
excluded from the first release and cannot silently replace the default policy.

## Deterministic in-memory virtual devices

Implement a production-compatible device interface with an in-memory backend.
Tests must use the actual storage engine, metadata codec, and recovery code,
replacing only the device, clock, and scheduling adapters.

Each virtual HDD or cache has two distinct layers: durable media bytes and zone
state, plus volatile device-cache/pending-command state. The test harness owns
the media layer independently of the engine. A simulated power cut destroys the
engine, host queues, and volatile device state but retains the selected persisted
media image. Restart constructs a fresh engine from that image. RAM allocation
does not mean the simulated device is volatile; this separation models durability.

Parameterize sector size, zone length/capacity, conventional regions, open/active
limits, write caching, persistence behavior, and device identity. Include profiles
where payload persistence and observed pointer progress diverge after failure,
subject to the chosen device model. Do not implement a convenient simulator
whose writes always persist atomically or whose errors always leave state intact.

The scheduler can stop between submission, physical effects, persistence, and
completion. Test accepted writes with lost completions, late completions after
timeouts, torn sectors/records, and out-of-order persistence before a barrier.
Successful barriers enforce the modeled durability guarantees. Virtual time
keeps timeouts reproducible without real sleeps.

Support seeded random histories, exhaustive short traces around transactions,
and explicit scripted scenarios. A failure artifact records the seed, device
profile, operation/fault trace, completion history, and media snapshots. Minimize
failing traces and keep them as regression fixtures. An optional file-backed
snapshot adapter allows reproduction across actual test-process restarts.

## Required fault matrix

| Fault or interruption | Required observation |
| --- | --- |
| Process crash versus whole-system power cut | Distinct volatile-state loss; committed HDD state remains recoverable |
| Torn/reordered/dropped writes before persistence | No acceptance of partially valid metadata or mixed transaction state |
| Completed write with lost response; late completion | Recovery follows commit evidence; no duplicate append or stale-buffer use |
| One mirror member advances or resets alone | Preserve the committed prefix; rebuild/remap before normal writes resume |
| RAID5 data/parity partially written | Recover from protected HDD log or a fully committed stripe |
| Crash plus any one RAID5 member missing | Preserve all durable acknowledgements, including partial-stripe data |
| Bit flips, bad sectors, misdirected or stale reads | Detect using checksums/identity; repair within budget or return explicit errors |
| Missing/corrupted superblock or checkpoint copy | Assemble from valid independent evidence, or stop with diagnosis |
| All external caches disappear during any operation | Default mode recovers all acknowledged data from HDD alone |
| Stale cache or member reattached, disks reordered | Reject stale authority and preserve identity-based placement |
| Crash during checkpoint rotation, reset or GC | At least one recoverable root/version; no cross-volume data resurrection |
| Crash during rebuild, replace, grow or rebalance | Job resumes consistently; incomplete destination never becomes trusted |
| Journal full, spare exhaustion, zone limits | Bounded backpressure/errors; protected reserve prevents unsafe reclamation |
| Device timeout/offline, short I/O, flush failure | No false durable completion; dependent operations respect failed ordering |
| More failures than protection permits | Detect affected uncertainty and stop/error without invented repair |

Exercise faults on metadata paths as well as user data paths, with combinations
such as a crash during rebuild, cache disappearance during checkpoint rotation,
and a surviving-member read error during degraded RAID5 reconstruction.

## Independent oracle and release evidence

The oracle stores logical operation history, successful durability boundaries,
volume ownership, and expected zone generations. It must not use the engine's
mapping/recovery algorithm to decide correctness. Model ambiguous unacknowledged
operations as allowed outcomes while enforcing order and atomic publication.

After restart, compare reads, mappings exposed through the public contract,
write pointers, zone state, capacity, and job state against the oracle. Check
that no physical allocation is simultaneously owned by unrelated volumes and
that reset never exposes a previous generation. Repeat recovery and scrub to
verify that they do not alter valid data.

Before M2 release, both mirror and RAID5 must pass the common fault suite, their
layout-specific cases, and HDD-only assembly with empty host configuration and
all external caches absent. Btrfs and XFS workloads add end-to-end evidence.
Simulation explores schedules and fault boundaries; real disks and controlled
power-cut tests are still required for actual controller/firmware persistence
claims. No finite test campaign proves recovery from every possible corruption.
