# Durability contract

This page describes the durability contract on branch `s1`, including the experimental shoraFS mount.
[RFC 0023](rfcs/0023-write-back-journal-and-async-io.md) section 2 is the normative statement; this
page restates it for users and adds what failures do. Simulation backs every claim here; real-disk
power-cut tests have not been run (see "Limits of the evidence").

The experimental [log session](rfcs/0047-durable-write-back-log.md#large-writes)
backs Format 3 mounts with `--write-log`. While [bound](shorafs-operations.md#write-log),
the array refuses ordinary assembly, including read-only and degraded
access. Session sync commits a complete prefix on every log leg. Recovery
requires the HDD base and the log. Loss of a single-device log can lose
acknowledged changes even on RAID6. A known current mirror survivor
permits read-only copy-out. Explicit drain commits the visible prefix
and installs it in verified HDD checkpoints. Each checkpoint records
the exact replay and required log anchors with its mappings.
A [budgeted step](rfcs/0047-durable-write-back-log.md#budgeted-drain-stage-4-subset)
can leave pages in the log. It commits any forward copies on every leg
before advancing the HDD replay point. Later syncs can commit while
the checkpoint is in flight. They keep the old reuse floor. After
verification, releasing the installed prefix preserves the newest
committed end, including those syncs. Keep the log until offline
detach verifies both banks. File and directory sync, O_SYNC and
O_DSYNC commit through the visible change on all legs. This includes
fdatasync. A clean unmount commits and stays bound, even
when `--drain-log` installs the whole prefix. After daemon loss, supply
the same legs in binding order, including for read-only replay.
The HDD durability and volatile staging rules below apply
to ordinary unbound arrays.

A WRITE can reference full pages appended directly to the array.
Before submitting a log group covering any new reference, finish
native writes and flush the array, including parity, protected tails,
checksums, generations and write pointers. This order also applies to
timer commits, superseded writes and sync on another file. A covered
sync or a group with no new dependency needs no member flush. A failed
or ambiguous barrier fences the writer. On restart, an append with no
committed reference remains unreachable. GC can reclaim it after replay.

During installation the sequencer can reserve native addresses after
the frozen pack. Reads see queued bytes in RAM. The worker releases
the verified prefix on every log leg at the current committed end
before submitting these appends. A sync covering the queue waits
for submission and the normal array barrier. A crash before that
group commits can lose the queued writes. An older acknowledged prefix
remains replayable even if only one floor update reached disk.

## Bound log space

Admission charges direct appends once, before submission, and reserves
the index edit for their spans. Holds include hidden versions until
installation. Inline writes reserve one append page per dirty page, three filesystem
slots for a new mapping or 25 for a rewrite, 25 per shrink or punch,
two per create and any new name parts. A replacement racing placement
needs its own rewrite reservation. Other replacements inherit the cost.

One eligible append stream can fill successive zones using the same
open, active and tail slots. Leave one empty zone and withhold the
ordinary extra GC reserve from new charges. A later increase in that
target cannot revoke a promise. Recovery and explicit drain can split
a frame at a zone end by committing its excess images on every log
leg before publishing the new HDD checkpoint.

The full Format 3 arena supplies slots. Admission uses a 65,536-key
limit on changed pairs, including AVL paths, rotations, proofs and links.
[Radix and copy bounds](rfcs/0047-durable-write-back-log.md#edit-bounds)
fund a minimum step before append. Larger batches split at frame
boundaries or carry excess images under the same recovery rules.
Recovery reconstructs these credits before accepting writes.

A [grouped overwrite](rfcs/0052-shorafs-grouped-installation.md)
can use 393,216 keys and 49,152 dirty file pages for one verified
checkpoint. Keep every log image until the entire range passes
verification. Ordinary close can abandon the group with its floor
unchanged. Commit the pending log first and discard the array instance.
A queued native dependency forces completion. On writable restart
verify any certified range ahead of the log floor before releasing it.

[Slot deltas](rfcs/0053-shorafs-slot-deltas.md) are part of that
same replicated checkpoint. The file root covers the dense base
and the suffix. Reserve separate space for a dense replacement
before appending. A fold preserves both anchors and the pack CRC.
Each slice writes and verifies unowned pages. Only the last
checkpoint switches the file root. Until then the previous root
owns every mapping, including during intervening data barriers.
Restart discards unfinished slices and replays the selected tree.
Neither image reuse nor zone reset relies on an SSD-only mapping.

The installer can keep a surviving extent in its old logical slot.
Unchanged AVL ancestors still participate in reachability, height
and allocation checks through the published root. A verified leaf
moving with a changed parent uses a fresh physical slot. All copies
are flushed and compared before certification. The old root and log
floor protect the same prefix as for any other installation.

Available bytes deduct the evacuation reserve and outstanding page
charges, including hidden references, from ordinary free data space.
Admission uses actual append space and can require collection first.
File slots are a separate limit.
On empty media with sufficient metadata and one page-aligned sequential
writer, allow up to three zones for a shrinking evacuation reserve
and less than one whole request at the end of the stream.

## Bound log verification

Bind, offline detach and an explicit `logged_session::audit()` on a
writable session check native replicas, stripes including parity and
all mapped filesystem data. Audit leaves pending log writes pending.

Offline [log repair](shorafs-operations.md#write-log) holds every writer
lease. It checks all native sources, both heads on each log leg, replay
and the mapped base data before writing. An incomplete pass or a missing
verified source stops repair. It never writes the log. The binding,
filesystem context and replay positions stay fixed.

The [repairing scrub](#repairing-metadata-copies) publishes native
checkpoints in the usual order. Its cursor is volatile. A retry checks
the whole array again. To complete a partial publication it requires a
complete bound predecessor and verifies the selected graph, including
sources for any remaining repairs. It restores a missing preparation in
the selected bank only after reconstruction matches every certified shard
checksum. It reads that preparation back before completing certificates.
Success requires a fresh assembly and verification under the leases.

Open checks the checkpoint and journal, rebuilds the native and
filesystem allocators, validates ownership, counts, extent trees,
proof chains, zone generations and address bounds, and verifies the
protected log on each supplied leg. Replay checks base bytes needed
by partial updates. Recovery still reads metadata proportional to the
graph and log bytes proportional to the backlog.

For a [bound log commit](rfcs/0047-durable-write-back-log.md#why-both-heads-are-written),
persist the entire body on every leg before publishing its end. A single
range FUA can cover a complete body. Multiple ranges require a flush.
The writer may submit sealed ranges of an independent prefix early.
No range containing a native reference can precede its array barrier.
Unpublished bytes beyond the elected end are ignored.
A 512-byte log alternates banks. One 1024-byte FUA publishes two
separately checked sectors. A 4096-byte log writes A everywhere before
B. Sync waits for all head writes on every leg. New inline writes can
join the next group during that wait. Failure fences both groups.

This assumes honest persistence, stable exclusive media and independent
failure units at the bound alignment. A torn publication leaves the prior
bank intact. Either new record certifies the complete body. Losing both
new sectors on all available copies can hide a success. A silently
dropped write can first surface at replay or when reading an image.
Damage within the elected chain fails assembly. Never shorten it.

The validated name index, free-word summaries and subtree allocation
counts are volatile. During installation the visible log edits hide
every changed base name and inode. A brief index switch can precede
HDD publication. Reads keep the old certified roots and allocation
counts until verification and retirement. Rebuild these indexes on
restart. No in-memory switch authorizes log reuse.

Each drain batch publishes its mappings and exact log dependencies
together. The native checkpoint flushes and compares every new index,
map and tail page on every member before certification. Each certificate
contains the whole root or identifies prepared shards. Drain checks all
certificates and any preparations, context, counts, changed slot pairs,
inode links, changed tree paths, checksums and placement. It reads all
shards sealed by the pack and all copies of its new tail, checking
the inline pack including EOF padding. Direct mappings use their
recorded CRC states and verified locations without copying the data
or reading it back at installation. Only then can the two log head phases
release space. A writable restart with a lagging floor repeats the
last pack check and completes the checkpoint before releasing it.
Before filling missing certificates it also checks the complete bound
predecessor and the selected root's metadata replicas.
An interrupted append can also require native remap of the committed
part of its band before the next drain.

Damage to older file bytes or their checksum proofs can first surface
on a verified read, a partial overwrite or an extent split. Native reads
can reconstruct a bad shard. A bad redundant metadata or tail copy,
unread mirror, parity or unreferenced file data in a live stripe may
only be detected by a full audit or detach while still referenced.
Superseded data need never be read. A failed verification fences the
session. Keep the log and reassemble.

Unchanged ranges retain their previous durable mappings and checksums.
An edit can discard a range only after a durable replacement, shrink
or removal covers it. Reads never substitute old HDD bytes for missing
log data. Under the device assumptions below, deferring a scrub cannot
lose an acknowledged change on a crash. Independent damage beyond
the redundancy budget can still make data unrecoverable.

## Principles

1. HDD members are the durable authority for array identity, membership, volume allocation, layout,
   data, the journal, checkpoints and resumable jobs. A new host assembles a healthy array from its
   HDD members alone.
2. Writes follow standard volatile-write-cache semantics. FLUSH and FUA are the only durability
   points.
3. A successful FLUSH or FUA persists its data, mappings and ordering dependencies on HDD members. It
   is never satisfied by an external cache.
4. No durable state lives only on SSD or Optane. The record cache holds copies of completed
   translated records, populated when their mapping is published. It is never authoritative. Each
   entry is keyed by a fresh attachment UUID per `set_cache` plus the record's sequence and CRC, so
   nothing in it survives a reassembly, and it can be removed at any time. Journal bytes need not be kept forever: a durable
   checkpoint replaces them.
5. Within the fault model, recovered data is data that was written. Beyond it, tauSHORA returns an
   explicit error or refuses to assemble. It never manufactures data or silently picks one of two
   conflicting histories.
6. A reset or reclaim never destroys the last recoverable committed version (invariant B1). Metadata
   is protected at least as strongly as data.
7. The optional [file cache](file-cache.md) holds clean copies in RAM and optionally on SSD.
   Pinning controls eviction only. It never acknowledges writes or satisfies a persistence barrier.
   Dropping every page and pin requires no recovery step.
8. [shoraFS GC](rfcs/0028-shorafs-batch-gc.md) verifies live data and
   publishes each new mapping with its append. After a zero-reference
   check, a group of logical releases can share a durable commit with the
   pending mapping changes. Physical reclamation follows that commit.
   This ordering also covers unlinks and wholly dead zones.
   [Deferred reset](rfcs/0029-shorafs-deferred-reset.md) pins released
   bands across member I/O. A worker failure requires reassembly. Flush
   can acknowledge a new generation before its predecessor is erased.
   With [grouped resets](rfcs/0030-shorafs-scheduling.md) all claims
   survive through the last member completion. Journal range FUA follows
   the dirty data barrier and never advances a whole-file flush mark.
   A checkpoint can share a flush with data on the same file before
   verification and certification.
   [Adjacent barrier merging](rfcs/0031-shorafs-adjacent-flush.md) requires
   a successful whole-file flush issued after the last completed write.
   A late completion of an earlier flush cannot cover subsequent writes.
   [Early writeback](rfcs/0032-shorafs-writeback.md) may start payload
   I/O sooner. It grants no flush coverage. Submission failure fences
   the handle and a full hint queue leaves the bytes for fsync.
9. Optional [shoraFS staging](rfcs/0034-shorafs-t1.md) holds volatile
   overwrites separately from the clean record cache. File and directory
   fsync, O_SYNC, O_DSYNC and clean unmount drain the staging map before
   flushing the HDD array. Failed drains cannot acknowledge durability.
   The only index of dirty pages is in process memory. An interrupted
   mount loses unpublished pages even if the Optane file remains intact.
   A [shoraFS range operation](shorafs-posix.md#publication-and-recovery)
   on an O_SYNC or O_DSYNC destination also waits for the HDD barrier.
   A short copy covers only the bytes reported by that call.

## Terms

- **Completed**: the request's completion has been reported with success. Its bytes are then held by
  the members (possibly in a volatile drive cache) or by tauSHORA's bounded RAM write-back state.
  A shoraFS write can also complete into its optional bounded T1 area.
  Frontends acknowledge only completed requests.
- **Durable**: recoverable after power loss from the HDD members alone, with up to `parity()` members
  lost.
- **FLUSH**: completes only after every request that completed before the FLUSH was submitted is
  durable, in every volume of the array.
- **FUA write**: completes only after the write itself is durable. The implementation also makes every
  request completed before it durable.

## When data is durable

### Native zoned volumes

This covers `stripe_array` volumes and pool zoned volumes (RFC 0023 2.2). After power loss with up to
`parity()` lost members, per logical zone:

- **Write pointer.** The recovered pointer is at least the pointer after the last write that completed
  before the last completed FLUSH, and at most the largest pointer any completed or in-flight request
  would produce. It may fall inside a request, at a stripe boundary or at a tail boundary that is a
  multiple of the block size.
- **Lost suffix.** Writes completed after the last FLUSH may be lost, as a suffix of the zone.
- **Data below the pointer** is the data written there, in submission order, verified by shard CRCs,
  parity and tail CRCs. Each logical block (512 B or 4 KiB) is atomic. Data that cannot be recovered is
  an explicit error. Reads at or above the pointer return zeros; stale physical bytes are never
  exposed.
- **Appends.** An append that completed at LBA `L` with `n` blocks is afterwards wholly present,
  absent, or present as a prefix `[L, pointer)`.
- **Requests that never completed** may be partly visible, as a prefix, but never beyond their own
  range and never out of order within a zone.
- **Reset and finish** are durable on completion. A completed reset never comes back, and no
  old-generation data is ever readable.
- **Open and close** are volatile. A zone that was open comes back closed (pointer above zero) or
  empty; a full zone stays full.
- **Administration**: volume allocation and growth, index creation, job state and membership changes
  are durable on completion; each publishes a checkpoint.
- Unflushed writes in different zones have no ordering guarantee.

### Where a completed write waits

Before a FLUSH, a completed write's bytes can be in three places:

1. **The RAM tail.** Bytes after the zone's last full stripe stay in RAM. A commit carries them in the
   journal, and the next checkpoint writes them to a tail slot. Partial stripes never reach SMR.
2. **A staged batch.** A write that is not FUA and changes no block map completes once its full
   stripes are copied into its zone's open batch in RAM (RFC 0023 5.2, S1-12b). A batch goes to the
   members when it reaches `zone_batch_bytes` (default `min(8 MiB × data members,
   writeback_bytes / 16)`, at most 1,024 stripes), when its zone fills or drains, under write-back
   memory or queue-depth pressure, when a FLUSH or FUA forces it, or by the staging timer.
3. **The members' volatile caches.** Writes that are not staged and not FUA (writes that change a
   block map, and writes with staging off) complete once their member writes complete, before any
   member flush. A FUA write completes only after its commit.

Two timers and two size limits bound how long this usually lasts. None of them is a promise:

- **Staging timer** (`staging_interval`, 50 ms). A batch that has waited this long is written once it
  heads its zone's queue. With a commit thread that takes up to about two intervals. In inline mode the
  timer runs when the owner calls `tick()`; the ublk lab calls it about every 100 ms. Batches are also
  written when they fill or under memory pressure (above).
- **Spontaneous commit** (`commit_interval`, 5 s). Once a completed request has waited this long, a
  commit makes the installed state durable. It forces no batch: data still in a staged batch waits for
  the staging timer first. In inline mode the timer runs from `tick()`.
- **Pending journal state.** The pressure estimate counts live tail patches, pending shard
  checksums and one record per distinct pending index key. A seal retires its patch.
  Context patches and framing are checked separately when packing the transaction.
  In threaded mode the soft trigger is `commit_soft_bytes` (256 KiB). At
  `commit_hard_bytes` (4 MiB by default), native data write admission waits for a commit.
  Writable shoraFS Format 3 and 4 mounts on file members use 8 MiB
  when the journal region per member is at least 16 MiB.
  In inline mode the waiting thread runs it. Index-only edits retain their overlay limits.

A commit flushes each data flush domain written since the last commit once, then writes the journal
group to `parity() + 1` members with FUA. So a 4 KiB write without FLUSH issues no member flush. A
FLUSH forces every batch holding a request completed before it, in every zone of the array, waits for
those writes, then commits; it repeats until its target is durable, at most two rounds per zone
(RFC 0023 4.4). A FLUSH with nothing pending issues no I/O. A commit becomes a checkpoint instead when
a ring is half full, the transaction does not fit, or an index overlay is due.

The checkpoint store sends each member's adjacent journal copies in
pieces of at most 2 MiB. One round issues one FUA per participating
member in parallel. All must finish before the next round starts.
Each round waits for its slowest member. There is no separate FLUSH
between rounds. A device emulating FUA with a flush still pays for it
per piece. Unordered pieces on one member could persist the end before the prefix.
Any failed piece poisons the store. The group encoding, per-member LSN
chain and acknowledgement point are unchanged.

Ordinary device transfers have the same 2 MiB limit on emulated and
Linux members. Replay, scrub, auxiliary pages and write log frames can
span transfers. Contiguous zoned writes and readback use runs of at
most 64 MiB. Rebuild flushes before verifying a run and advancing its
copy cursor.

Deferred page capture uses a bounded search for contiguous free extents when
the arena has at least 25% more slots than dense leaf coverage or the changes
are compact. A near-full dense map otherwise keeps first fit. Selection
never includes pages the pending transaction would retire. A standalone
block map can reserve more COW slots [at format time](../benchmarks/README.md#checkpoint-placement).
For standalone translated ublk exports, an overlay is also due if its
next allocation would span at least 192 separate free extents, unless
the logical leaf range fits in half the normal dirty watermark. Repeated
updates to a compact range can then coalesce across journal commits.
The ordinary dirty and space limits still trigger checkpoints. The array
checks this at an existing commit boundary. It leaves the commit timer,
admission limits, replay and on-disk metadata unchanged. The library default
is zero, which disables this extra trigger.

Starting a member replacement, rebuild or maintenance step, and `close()`, write every staged batch
first. `close()` is the clean shutdown: it commits and checkpoints. Destroying an array, pool or block
volume issues no I/O and loses unflushed state, as power loss would.

### shoraFS small files

For serialized Format 3 and 4 creates and single-extent first writes, recovery exposes a prefix
of the edit order. Creation and the first write remain separate edits. An unsynced file
can be absent, empty or complete. A successful file or directory sync covers every
earlier edit. A larger [admission budget](shorafs-small-files.md) can retain more
pending keys in memory, change which unsynced prefix survives and leave more work
for the next sync. Staged overwrites and multi-part writes keep their existing rules.

### Translated block volumes

`block_volume`, on an array or a pool (RFC 0023 2.3). After power loss each 4 KiB logical block holds
one of:

- the value of the last write or discard that completed before the last completed FLUSH;
- the value of a later write or discard that completed;
- the value of a write that was in flight at the crash.

It never holds a value never written to that block, another block's data, or a torn block. Unflushed
blocks have no ordering guarantee. Creating a translated volume is durable on completion. Translated
writes bypass native stripe staging. The record and its map change commit in one
journal transaction (rule J3). GC never resets a segment the durable map references; on a pool it
flushes the pool first.

#### Experimental ublk cache policy

The lab's `--cache-file PATH` uses random admission for translated records. Contiguous
transfers of at least 128 KiB bypass both lookup and insertion, including joined
sequential writes. Smaller requests continuing at the previous end LBA also bypass
the cache. Reads and writes track one stream each. A first small request or an
interleaved scan can still enter. Scattered joins remain eligible. GC copies bypass
insertion. The library default for `block_volume::set_cache` remains `all`.

With an attached cache, `--random-writeback --block` optionally acknowledges
ordinary single-page writes in the standalone export's volatile RAM. Up to 32
distinct 4 KiB pages share an append. A full batch, a repeated LBA or a queue
poll at least 2 ms after the first page triggers draining. A ready batch can
also go straight to the volume. The queue performs this work synchronously.
GC or a segment boundary may require individual writes. The timer is a target,
not a latency guarantee.

Reads, discards, other writes, FLUSH, FUA and clean shutdown first drain the
pending pages. A failed drain stops the export and prevents a successful barrier.
Only a completed HDD commit satisfies a persistence request. Losing the process
can lose unflushed pages. The cache file, including one on Optane, can be lost
at any time. No recovery reads it. The option is unavailable for pool, paired
XFS and per-request-durability exports. A missing cache at startup falls back to
ordinary uncached I/O. This experiment is separate from the dm-cache controls.

The [HC620 measurements](hc620-steady.md) use three standalone lab switches.
`--no-stripe-cache` disables the array's stripe cache and associated read-ahead.
`--cache-direct` uses aligned direct I/O on the leased cache file after bootstrap.
`--block-metrics` requires any requested cache to attach successfully and emits
queue snapshots at most once a second, subject to queue progress. With direct I/O,
`touched` counts distinct slot headers written in this attachment, including
subsequently superseded records. It does not count dirty pages. None of these
switches changes the HDD persistence requirement.

### Pools

A pool commits each group separately. Catalog commits flush the catalog, so pool administration
(volume creation and growth, moves, balance) stays durable on completion.

- A translated write whose data lies outside group 0 writes the data with FUA in its group, then
  applies the map change in group 0, which waits for the next FLUSH.
- A pool FLUSH commits data groups 1..n, then the anchor group 0, whose block maps may reference their
  records. Cross-group data is already durable before its map change exists, so committing the anchor
  last is defence in depth.
- A FUA pool write makes every request completed before it durable, in every group.
- A move or balance step flushes the source group before the catalog freezes the zone, and the
  destination before the catalog points to it.
- After a crash, records past the durable map's summary of a segment are dead space, whichever group
  holds the segment by then. They are never replayed or read, and GC reclaims them. Only a data group
  can commit records ahead of the map, and no completed FLUSH covered them, so the old values are
  allowed.

A failed group flush or close poisons the pool: every later pool request fails with EIO until
reassembly.

### Per-request durability (D8)

The compile-time option `per_request_durability` (xmake `--per_request_durability=y`, decision D8,
RFC 0023 2.5) makes every write, append and discard FUA, so every completed write is durable on
completion. Nothing is staged, and writes are read back before they complete
(`stripe_verification::on_commit`). Frontends then advertise neither a volatile write cache nor FUA.
The option is experimental, gets no performance work and has no runtime switch. The whole test suite
passes in this build (RFC 0023 10.2).

## What failures do

### Power loss or crash

On the next assembly, tauSHORA decodes the last durable checkpoint and replays the journal's
complete transactions (RFC 0023 4.6). Everything a completed FLUSH or FUA covered comes back, with
the guarantees above. A piece can end inside a group. A valid header alone cannot
supply its payload. Resynchronization can find a later group on a member,
but merge still needs a verified copy of every consecutive LSN through
`txn_end`. Different members can supply those copies. A complete transaction
can therefore survive before acknowledgement. An incomplete suffix is
discarded. Its headers attest durability only through the previous commit.
Acknowledgement requires every replica of every group (rule J2).

Each zone's band is then compared with the member write pointers:

- A member pointer **ahead** of the committed sealed count means stripes were submitted but not
  committed. They are not visible.
- A member pointer **behind** it means durable data was lost on that member. Those shards are treated
  as missing, and reads reconstruct them from the other members.
- In both cases, and for a band finished while its zone is not full, the zone is marked for the
  background remap (S1-13). The remap copies the verified data to a spare band before the zone takes
  writes again. Reads go on from the old band meanwhile.

Recovery remap, explicit zone repair, rebalance and sealed-band repair
all write unowned scratch. No partial copy cursor survives. A cut during
the writes or the band flush leaves the old owner in force. Reuse starts
by resetting stale scratch. Each member flush must finish before readback.
The [RAID10 recovery test](shorafs-logged.md#recovery-remap) reduced data
flushes from 16,380 to four. Rebuild still flushes each run on the assigned
replacement member, whose verified prefix can be reused after restart.

A simulator test cuts the remap during writes, flush and installation.
It checks replay on 4,608 RAID10, RAID5 and RAID6 images, both at log
genesis and with a protected suffix and a concurrent sync.

A writable assembly then writes one recovery checkpoint before it accepts requests. A crash during it
replays the same journal again. Repeated recovery gives the same state.

### Process death and poisoning

Process death equals power loss for everything in tauSHORA's RAM (RFC 0023 2.7). If the daemon dies,
any completed write that no FLUSH or FUA covered may be lost, even though the disks keep power: data in
RAM tails and staged batches, and also stripes already on the members that no commit recorded. The ublk lab therefore fails the block device when the daemon exits and never re-attaches a
new daemon under a live mount (`UBLK_F_USER_RECOVERY` is never set). The filesystem sees I/O errors,
as with a failed disk that had a volatile cache.

A failed commit, a failed member write, or another failed mutation **poisons** the array. A poisoned
array fails every later request, reads, reports and FLUSH included, with EIO (`errc::io`) until it is
reassembled, and it never reports a successful FLUSH. Its unflushed RAM state is lost. A poisoned
array or pool group makes the ublk lab fail the device. Reassembly recovers the durable state as
after power loss.

### Torn writes

- **Data stripes.** A stripe counts only once a journal transaction records it, and that happens only
  after its member writes completed and a member flush covered them (rule J1). A torn stripe is beyond
  the committed sealed count and is never read; its zone is remapped.
- **Journal groups.** A group whose payload CRC fails on one member is damaged there, and another
  replica supplies it. A torn header makes the scan resync within one `group_max_bytes` window.
- **Checkpoints.** The checkpoint store keeps the previous checkpoint until the new certificate is
  durable (RFC 0001). The previous epoch's rings are rewritten only after a newer checkpoint is
  durable (rule J4), so a torn checkpoint falls back to the old checkpoint plus its journal.
- **Tails.** A checkpoint writes a changed tail to the slot the durable checkpoint does not reference
  (rule T2), so a torn tail slot never destroys the referenced copy.

### Member loss

A group's failure budget is `parity()` members: none for RAID0 and single, one for mirror, RAID5 and
RAID10, two for RAID6. A RAID10 group also survives losses in different mirror pairs. The journal is
written to `parity() + 1` members, and for RAID10 to one mirror pair, so it survives the same losses
as the data.

- Reads reconstruct missing shards from parity or the mirror copy.
- A degraded array assembles **read-only**: commits need every member present. It replays the
  journal into RAM and writes nothing.
- A replacement or repair (RFC 0007, 0021) enrolls a new member, which makes the array writable again,
  and a rebuild job copies the data back. Redundancy is restored only when the rebuild completes.
- Beyond `parity()` losses, assembly fails or reads return an explicit error.

Multiple metadata copies on one HDD do not add member-failure protection.

### Media damage

Each sealed shard has a durable CRC32C. On a mismatch or member read error,
the reader reconstructs from the other shards and checks surviving redundancy.
RAID0 and damage beyond the redundancy fail the read. Reporting scrub leaves
the damage in place. For offline repair see [physical media checks](shorafs-operations.md#physical-media-first).

On an ordinary writable array, reads queue suspect bands without waiting for
repair. Up to 16 distinct zones can wait, including the one being copied.
Entries identify the generation and band. A reset or move makes an entry
stale. A full queue drops new entries. Read-only assemblies and rebuilds do
not run read repair.

On a write-log mount, the write-back worker repairs between complete
installs when no batch is ready. Requests keep running on the previous
checkpoint and synced writes do not wait for members. A repair moves only
a sealed band. The log heads, the applied position and every file mapping
stay unchanged, so replay finds newer log contents where it expects them.
Each published step rereads its checkpoint certificates like an install.
Metadata copies are left to a repairing scrub.

The worker uses the same checks, spare and publication order as repairing
scrub below. A clean retry needs no rewrite. A failed copy leaves the source
mapped and suppresses immediate retries of that zone. Losing the queue on
close or power loss is safe. A later read or scrub rediscovers live damage.

Eight different stripe locations on one member within 60 seconds mark
that slot failing. Repeated observations at one location refresh its time.
This includes source reads during automatic repair. Every relocation writes
all members, so read repair stops and repairing scrub skips further copies
until the [operator clears the flag](shorafs-operations.md#mounted-jobs).
The flag takes effect immediately. The next checkpoint, including one issued
by the idle worker, makes it durable. A cut before then can lose a new flag.
The observation window and counters are volatile.

A [repairing scrub](rfcs/0009-native-scrub-and-relocation-jobs.md#repairing-sealed-stripes)
can relocate a damaged sealed band. It checks every stripe first. Reads bypass
the stripe cache, exclude short or unreadable shards and reject bad CRCs.
Reconstruction must agree with all surviving mirrors or parity and the stored
CRC of every re-encoded shard. A stripe without a verified reconstruction
leaves the whole source band mapped.

After the band flush, verification rereads the source and every spare
shard. It checks the CRCs, requires all destination shards and compares
the decoded stripes. The normal checkpoint drains
data before certifying the new mapping and scrub progress together. A cut
before publication leaves the source authoritative and scratch disposable.
During publication recovery selects the old or the new checkpoint. Only the
new checkpoint releases the old band. Reset can follow once no reader pins
it. A cut during reset leaves an orphan that reclamation can finish later.

### Repairing metadata copies

Repair publishes a fresh checkpoint. Each replacement page is written to
space outside the selected checkpoint, flushed and compared with readback
on every member. Data barriers precede publication. The old references
remain live until a certificate for the new root is durable. A cut before
that leaves the old root and its journal. A cut during certification can
select the new root with fewer certificates. Resume completes a degraded
checkpoint before continuing the job.

- **Checkpoint copies.** Reselect the root from media and require the same
  descriptor and checked payload. On an ordinary array, first complete any
  same-roster checkpoint repair in the other bank. Repair publications
  check prepared shards before certification and read back each certificate.
  A small root can be carried in the certificate itself.
- **Journal copies.** The offline command checks history and replays before
  writable recovery can fold the log. Require a CRC-valid source for each
  committed group and agreement among valid copies. The checkpoint includes
  the resulting state and starts a new epoch. Only then can writers reuse
  the rings. An uncertain history blocks offline repair.
- **Index pages.** A format 9 map page needs a replica matching the
  certified CRC and the decoded map. Write the alternate slot even for an
  unchanged page. For an embedded tree, reread the path from its durable
  root, checking page identities, parent CRCs and replica agreement. Copy
  one path through the normal index reserve, retaining newer staged edits.
  Restart the walk at the new root.
- **Tail copies.** Check the record, zone, generation, version, length and
  data CRC. Surviving copies must agree. Write the verified bytes with a
  new version in an unreferenced slot. A newer staged tail, seal or reset
  already supersedes the reference.

A failed verification cannot authorize a replacement. If the first job
checkpoint did not commit, start repair again. The report counts damaged
copies superseded by the new references, even when a single publication
retired several of them.

### Lost journal transactions

If the journal proves that an acknowledged transaction is missing (a surviving header records a later
durable LSN, but no copy of the missing group verifies), assembly fails with `errc::corrupt`
(RFC 0023 4.6 step 3).

`array_options::accept_journal_loss` forces a read-only assembly of the state before the gap instead.
`stripe_array::journal_loss()` then reports the loss, and replacement and rebuild are refused. Data
covered by the lost transactions is lost. Where a lost transaction had released a band that was later
reset or reused, the zone's reads fail with `errc::corrupt` or `errc::unavailable`; they never return
another zone's bytes. The flag is available to programs that assemble arrays through the library; the
`shora` CLI has no option for it yet.

For [offline migration](native-migrate-v9.md),
`array_options::require_clean_history` adds the checkpoint history and
journal checks used by the offline media audit before replay. Even an
incomplete set of journal replicas or a suspected missing suffix stops
that operation. The default assembly policy above is unchanged.

### Device assumptions

- A completed member flush persists every write that completed before it was issued, and a completed
  FUA write is persistent. Drives that lie about barriers are outside the contract; software cannot
  recover data the hardware never persisted.
- After power loss a physical write pointer may be ahead of the durable data. The design assumes this
  conservative case, which the simulator models. The HC620's actual behaviour has not been measured
  (RFC 0023 open question 1).

## What normal reads check, and what scrub checks

Format 3 and 4 mounts check the namespace, extent trees, physical ownership
and checksum proofs before serving requests. Read-only and writable mounts
both verify file contents on access. A short read checks its enclosing CRC
interval, or the entire run for a migrated mapping with only a whole-run
CRC. A successful mount can leave unreadable file data undiscovered.
Use `shorafs check` or `shora fs fsck` to check all file contents.

A **normal read** reads the data shards it needs and checks each against its CRC.
Only a degraded read needs the other shards (RFC 0023 5.5). A shard that matches its CRC holds the bytes that were sealed, and
the contract promises only those. Damage that leaves the CRC matching (probability 2⁻³² for random
damage) passes a normal read.

The **stripe cache** keeps shards that a read already verified (RFC 0023 8). Media damage that happens
after a shard was cached stays hidden from reads until the entry is evicted. Scrub bypasses the
cache. Reporting leaves the cached copy in place. Repair evicts the zone when its band changes.
Tests that damage media between reads disable the cache (`stripe_cache_bytes = 0`).

Writes are not read back by default (`stripe_verification::on_read`); a bad write is found by the
first read or by scrub. Journal groups are not read back either: a member that silently drops a FUA
write leaves that transaction on fewer replicas until the next checkpoint folds it in. Checkpoint
pages are verified before their certificate. When a checkpoint has at least 16
non-overlapping aligned runs of up to 1 MiB in increasing offset order, each
member queue takes at most 32 runs and 1 MiB at a time. All writes complete
before the flush phase, all flushes complete before verification, and every
replica is compared byte for byte before publishing. No gaps between runs are
written. An I/O failure or mismatch poisons the store.

**Scrub** (`stripe_array::scrub_media`) commits pending writes first and bypasses
the stripe cache. It checks durable state across the array.

- The selected checkpoint and its map replicas
- Every copy of each committed journal group in the current epoch
- Every reachable page of every embedded index
- Each sealed shard against its CRC and the stripe against re-encoded redundancy
- Each member's copy of the referenced tail slots and the committed journal patches

`shora native-scrub a b c d` opens file members read-only. It prints JSON and exits
nonzero on damage or incomplete coverage. It counts failures by kind and saves the
first 64 findings. `omitted` counts further failures. Member slots, logical zones
and stripes start at zero. Unknown or inapplicable locations are null. `object`
identifies the band, checkpoint sequence, journal LSN or auxiliary byte offset.
For an unavailable checksum it holds the first checksum key of the stripe.

`repairable` means the check found a verified source. Reconstructed shards must
match their stored CRCs and agree with surviving redundancy. A conflict leaves
the source uncertain. Independent checks continue after media errors. An
unreadable subtree can leave `complete` false. `interrupted` counts missing
copies of the last transaction in a journal that no checkpoint has replaced
since assembly, or remains of an unfinished one. A power cut leaves such
traces, and damage there looks the same. They are listed but do not fail
the scrub. Read errors, conflicting copies and earlier groups do.
Assembly must succeed and no rebuild may be pending. The strict `scrub()` API
throws after a failed pass. [Restartable scrub](rfcs/0009-native-scrub-and-relocation-jobs.md)
checks each zone as it reaches it and checkpoints progress.

For repair on an unmounted array, supply all members and a positive
per-member band rewrite limit in KiB/s. For example, to use
16 MiB/s per member, run the following commands.

```sh
shora native-job-start repair 16384 a b c d
shora native-job-resume a b c d
```

Use the same resume command after interruption. The final JSON keeps the
observed errors and reports `repaired_zones`, `repaired_shards`,
`repaired_metadata` and `failed_zones` (abandoned copies). Check `resolved`
and the exit status. Run `native-scrub` again for an independent check.

## Limits of the evidence

The deterministic simulator separates durable media from each device's volatile cache. A simulated
power cut keeps a chosen image (drop all, persist all, a prefix, or a random subset, under either
pointer model), and the next assembly starts from it. The fault matrices of RFC 0023 10.3 (F1–F11) and
the older suites check recovered state against independent oracles that do not use the engine's
recovery code. They cover crashes at every I/O event, torn and dropped writes, I/O errors, member loss
up to `parity()`, and concurrent writers, FLUSHes and resets.

This is simulation. Real-disk power-cut campaigns, controller and firmware persistence behaviour, and
the HC620 write-pointer behaviour after power loss are still required before durability claims for
hardware. The VM acceptance runs of the asynchronous ublk export (S1-16) passed in QEMU; the HC620
acceptance (S1-20) is pending. See the [roadmap](roadmap.md).
