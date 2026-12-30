# tauSHORA storage architecture

This page covers branch `s1` through the S3 prototype of 2026-12-22.
The on-disk format and the API are not frozen. [RFC 0023](rfcs/0023-write-back-journal-and-async-io.md)
holds the detailed design of the write path, journal, locks and I/O engine; this document is the
overview. The durability contract is in [durability.md](durability.md), and the stage plan in
[roadmap.md](roadmap.md).

## Scope

tauSHORA is a single-host storage engine for host-managed SMR (HM-SMR) disks, written in C++20 and
built with xmake. Debian 13 is the first userspace platform; [compatibility.md](compatibility.md)
covers the kernel profiles.

What exists today:

- **Native zoned volumes**: logical zones striped over the members of one redundancy group
  (`stripe_array`), with sequential writes, zone append, open, close, finish and reset.
- **[shoraFS](shorafs.md)** runs as a serialized FUSE prototype on an exclusively leased
  native volume. Payloads append in zones. Inodes, parent links and extents share the
  [format 2](rfcs/0026-shorafs-extents.md) index and array journal.
  [Filesystem GC](rfcs/0028-shorafs-batch-gc.md) can pack extents from
  up to four zones and publish the logical releases with the mapping
  changes. Durable band ownership protects physical data until commit.
  The maintenance thread shares the request lock with the FUSE loop.
  It drains [optional dirty T1 pages](rfcs/0034-shorafs-t1.md) by age
  and occupancy even under load. File and directory sync drain the
  remainder before the native barrier. GC uses idle intervals.
  A separate [reset worker](rfcs/0029-shorafs-deferred-reset.md) holds
  retired bands out of allocation until member resets complete.
  [Publication scheduling](rfcs/0030-shorafs-scheduling.md) groups up to
  four released bands and limits GC destinations under physical pressure.
  [Adjacent data barriers](rfcs/0031-shorafs-adjacent-flush.md) can reuse
  a covering member flush. The store records checkpoint times per member.
  Optional [early payload writeback](rfcs/0032-shorafs-writeback.md)
  runs one bounded worker per writable file member.
  [Reset pacing](rfcs/0033-shorafs-reset-pacing.md) allows a short
  foreground interval when space is available.
- **Pools**: several groups behind one catalog, with whole-zone volume extents, growth, cross-group
  zone moves and capacity-weighted balance (`storage_pool`).
- **Translated block volumes**: random 4 KiB writes turned into append-only records in native zones,
  with a protected block map and segment GC (`block_volume`).
- An optional disposable record cache for translated volumes (`record_cache`, RFC 0014).
- An opt-in [RAM file cache](file-cache.md) for versioned snapshots, with hot-page admission
  and manual whole-file or range selection.
- The `shora` CLI, a local administration socket (`control`), and a VM-only ublk laboratory
  (`apps/lab`) that exports native, pool and translated volumes to Linux.

Layouts are single, RAID0 (`stripe`), mirror, RAID5, RAID6 and RAID10. Protection is per group;
`parity()` is the number of members a group can lose.

Not implemented: the native object and extent API, network export (planned to use PACE for
tauSHORA-owned network code), a production daemon, packaging and the kernel port. See the roadmap.

Principles that every part keeps:

- HDD members are the only durable authority. Array identity, membership, layout, mappings, the
  journal, checkpoints and job state live on the members and assemble without any host
  configuration or external cache.
- External SSD or Optane devices are caches only. The record cache holds copies of completed
  translated records, written at write completion (before any FLUSH). It is never authoritative: an
  entry is keyed by a fresh attachment UUID per `set_cache` plus the record's sequence and CRC, so
  nothing in it survives a reassembly, and it can be dropped at any time.
- A zone's logical write pointer comes from committed metadata, never from the minimum or maximum
  of the physical pointers. Physical pointers are recovery evidence.
- Reset starts a new zone generation. Old-generation data is never readable again.
- Unrecoverable data is an explicit error, never manufactured.

## Module layering

Public headers are in `include/tau/shora/<module>/`, sources in `src/<module>/`, namespace
`tau::shora`. `scripts/check_layers.py` assigns each module a layer and fails when a module includes a
module that is not strictly below it, which also rules out include cycles. CI runs it.

| Layer | Module | Contents |
|---:|---|---|
| 0 | `base` | Byte-size literals, `errc`, CRC32C, checked arithmetic, `result<T>` and `status`, non-throwing byte codecs, `config.hpp` (the D8 switch), ranked mutexes; plus the hosted `error` exception and encoders |
| 1 | `raid` | `raid_config` and the GF(2^8) parity code (log/exp tables since S1-14) |
| 1 | `device` | `storage_device` and `zoned_device`; memory devices with a volatile cache model (the simulator), regular-file and file-backed zoned members, the Linux HM-SMR adapter, the timing-model wrappers, read-only discovery |
| 2 | `io` | The asynchronous queue interface and its backends (below) |
| 2 | `cache` | The disposable translated-record cache and the hosted file read cache |
| 3 | `meta` | `checkpoint_store`, the journal format, runtime and replay, `paged_index` |
| 4 | `array` | `stripe_array`, `band_allocator`, the translated-volume contract |
| 5 | `pool` | `storage_pool` and its catalog interface |
| 6 | `block` | `block_volume`, block maps, block recovery, the pool catalog implementation |
| 6 | `fs` | Experimental shoraFS directory, inode and extent transactions on native volumes |
| 7 | `frontend` | Dispatch of Linux sector requests to native and pool volumes |
| 7 | `control` | The same-UID local administration socket |

Modules of one layer do not include each other. The applications in `apps/` (`shora`, `shorafs`, the ublk lab
and shared helpers) sit above all of them.

A subset of `base`, `io` and `meta` is the **freestanding core** (decision D11, RFC 0023 section 9):
`base/core.hpp`, `base/result.hpp`, `base/byte_io.hpp`, `base/config.hpp`, `io/io.hpp`, the journal
format and the journal replay. It never throws or allocates. `scripts/check_core.py` compiles it with
`-fno-exceptions -fno-rtti` on clang and GCC. The rest is hosted code that converts results at its
boundary (`value_or_throw`).

## Storage model

- **Member**: a zoned device with a protected conventional (CMR) metadata prefix and sequential
  zones. Linux members are whole HM-SMR disks initialized by `linux-member-create --confirm-empty`
  (RFC 0012). File-backed members emulate them for tests and the VM lab.
- **Group (array)**: one `stripe_array` over equal members with one layout and a stripe unit. A
  **band** is one physical zone index across all members.
- **Logical zone**: owns at most one band at a time. Full stripes go to the band; the bytes after the
  last full stripe are the zone's **tail**. Spare bands (`reserved_spares`, by default
  `min(2, physical zones − logical zones)`) are kept for remaps.
- **Volume**: a named, non-overlapping list of logical zones. A writer holds the volume's lease; a
  translated volume's lease keeps raw zone writes and resets out.
- **Pool**: up to 16 groups. Group 0, the anchor, holds the catalog in a translated volume. A pool
  volume is a list of whole-zone extents that may span groups.
- **Embedded index**: a `paged_index` tree in a member's CMR arena. Each array has one for shard
  CRCs, and each translated volume one for its block map.

Format: native v8 only (RFC 0023 section 3). Opening v5–v7 media fails with `errc::unsupported`;
such arrays must be recreated (decision D3). Logical open and active zone caps are recorded at
creation and enforced at admission (see [compatibility.md](compatibility.md#native-zone-limits-format-v8)).

## Metadata: checkpoints, journal and tails

Each member's CMR prefix holds, in order: the `checkpoint_store` banks, the tail slots, the checksum
index arena, the journal ring, and further index arenas (RFC 0023 3.2).

**Checkpoints.** `checkpoint_store` publishes one payload (at most 192 KiB) with index pages, using
two banks and a certificate per member (RFC 0001). A torn publication leaves the previous checkpoint
valid. The payload holds geometry, feature bits, the zone table, volumes, the index directory, the
journal descriptor and job state. A checkpoint runs:

- when a journal ring is half full or a transaction does not fit;
- when an index overlay is due (its dirty pages reach their limit);
- for administration, job publications (rebuild and maintenance progress), membership changes and
  `close()`;
- once at every writable assembly, before anything else (rule J4).

The v8 admission budget includes the mandatory checksum tree even during initial format.
On redundant arrays its 8 KiB root allowance covers the fixed, context-free checksum root
and a 4 KiB membership annotation. Each user index reserves at least 8 KiB for its root.
Growth and index creation account for live roots and outstanding larger contexts. An indexed
write reserves that space before member I/O. This keeps the same capacity boundary at replacement.

`shora native-inspect MEMBER...` opens the members read-only. Its `checkpoint_budget` reports
the worst-case `required_bytes` after replay, the included `replacement_bytes` (zero without
redundancy), the `limit_bytes` and whether the payload `fits`. An older journal may contain
a context that grew beyond the original checkpoint reservation. If `fits` is false, use the
read-only assembly to copy the data out before changing membership. A passing budget covers
payload space only. Physical zone resources, replacement geometry and member health still matter.

Checkpoint publication still issues its member writes through synchronous parallel calls
(`member_phase`), not the io queues, and holds the commit lock and `state_lock_` exclusive across its
I/O (RFC 0023 6.2).

**Journal.** `meta/journal` is an append-only log in each member's CMR area (RFC 0023 section 4). A
transaction is one or more groups of at most `group_max_bytes` (1 MiB). Each group is written with FUA
to `parity() + 1` members, rotated by LSN; RAID10 writes one mirror pair; RAID0 and single keep one
copy. Entries are coalesced per-zone deltas (`zone_delta`: generation, state, band, newly sealed shard
CRCs, tail patch) and block-map deltas (`index_delta`). Each checkpoint starts a new epoch, and the
rings restart at offset 0. A default ring is `clamp(free auxiliary space / 4, 4 MiB, 1 GiB)` per
member.

**Tails.** A tail lives in RAM. A commit carries it in the journal (`zone_delta` tail patch), and the
next checkpoint writes it to the zone's tail slot that the durable checkpoint does not reference
(rules T1 and T2, RFC 0004 slot format). Partial stripes never reach SMR, so RAID5/6 never does a
parity read-modify-write.

**Recovery** (`stripe_array::recover`, RFC 0023 4.6): decode the checkpoint, scan every member's ring
with a bounded resync after a bad header, merge the copies by LSN, and replay complete transactions
through `journal_replay`. If a later header proves that a durable transaction is missing, assembly
fails unless `accept_journal_loss` is set (see [durability.md](durability.md#lost-journal-transactions)).
Then the tails are rebuilt from their slots plus journal patches, and each zone's band is compared
with the member pointers. A writable assembly writes its recovery checkpoint, reclaims unowned bands
and marks zones whose band is misaligned for the background remap. A degraded or read-only assembly
keeps the replayed state in RAM and writes nothing (J8).

**Band ownership (B1).** `band_allocator` tracks a live and a durable owner per band, pins for I/O in
flight, and the reserved spares. A band is reset or reused only when neither the in-memory state nor
the durable state (the checkpoint with its epoch's durable transactions replayed) owns it and no I/O
is pinned on it.

## Write path

Native writes and appends go through `stripe_array::open_view(id)`, which returns a `volume_view`, or
through the synchronous wrappers (`write`, `append`, `write_volume`, `append_volume`), which use the
same path (RFC 0023 5.2 and 7.5). The steps:

1. **Budgets.** Before taking any lock (rule R6) the request waits for `queue_depth` member write
   slots (32 per member), `writeback_bytes` of buffer space (256 MiB) and room under
   `commit_hard_bytes` (4 MiB) of pending journal state. A thread that waits meanwhile completes its
   own tickets.
2. **Admission.** Under `state_lock_` shared and the zone's lock: wait if the zone is busy (reset,
   finish, remap or drain) or marked for remap; check the lease, generation, write pointer, capacity
   and the logical open and active caps; assign an append's LBA; split `tail + request` into new full
   stripes and a new tail.
3. **Staging or ticket.**
   - A write that is not FUA, changes no block map, and runs outside the D8 build with
     `array_options::staging` on, is **staged**: its stripes are encoded into the zone's open batch in
     RAM and it completes at once. A tail-only write whose zone has nothing in flight goes straight to
     the RAM tail.
   - Any other write is a **ticket**: its stripes are encoded under the zone lock and submitted to the
     member queues in zone order, one write per member (split at 2 MiB), at most one write in flight
     per member band (`zone_write_depth` 1, a fixed rule of the io queues, not an option).
   - A batch is closed and written when it reaches `zone_batch_bytes` (default
     `min(8 MiB × data members, writeback_bytes / 16)`, at most 1,024 stripes), when its zone fills or
     drains, when a FLUSH or FUA forces it, under budget pressure, or by the staging timer
     (`staging_interval`, 50 ms) once it heads its zone's queue. A written batch is a ticket without an
     owner request.
4. **Member queues.** Member writes complete on the thread that submitted them (RFC 0023 7.1).
5. **Install.** When a ticket's writes have completed and it heads its zone's ticket list, the
   installer, under `state_lock_` shared and the zone lock, seals its stripes in the zone's completed
   state, appends their shard CRCs to the checksum overlay and the pending journal state, stages
   block-map changes (from pages the request prefetched without a zone lock), and marks the zone
   dirty. It also installs every following ticket that is ready, whoever owns it. A non-staged
   request completes here, a FUA request after its commit.
6. **Commit.** A capture takes, under the commit lock and `state_lock_` exclusive, only pointer swaps
   of the dirty zones' pending tails and CRCs, the dirty indexes' changes and the changed band
   owners. With the lock released it encodes the groups, flushes every data flush domain written
   since the last barrier, and writes each group's replicas with FUA. Then the captured state becomes
   durable, waiters whose target it covers wake, and released bands become reclaimable. A failure
   poisons the array.

**Coverage.** A completion number is assigned to every completed request. A commit makes durable
only up to the oldest completion that a staged or in-flight batch still holds (`covered_cut`), so a
commit never claims a request whose bytes are still in RAM batches. A FLUSH forces every batch tagged
at or before its target in every zone of the array, waits for them, and requests a capture; it stops
when the target is durable. A zone needs at most two such rounds.

**Who runs commits.** `array_options::threads = 0` (the default, and every simulator test) is inline
mode: FLUSH, FUA, reset, finish and `tick()` run the commit on the calling thread, and the owner calls
`tick()` for the staging timer, the 5 s spontaneous commit (`commit_interval`) and one remap quantum.
The ublk lab and the CLI use inline mode; the lab calls `tick()` about every 100 ms. With
`threads > 0` one commit thread per array runs every commit: for FLUSH or FUA waiters, at
`commit_soft_bytes` (256 KiB) of pending state, `commit_interval` after the oldest uncommitted
completion, and for the staging timer and remap quanta. Group commit: FLUSHes that arrive during a
commit share the next capture; one transaction is in flight at a time.

**Zone operations.** Reset sets the zone busy, waits for its tickets, drops staged batches with their
data, starts a new generation, commits synchronously and only then releases the band (B1). Finish
writes every batch, commits, then finishes the physical band. Open and close change only volatile
state. A write that fills a zone finishes its bands before the commit.

**Pool and block.** `storage_pool::mutex_` is a plain mutex today, held across each synchronous
array call, so pool I/O is serialized; RFC 0023 6.1 and 6.4 plan a shared mutex held shared for I/O. A
translated write whose data lies outside group 0 writes the data with FUA in its group, then applies
the map change in group 0. A pool FLUSH commits groups 1..n, then group 0. `block_volume` is in
maintenance mode (decision D5): one mutex per volume, synchronous, with no asynchronous API. Its
writes change a block map, so they are never staged; the record and its map change share one
transaction (rule J3).

## Read path

Reads are synchronous: `volume_view::submit` completes a read before it returns (RFC 0023 section 8,
S1-15).

1. **Snapshot.** Under `state_lock_` shared and each zone's lock: the installed fields (band,
   generation, sealed count), a copy of staged and tail bytes, the shard CRCs of every stripe to read,
   and a pin on the band.
2. **I/O without locks.** Shards found in the stripe cache are used directly. The rest are read in one
   `io::batch`: one run of contiguous shards per member, all members at once. Each shard is checked
   against its CRC.
3. **Degraded decode.** A stripe with a CRC mismatch or an unavailable member is decoded from the
   other shards (`read_stripe`, also one parallel batch), and the result is checked against every
   other shard present. RAID0 fails such a read.
4. **Retry.** If the zone's generation or band changed meanwhile (a racing reset or remap), the read
   is redone against the new state. After 8 retries an attempt keeps `state_lock_` shared across its
   I/O, so a read always progresses.

Data comes from three places: below the installed sealed count from the members, staged batches and
the tail from RAM, and beyond the completed write pointer zeros.

Normal reads never read or re-encode parity; they check shard CRCs only. Parity is checked by scrub,
degraded reads, and rebuild, maintenance and remap copies (RFC 0023 5.5). Verification after a write
(`stripe_verification::on_commit`) is used only by tests and the D8 build; the default is `on_read`.

**Stripe cache.** The stripe cache (part of the array's `read_state`) keeps verified data shards in an LRU of `stripe_cache_bytes`
(64 MiB), keyed by zone, generation, band, stripe and shard, and checked against the shard's current
CRC. Reset, band changes, rebuild, replacement and recovery invalidate it; staged data and tails are
never cached. Scrub, rebuild, maintenance and remap copies bypass it.

**Read-ahead.** A stream read contiguously three times gets a window that starts at 2 stripes and
doubles up to `readahead_window` (8 MiB), refilled when half is consumed. All windows together fit in
half the cache (`readahead_streams`, 16, are tracked). Prefetch that would exceed
`read_inflight_bytes` (64 MiB) is dropped; demand reads never wait for that budget. A prefetched shard
is dropped from the cache once a demand read has consumed it to its end. RAID10 and RAID0 join adjacent
whole-stripe requests that arrive out of order into one forward stream; RAID6 does so with
`join_raid6_reads`.

**RAID10.** Each data shard is read from one copy: the one with fewer reads in flight from other
threads, then the one whose last read ends where this read starts, so a sequential stream stays on
one copy.

Translated volumes keep a decoded map-page cache (4,096 pages per volume in the ublk lab).

**File reads.** A caller with a stable file ID and a versioned, verified reader can share
`file_cache` across its reads. It keeps clean 4 KiB pages, a bounded history for second-touch
admission and a separate set of pins within the same capacity. An invalidated generation
cannot publish an in-flight fill. A block export has no file identities. shoraFS ties each
snapshot to an inode and content transaction. Its mounted control API
uses an open regular file for range selection. Recovery works with an
empty RAM cache and no external tier.

## Jobs

An array's jobs share its jobs lock (rank L3d), so their quanta never overlap. A rebuild or
maintenance step, like administration, closes admission, waits for in-flight requests to drain,
writes every staged batch, and then holds the commit lock and `state_lock_` exclusive across its I/O.
The remap job holds only L3d and takes `state_lock_` shared for its reads, like a read.

| Job | Driver | Persistence | Reference |
|---|---|---|---|
| Member rebuild after replacement or repair | `step_rebuild`, in quanta | Progress published by checkpoints | RFC 0007, 0021 |
| Maintenance: scrub and intra-group relocation (`rebalance`) | `step_maintenance`, in quanta | Completed zones and pause state in checkpoints | RFC 0009 |
| Recovery remap | Commit thread, inline `tick()` / `step_remap` or logged maintenance worker | Recomputed at each writable assembly | RFC 0023 5.4 (S1-13) |
| Pool zone move and balance | `storage_pool` steps | Pool catalog | RFC 0010, 0019, 0022 |
| Block segment GC | `block_volume` steps, or a deferred write | Restarts from the durable map | RFC 0006, 0015 |

**Recovery remap.** A writable assembly marks every non-full zone whose band some member holds at a
pointer other than `sealed × unit`, or has finished. The job copies one marked zone at a time to a
spare. Each step copies or verifies at most 1 MiB per member in whole stripes. After the last write
it flushes each member once, then rereads both bands in runs. Only a verified spare can be installed.
The job commits the mapping before reclaiming the old band. A copy or verification failure fails
only that zone. Reads continue from the old band.

A native write to a marked zone boosts it and waits. A logged direct write checks every destination
before admission and retries after a worker turn. The worker runs even with an empty log and drops
the request guard for each step. In the [RAID10 recovery test](shorafs-logged.md#recovery-remap)
the copy and verification took 328 member commands, down from 98,348.

A pool move or balance step flushes the source group before the catalog freezes the zone and the
destination before the catalog points to it. Block GC on a pool flushes the pool before it resets a
victim segment.

## Concurrency

Locks are acquired in increasing rank only (RFC 0023 6.1 has the full table):

| Rank | Lock | Protects |
|---|---|---|
| L1 | `storage_pool::block_transaction_mutex_` | pool roster versus translated transactions |
| L2 | a user `block_volume::mutex_` | one translated volume |
| L3 | `storage_pool::mutex_` | pool state; a plain mutex today (RFC 0023 plans shared for I/O, exclusive for administration) |
| L3c | the pool catalog's `block_volume::mutex_` | catalog writes |
| L3d | array jobs lock | administration and jobs, one at a time |
| L3e | array commit lock | the one commit or checkpoint in flight |
| L4 | `state_lock_` (writer-preferring shared mutex) | zone table shape, volumes, index directory, capture cut |
| L5 | per-zone lock | one zone's runtime fields |
| L6 | `band_allocator` mutex | band owners, pins, spares |
| L7a, L7 | index stage lock, `paged_index` mutex | one index's overlay and tree |
| L8 | journal pending lock | completion numbers, coverage, waiters |
| L9 | io queue inboxes | |

The buffer pool and read-state (stripe cache) mutexes are unranked leaves.

Rules (RFC 0023 6.3): no thread holds L4 or L5 while waiting for device I/O or a commit; long
per-zone operations set the zone `busy` instead. Budget waits happen before L4. L3d to L8 are
`ranked_mutex` types in every build, and an out-of-order acquisition aborts. The known exceptions to
"no L4 across I/O" are checkpoints and job steps (L4 exclusive), a read after 8 retries (L4 shared),
and cold index page loads under L7.

Foreground requests count as operations. Jobs and administration close admission and drain the
operations before their exclusive section, so a job never runs beside a request.

## I/O engine

`io/io.hpp` defines the freestanding interface (RFC 0023 section 7): a caller-owned intrusive
`io::request` with a function-pointer completion, and an `io::queue` per device whose `submit` never
blocks and never fails for capacity. There is no ordering between requests: a barrier means waiting
for the completions one depends on, then submitting `flush`. Completions are delivered to the
submitting thread in its own `reap`. A short or failed write is never retried.

`io::engine` (hosted) gives each device of an array its queue:

| Backend | Behaviour |
|---|---|
| `inline_only` | Executes on `submit`, completes on `reap` on the caller's thread. Deterministic. |
| `threads` | One worker thread per device calling the synchronous device API. |
| `simulated` | Completes the caller's pending requests in a seeded order, keeping writes and zone operations of one zone in order. Used by the concurrency tests (F8). |
| `uring` | One io_uring ring and one issuer thread per device view, O_DIRECT, `RWF_DSYNC` for FUA and `FSYNC` (datasync) for flush; zone operations and unaligned buffers run on a helper thread in their zone's order. Optional: xmake `--uring=y`. |
| `automatic` | `uring` for Linux members when built in and working, else `threads` for devices with independent member I/O, else inline. |

`io::batch` submits a set of requests and waits for all of them; it never returns with one in flight.
`io::buffer_pool` supplies 4 KiB-aligned buffers so the journal and member runs can take the ring.
The Linux adapter tracks a submitted write pointer per band instead of reporting the zone on every
write. A simulated power cut or a backend fault is recorded in the engine;
`io::engine::abandon_all` then drops every thread's requests, and the array is poisoned.

What goes through the queues: foreground member writes (tickets and batches), reads, the journal
barrier and FUA writes, and every member zone operation. Checkpoint publication does not (see above).

## Frontends

- **`shora` CLI** (`apps/shora`): one process per command. It assembles the array or pool, runs the
  command and calls `close()`, which commits and checkpoints.
- **ublk lab** (`apps/lab`, xmake `--ublk_lab=y`, disposable VMs only): native, pool, translated and
  paired XFS exports. The native export serves each ublk tag as one asynchronous `volume_request`
  (S1-16); pool and translated exports are synchronous. All exports advertise a volatile write cache
  and FUA except in the D8 build. A poisoned array or pool group, or the daemon's exit, fails the
  device; `UBLK_F_USER_RECOVERY` is never set. A FUA write or FLUSH still stalls its queue while it
  commits (RFC 0023 7.5). `--native-batch-mib` sets `zone_batch_bytes`.
- **`control`**: a same-UID Unix socket for live pool administration (RFC 0019). The owning event loop
  executes the commands.

## Testing infrastructure

The deterministic suite (`shora_tests`) runs the real engine on memory devices that separate durable
media from a volatile device cache. A simulated power cut keeps a chosen image (`power_cut_policy`:
drop all, persist all, prefix, random subset) under either pointer model, and the next assembly
starts from it. Fault matrices F1–F11 (RFC 0023 10.3) and the older suites check recovered state
against independent oracles. The concurrency cases run threaded arrays over seeded simulated queues,
and CI also runs them under ThreadSanitizer. The file-backed integration scripts in
`tests/integration/` run the CLI in separate processes. `benchmarks/` holds the timing model, the
tmpfs harness, the parity benchmark and the translated steady-state workload; see
[benchmarks/README.md](../benchmarks/README.md).
