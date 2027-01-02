# RFC 0047 — Durable write-back log for shoraFS

**Status** · Proposal for an opt-in mode. Stages 1 (Media) and 2 (Fence)
are implemented. [Inline replay](#inline-replay-stage-3-subset) and
[drain with retention](#budgeted-drain-stage-4-subset) back an experimental
[Format 3 mount](#mounted-service). [Large writes](#large-writes) use
native appends and logged extent references. Dirty pins and leg
replacement remain proposals. No hardware qualification.
[RFC 0052](0052-shorafs-grouped-installation.md) supersedes the
version 2 log, fence and context numbers and extends the mounted
edit limits for full-page overwrites. [Paired heads](#why-both-heads-are-written)
supersede its head layout and publication order for 512-byte logs.
Version 5 changes the header and chain checksums for both alignments.
Sizes, limits, timings and gates below are design choices
or unmeasured targets. Source references are relative to the repository at
`506a0f8`.

**Decision** · Order all mutations in one redo log above the extent
allocator. Commit small writes, sizes, attributes and directory edits
together on Optane. Large writes append directly to HDD zones. Their log
records hold checksummed extent references. A file or directory sync waits
for a durable prefix including any HDD dependencies. One background
writer installs prefixes in the HDD filesystem. It can copy the latest
version of a hot page forward in the ring while writing its cold
neighbours to disk. A dirty pin makes that choice mandatory.

Use a mirrored log by default. **A single log device can lose acknowledged
writes on device failure, even on RAID6.** While attached, the log is part
of the volume. Unmount preserves that dependency. An explicit drain and
detach restores HDD-only recovery.

## Stage 1 implementation

[The media library](../../include/tau/shora/meta/write_log.hpp) is in
`tau::shora::write_log`. The [stage 2 fence](#hdd-fence-stage-2)
uses it offline. The inline session uses it for sync and restart. The existing
[durability contract](../durability.md) still applies to all mounts.

### Interface and limits

Supply a binding and an ordered array of one or two `storage_device`
instances. Leave the second pointer empty for a single leg. The simulator
uses `memory_device` and a shared `simulation_scheduler`. A persistent
regular file can be reopened with `file_device`. The caller supplies a
fresh epoch, stable identities, exclusive ranges and the same binding
on every open. The library checks the roster, sizes, distinct identities
and known shared flush domains. It holds each instance's writer token
while writable. Physical independence, alias checks and fencing across
hosts remain caller obligations.

1. `format` requires two zero head blocks per leg. It installs generation
   one. A failed format has no acknowledged data. Do not bind until both
   copies verify on all legs.
2. Construct a `writer` under exclusive ownership. Serialize calls.
   `append` copies one transaction and returns its prospective anchor.
   `commit` covers all pending transactions and returns the durable
   anchor. Destruction discards pending work. A full group can be
   committed and retried. A full ring needs a release. With a request
   mutex, only append and reading the durable head may overlap commit.
3. Call `release` between groups with the exact anchor of a committed
   transaction that the caller has durably consumed. Release also
   requires all references to the old bytes to be gone. The writer
   checks the exact anchor in RAM and publishes F without rescanning.
   It cannot establish HDD durability. A mistaken release can destroy
   the only copy on reuse.
4. `inspect` checks quiescent media without writing. It returns the
   selected head and each bank's generation. Zero denotes a missing,
   torn or split bank. Optional `recovery_points` supply H and R as exact
   anchors. Without them the protected interval starts at F. The reader
   verifies the interval on each leg before a second pass delivers
   whole transactions above H (or F) to the visitor. Discard the result
   on any error. `inspect_survivor` is read-only and requires the caller
   to identify a known current mirror leg.

### Version 2 choices and differences from the proposal

Version 5 rejects all earlier logs and bindings. Drain and detach with
the old writer before changing versions. Bind fresh log files.

* A later append sharing a physical block with an acknowledged frame
  can tear its tail during read-modify-write. Bind at 512 bytes only
  when every leg reports 512-byte physical blocks and permits those
  transfers. Otherwise use 4096. For a Linux regular file follow
  `st_dev` to the block queue, using the parent for a partition and
  the reported queue for a stack. An explicit `--log-block` overrides
  detection but must satisfy every transfer alignment. Keep the bound
  value across restart, repair and survivor reads.
* Keep one LSN and one frame per atomic mutation. With 512-byte alignment
  a 4 KiB image and up to 280 bytes of metadata fit in 4608 bytes.
  At 4 KiB alignment, eight such writes with 128 bytes of metadata
  each could share a 36 KiB frame. An isolated write still needs 8 KiB.
  Separate frames allow replay and release at each mutation. Group the
  transfers instead.
* Geometry is explicit. Use at least two segments of 8 KiB to 8 MiB in
  4 KiB multiples. Each device must fit 8192 bytes plus the ring. The
  larger device's surplus is unused. Bound a pending group to 16 MiB
  including PAD and headers, and a frame to 4096 items and the space
  after one segment header. Inspection reads ahead up to 256 KiB
  within a protected segment. Finish a split frame or PAD before
  advancing. Verify each frame before delivery.
  Writable open indexes the verified frames above F on the last leg.
  Replay into a disposable view during that scan. Discard it on any
  error before repairing heads or exposing the session.
  Each append adds its anchor and the segment header digest needed for
  release. Drop entries only after F is durable. At most one entry per
  alignment unit of ring space can be live, including pending frames.
* The caller closes each group. There are no timers or sync waiters.
  Logical metadata is opaque, including any future extent references.
  The offline fence is separate. The filesystem interpreter and credit
  accounting are outside the media library. The optional
  sweep target is absent.
* The floor stores one additional digest of its containing
  segment header when the end of F is inside a segment. It is zero at
  a boundary. This permits verification after the first frame in the
  segment has been released. The slot containing a partial segment stays
  occupied, including any PAD needed to reach the next frame.
* Each nonempty commit or release publishes a separate generation.
  Persist the entire body on each leg. Adjacent frames in one segment
  can share a transfer up to 128 KiB. A single transfer can use FUA.
  Otherwise write all ranges and flush the leg. Wait for every leg
  before [publishing the heads](#why-both-heads-are-written). A release
  needs only the head phases. Optional readback checks complete slots.
  Both legs must report `independent_member_io()` for parallel dispatch.
  Queue the second leg to one worker. If the first leg finishes before
  the worker starts, the caller takes the queued work. Drain the
  current phase on error.
  Fence the writer even for a covered commit until reassembly.
* Open validates the device identities, per-copy UUIDs and ordinals,
  binding and protected data before repair. Normal publication checks
  the adapter identities but reads no media. A lease must refer to one
  stable image until close. Disconnect or replacement requires fencing
  and a fresh open. The identity string cannot detect a silent rollback
  under the same name. The optional fourth constructor argument
  `verify_writes` also compares both old heads before publication and
  reads back body and head writes. It defaults to false. Format and
  head repair always verify their writes.
* A CRC-valid head is evidence. Reject wrong bindings, unknown formats,
  conflicts, gaps and missing referenced data. Adjacent generations must
  be linked and fit the write order. Only D or F can advance in a
  generation. Check the phase rules for the bound alignment.
  A torn head can be replaced from a valid sibling. Each required leg
  must have at least one valid head and verify the whole selected span.
  Read errors, short reads or a damaged body on one leg stop normal
  assembly. Adapters must report short writes as failures.
  There is no automatic body repair or degraded writer.
  Writable open flushes verified media before replacing only missing or
  lagging head copies. It never falls back from a higher valid head.
  Without a witness a complete rollback of all available images remains
  undetectable.

### Why both heads are written

The frame chain proves integrity up to a known end. It cannot supply
that end. A cut leaving eight of nine sectors and a later loss of the
ninth sector after a successful FUA can leave identical bytes. Stopping
at the last valid frame silently loses a success in the second case.
A complete first frame of a torn multi-frame group can also pass its
checks. Keep a separate publication after the body on **all** legs.

**512-byte alignment (version 5).** Keep two 4096-byte banks at offsets
0 and 4096. Each holds two independent 2048-byte records. Concatenate
sectors 0–2 and 6 for the first, 3–5 and 7 for the second. Each record
has the immutable fields below with version 5 and zero fill to 1536
bytes, followed by the same 512-byte mutable suffix. Use copy number
`2 * bank + index` and a CRC over the record. Include the new version
in genesis and common digests.

Format both banks at generation 1. For an append of generation g write
sectors 6 and 7 of bank `g % 2` together with one 1024-byte FUA per leg.
Wait for all legs before acknowledging. For a floor advance write that
bank first everywhere, then the opposite bank everywhere. Wait for both
phases before reuse. A subsequent append always leaves the last
acknowledged bank intact. No atomic 1024-byte write is assumed.

* A cut during the body leaves the heads unchanged. Ignore everything
  beyond the selected end, even a complete frame from a previous try.
  During publication either new sector can independently prove the
  whole group. All its dependencies were already durable. A torn sector
  can leave an old record, a new one or a failed CRC.
* Up to three consecutive generations can coexist during an update.
  The oldest two must share F. Check equality within each generation,
  predecessor links, transitions and every committed anchor by parsing
  from the oldest floor. Each leg must have a valid record at most one
  generation behind the highest and verify **through the highest end**.
  A complete older bank on one leg is possible before its FUA. A stale
  body, fork, wrong lap or gap fails assembly.
* Flush before repair. Keep valid source sectors untouched. Repair
  changed sectors of the selected bank first, verify, then repair the
  other bank. A cut during repair preserves the selected source.
  Two intact banks with the newest generation in its designated bank
  and the predecessor at the same floor need no repair.

After success either record survives the loss of one sector. This
assumes independent 512-byte failure units, detected tears, stable
media and honest persistence. Losing both newest records on every
available leg can look like a cut before publication. Adjacent sectors
can share a larger physical failure unit. Use 4096-byte alignment there.

**4096-byte alignment (version 5).** Write A everywhere with FUA, wait,
then B everywhere with FUA and wait. During A every B is still old.
During B every A is new. Two complete legs a generation apart violate
this order. Repair missing or lagging A copies before B.

### Version 5 bytes

Positions start at zero after the two head blocks and increase across
laps. All integers are little-endian. Reserved bytes are zero. An anchor
is a u64 LSN, u64 absolute end and 32 digest bytes. Fixed headers and
PAD end with a u32 CRC32C computed with that word zero. Item CRCs
cover just their data bytes.

| Region | Contents in order |
|---|---|
| Immutable head prefix | `TSWBLOG1`, u32 version 5, u32 alignment, array, filesystem, log-set and epoch UUIDs, 32 geometry digest bytes, u64 segment count, u32 segment bytes, u32 leg count, u32 volume length and 1–256 volume bytes, zeros through byte 3583 |
| Head bytes 3584–4067 | u64 generation, 32 previous digest bytes, D and F anchors, 32 floor header digest bytes, zeros through byte 4067 |
| Head bytes 4068–4095 | u32 copy (A = 0), u32 ordinal, device UUID, CRC |
| Segment header, 4096 bytes | `TSWBSEG1`, epoch, u64 absolute segment, u64 slot, u64 first LSN, predecessor digest, zeros and CRC |
| PAD to segment end | `TSWBPAD1`, u32 total bytes, zeros and CRC |
| Frame header, 128 bytes | `TSWBTXN1`, u32 version 5, u32 operation, u32 zero flags, epoch, u64 segment, u64 absolute start, u64 LSN, predecessor digest, u32 body bytes, u32 padded frame bytes, u32 item count, zeros and CRC |
| Body and alignment | Items with u32 type and u32 value length, then zero fill up to the trailer |
| Trailer, 52 bytes | u32 padded frame bytes, u64 LSN, `TSWBEND1`, chain digest |

Operation numbers 1–10 follow the public `operation` enumeration. Item
1 is nonempty metadata. Item 2 holds u64 inode, aligned file offset,
user LSN and first-dirty time, u32 page CRC and 4096 bytes. Genesis
hashes the immutable prefix through the volume bytes. The common head
digest covers that prefix followed by bytes 3584–3751, from generation
through the floor header digest. Omit both zero-filled gaps.
The chain hashes the 128-byte frame header (including the predecessor
and header CRC) followed in order by each item's type and length, its four u64
fields for a page, and a u32 CRC32C of that item's data. The metadata
CRC is computed for the digest only.
Regenerate PAD and new segment headers from the expected position and
predecessor. Check alignment zeros and trailer fields separately.

Use two polynomial remainders for genesis, common, segment and chain
digests. Concatenate the inputs, append 0x80 and zero-fill to a multiple
of 16 bytes. Read each block as a little-endian polynomial over GF(2)
(bit i is the coefficient of x^i). Start each remainder at 1. For each
block B replace R by (R x^128 + B) modulo x^128 + P. Store the two
128-bit remainders little-endian, P = 0x87 then 0x425.

The binding fixes genesis. Check epoch, absolute segment and position,
predecessor, LSN and the final committed anchor even after a lap.
Both divisors have constant term one, so multiplication by x is
invertible. Any single changed block in a fixed-length input changes
each remainder. With a uniformly random 128-bit error block independent
of the other damage, at most one value cancels it, a 2^-128 chance.
This bound uses one lane alone. It does not cover correlated errors,
intentional substitutions or CRC collisions in item data.

Payload protection is **CRC32C strength**. A changed payload with the
same CRC32C and length can pass the chain check. For uniform random
checksum errors the chance of a match is about 1 in 2^32 per damaged
item. A whole-body CRC32C would also miss a same-length substitution
with the same CRC. There is no protection against deliberate changes.

`shora_tests "write log"` exercises the codec, file restart, bounded
admission, reuse, corruption and simulated cuts during format, commit,
release and head repair. The mirror cases include both completion orders,
simultaneous tears, cuts during repair and stale returns.
[The independent encoder](../../tests/meta/write_log_vectors.py)
prints the golden image digests. The
[media benchmark](../../benchmarks/README.md#stage-1-write-log)
measures the library separately from shoraFS. Neither exercise tests
physical power loss.

## Why this boundary

* Today only RAM identifies live staging slots. The mount creates fresh
  scratch, reads verify the RAM CRC, and replacements keep the original
  age. Size increases and writes over 64 KiB bypass the small-write path.
  The optional append window and packed drain each work within one inode
  (`docs/rfcs/0034-shorafs-t1.md:18-25`,
  `docs/rfcs/0035-shorafs-pipeline.md:14-22`,
  `apps/shorafs/main.cpp:1693-1706`, `src/fs/staging.cpp:289-303`,
  `src/fs/staging.cpp:377-395`, `src/fs/staging.cpp:554-578`,
  `src/fs/staging.cpp:1073-1095`, `src/fs/staging.cpp:1175-1195`).
* FUSE resolves append at visible EOF. Synchronized writes, file sync
  including the datasync case, directory sync and orderly shutdown call
  `shora_fs::sync()`. It drains the append and staging queues, then flushes
  the array (`apps/shorafs/main.cpp:822-838`,
  `apps/shorafs/main.cpp:910-928`, `apps/shorafs/main.cpp:1711-1713`,
  `src/fs/shora_fs.cpp:275-286`). This proposal changes the HDD-only
  promise in `docs/durability.md:10-21` and `docs/durability.md:49-67`
  **only for an attached filesystem**.
* RAID staging holds a pending partial-stripe journal patch. It can fall
  back to the installed RAM tail. Native FLUSH still waits for the durable
  array cut (`src/array/stripe_io.cpp:1778-1815`,
  `src/array/stripe_stage.cpp:142-182`, `src/array/stripe_io.cpp:2386-2399`,
  `docs/rfcs/0040-raid-stripe-staging.md:69-88`). Making that patch durable
  alone would miss namespace dependencies and would assign SMR locations
  before coalescing. Leave native FLUSH, FUA, parity and recovery intact.
* On S6 RAID10 the three-run median 4 KiB QD1 random-write P99 was
  **23.986176 ms for T1 and 0.284672 ms for zoned XFS**. These are total
  fio latencies. Random writes requested no per-write fsync or FUA.
  A separate fdatasync followed the job. The gap motivates testing both
  admission and sync. It cannot be attributed to fsync alone
  (`docs/evidence/s6-hc620/cells.csv:1`,
  `docs/evidence/s6-hc620/cells.csv:33`,
  `docs/evidence/s6-hc620/cells.csv:45`, `docs/s6-method.md:41-49`,
  `docs/s6-method.md:71-84`, `docs/s6-hardware.md:93-106`).

## Scope and recovery invariant

Start with one writable Format 3 filesystem on an exclusively managed
native v9 array, one writer, no concurrent raw exports, jobs or other
writers. Require the write-back build. Disable the volatile file windows
and optional RAID scratch in this mode. Use one ordering point for
metadata, inline data and extent references. Negotiate a maximum FUSE
write whose record and installation fit the admission limits. A larger
library request must fit atomically or fail before admission. Existing
volumes stay in their current mode until bound.

Track three positions in the log. Assign consecutive log sequence
numbers (LSNs) within a binding epoch, one per complete transaction
including internal copies. Zero is the empty log.

| Symbol | Meaning |
|---|---|
| V | Last transaction installed in the visible view, possibly only in RAM |
| D | Last transaction covered by a successful Optane commit on all required legs |
| H | Last transaction consumed by the durable HDD filesystem context |

Maintain `H <= D <= V`. **Recover the HDD base at H, then replay
`(H, D]` in order.** H means all metadata through H was applied.
Every earlier page is installed on HDD, superseded, removed or covered by a later
durable record. A displaced page can therefore hide an old mapping or a
hole in the base. Never expose that base alone. Store a second HDD value
`R`, the minimum log head required by this particular base, with
`H <= R <= D`. A crash can also expose a complete commit whose caller
never saw success. Recovery adopts it before resuming service.

The existing filesystem transaction counter increments on each index edit,
and native assembly can start a new journal epoch
(`src/fs/format.cpp:346-373`, `src/fs/format.cpp:422-439`,
`src/array/stripe_array.cpp:333-343`). Neither is a log LSN. GC can
increment the filesystem transaction without changing H or R.

## Media and binding

Assume exclusive, disjoint, power-loss-safe block namespaces, stable
hardware identities, honest completion, flush and FUA, and no corruption
of previously durable, untouched blocks during a torn write. No sector
atomicity is required. Fence writers across hosts and acquire the device
and volume leases. Check underlying device ranges, including aliases,
against members, caches and the other log leg. Require independent failure
domains for the pair. Use a reopenable adapter. The current scratch adapter
creates a new file, and the generic writer token only excludes other
users of that instance (`include/tau/shora/cache/direct_file.hpp:43-54`,
`include/tau/shora/device/device.hpp:81-94`,
`src/array/stripe_volumes.cpp:20-50`).

### HDD fence (stage 2)

[Offline bind and detach](../shorafs-operations.md#write-log)
use [write_log_fence](../../include/tau/shora/fs/write_log_fence.hpp).
A binding excludes the entire native array from ordinary assembly.
On first bind H, R, D and F are zero and there are no pins.

The original proposal changed the v9 map feature mask and the filesystem
context version together. That misses a writer. For example, after a
partial certificate publication, `shora native-resume` can start store
repair **before** it constructs a stripe array. A store client can also
enroll a new member without decoding a map or an index. Either changes
the checkpoint history underneath the binding. A version change in the
filesystem alone would also leave raw reads, writes and resets available.

Use feature word 9 in the checkpoint **descriptor** with prepared
shards and 11 for a self-contained root (feature 3 plus the fence bit).
Older readers reject either word in either certificate bank before
selection. The earlier feature 5 is unsupported. Append one
length-prefixed blob under the certificate CRC. Its fields are the u64
pre-bind store sequence S, u32 binding version 5, u32 log alignment, volume string, geometry
digest blob, genesis chain digest blob and one or two ordered device
identity strings. The descriptor already carries the array UUID, native
roster and membership epoch. Only the private fence and replay paths
accept 9 and 11.

The geometry digest covers the string `shoraFS-inline-log-v5`,
incarnation string, S, u64 membership epoch, u8 layout, u32 native count
and member strings, u32 block bytes, u64 stripe bytes, u64 volume zone
count, u64 zone length and capacity in sectors, u64 filesystem index
key limit, volume string, u32 leg count and each identity string and
u64 size. Exclude the native root, journal epoch, write pointers and
index context. They can all change during write-back.
Use SHA-256. Take the first 16 bytes of SHA-256 over the digest followed
by one byte, 1 through 5 respectively, for the filesystem, log set,
epoch and two leg UUIDs. The random incarnation and monotone S give
each binding a distinct epoch while permitting the same interrupted
format to regenerate its first torn head. Detach advances S. Never
restore an old image as current. Use the smaller leg, round down to
whole blocks after the heads and divide by four if each segment can
hold a header and two maximum inline frames (37 blocks). Otherwise
divide by two. Round down, cap at 8 MiB and keep all whole segments.
This limits space held behind a partial floor in small rings.

1. Reselect under the metadata writer leases. Take all data and log
   writer leases. Use the native audit path without a recovery
   checkpoint. Require an idle v9 array with exact membership and a
   clean journal, pages, tails, physical pointers and stripes. Check
   the leased Format 3 filesystem including its live data. An interrupted
   fence may need certificate completion as described below.
2. On first bind check checkpoint history and blank heads. Write
   generation one with FUA in copy order, then leg order within each
   copy. A retry before certification accepts a prefix of exact copies,
   at most one zero-to-expected tear and blank remaining slots. Check
   all slots before writing. Complete matching heads witness a previous
   preflight even if the first certificate tore. Validate both heads on
   every leg and inspect at genesis before publication.
3. Carry the exact verified native root through S+1 and S+2 with the
   binding. As in store repair, the native journal epoch, map pages
   and index roots do not move. No native writer runs. Verify each
   publication and both final banks on all members, including prepared
   shards. An interrupted certificate phase may leave a newer sequence
   on only some members. Require a complete matching predecessor and
   all preparations before filling missing certificates. Flush readable
   state before relying on it after a failed barrier.
4. For an empty log require both original heads on each leg. Publish S+3 and
   S+4 with ordinary descriptors. The first ordinary certificate can
   coexist with a fence in the opposite bank. Repeat detach to finish.
   The log is untouched. Its heads identify the original cut even on
   retry after the last certificate but before the reply.

The [cut tests](../../tests/fs/write_log_fence_test.cpp) exercise both
directions on simulated media. Finish both banks before admitting writes.

### Inline replay (stage 3 subset)

Use [logged_session](../../include/tau/shora/fs/logged_session.hpp)
with the volume, members and ordered log devices. Serialize requests
with the same mutex passed to `background_step`.
Writable open requires healthy members, a complete bind and every
configured log leg. Recheck the selected checkpoint under leases and
flush readable certificates before reusing a bank. Read-only
copy-out accepts a reconstructible degraded HDD set. For a known current
mirror survivor leave the missing ordinal empty and supply its original
size in bytes. Stage 2 hashes both sizes but stores only the identities.
Recompute and match the binding including that size. Never infer a
single-device writer from absence.

Before the first publication the binding certifies genesis for H = R = F = 0.
Check the native history and filesystem graph, verify the protected
log and replay (H, D] before exposing the session or repairing heads.
Read base data as needed to check preserved bytes. See the
[verification boundary](../durability.md#bound-log-verification).
The inline limit is 64 KiB per transaction. With room for an unaligned
inline request the mount accepts up to 1 MiB. Smaller rings, zones or
native tickets can lower the limit.

Each user frame starts with one metadata item. Use the media integer and
string encoding. Store u32 version 3, u64 inode and parent, name,
u8 directory flag, u64 size and Format 3 attributes. These describe
the result, or the expected old entry for removal.
WRITE and SETATTR add u64 previous size, offset and byte count.
A nonzero SETATTR count punches a hole. Mask whole base pages and
replace any surviving partial edges in that same transaction. End the
metadata with one u64 previous storage LSN per page, zero for a clean
page. Append complete images in offset order,
including a replacement for a dirty SETATTR cut through a page.
When replacing a page being installed, use version 4 and insert the
u64 installation cut K immediately after the version. At least one
nonzero predecessor must be at or below K, and K precedes this frame.
Keep the previous LSN and dirty age for replay from the old checkpoint.
Version 5 WRITE includes K (zero if absent). After the byte count
store a u32 span count and an ordered list. Each span has seven u64s
for inode, file offset, length, volume zone, generation, sector offset
in the zone and padded length, then a u32 CRC32C and one u32 running
CRC32C per 4 KiB page. This includes the 64 KiB cuts and permits
rephasing and clipping at any page without reading the append.
Only partial edge images follow the normal predecessor rules.
Namespace edits instead add the signed Unix nanoseconds used for parent
mtime and ctime as u64 bits and u8 keep-victim and exchange flags.
RENAME adds u64 source parent, source name
and u64 expected victim (zero for absence). Creation consumes exactly
the current next inode. Retain the lowest base EOF after shrink.

The same interpreter prepares visibility and reconstructs credits on
restart. For S segments of B bytes and alignment A, one CARRY costs
4096 + A bytes. Limit frames plus reserved copies to
(S−1) × floor((B−4096)/(4096+A)), clamped to [16,384, 16,777,216].
This discounts one partial floor. A 4 GiB leg has 927,690 credits at
512 bytes or 521,730 at 4096. Separately check the exact padded frame
end and count copies that fit in the remaining tail and whole segments.
An installed batch returns only the consumed frame credits. The suffix
and any copies still count. LSNs, byte positions and generations keep
increasing across laps. Stop before overflow.
Close a full pending group before retrying admission. Refuse an
unfunded mutation with ENOSPC before changing V.

Sync publishes the whole visible prefix on every leg after any
[required array flush](#large-writes). Destruction discards the pending
suffix. Keep all devices.
The [cut tests](../../tests/fs/logged_session_test.cpp) use a separate
namespace and byte-vector model. The [file test](../../tests/integration/shorafs-logged.py)
checks process restart, ordinary refusal and detached bytes after
a cold batch with a retained hot page. Reference cuts cover native
writes, checkpoint and log publication, installation and floor release.

### Explicit drain (stage 4 subset)

Call `logged_session::drain()` under the same serialization as sync.
It commits V and installs through D. Reconstruct each batch from the
checked base and whole frames, in order. Retain the lowest EOF and
pack surviving images by inode and offset. Skip versions superseded
or killed in the required suffix. Retain dirty age across batch cuts.

* Count all unwritten pages except one empty evacuation zone if the
  first append can start. Prefer the longest eligible partial zone.
  Check array-wide open, active and native tail limits. A closed zone
  needs an open slot, an empty one also needs an active slot. At the
  tail limit only continue an existing tail. Finishing that zone leaves
  each slot available for the next. Use one stream, without resets.
  Withhold any additional ordinary GC reserve from fresh charges.
  Recompute after publication. A delete can raise that target without
  invalidating existing reservations on replay.
* Stop at the zone end or one indexed ticket. Bound the latter by
  member queue slots, write-back bytes, checksum keys and dirty paths.
  Round the worst contiguous checksum range out at both ends at each
  level, including a carried tail. The old 64-key cap and translated
  block map limit need not constrain a checked file edit. If a frame
  straddles the end, use the same funded forward copies. Run
  forced steps until the remainder fits one span before scanning for
  full drain. Extend a contiguous predecessor from its old CRC up to
  8 MiB within a zone and generation. Verify the proofs and the pack.
* Reserve from all 24 slots per arena page, including reusable holes.
  Charge two slots per create, name continuations on create or rename,
  and 25 slots per mapped rewrite, shrink or punch. A new mapping
  cannot split a run. Allow three slots for its node and up to two
  missing proof records on extension of a migrated 1 MiB predecessor.
  Existing proof slots are reusable within the edit. Keep charges
  through deletion. The extended root fits the 8 KiB reservation.
  Apply the [edit bounds](#edit-bounds) before admission and packing.
* Fold pre-bind journal state before the first ticket. Use native
  checkpoints for all bound publications, including remaps. Each batch
  uses one indexed append or a metadata-only edit and flush. Context
  version 5 has Format 3 fields followed by H then R, each a u64 LSN,
  u64 end and digest blob. Append the last pack's volume LBA in sectors
  and padded byte length as u64s and its CRC32C as u32. Use zeros for
  a metadata-only edit. Set H to the batch end and R to D.
* For a native edit with changed checkpoint pages, put the complete
  protected root before the fence blob in each 4 KiB certificate if it
  fits. No separate shard can be overwritten under an old certificate,
  so omit invalidation and preparation. Compare the flushed CoW pages
  on every member before publishing any certificate. One flush per
  shared domain orders data, pointers and CoW pages before the inline
  certificate. Use FUA for that certificate (write and flush where
  needed). Compare every certificate once. Larger roots, bind and
  detach still use preparations and their existing ordering.
* Native v9 directory version 2 pools the two slots per map chunk.
  Retain unchanged references. Allocate changed pages from the longest
  free runs outside the entire previous directory. Check uniqueness,
  bounds and logical and physical identity. Read version 1 with its
  original slot pairs. Keep version 2 after detach. Sort slots for
  batched reads and translate each result and retry back to the
  authenticated directory position.
* Keep verified file index pages in a bounded cache (131,072 nodes)
  across checkpoints. Share immutable images with the temporary reader.
  Group cold searches by tree depth. Fetch missing radix pages in slot
  order in windows of at most 1 MiB and twice the required pages, with
  per-page validation and replica fallback. Reuse the logical slot
  and unchanged links when replacing whole single-page extents.
  Require inline images throughout that file edit. Check direct
  addresses, generations and every proof interval against the WRITE
  records, advancing the pack cursor only for inline images.
* Verify the changed pairs and reachability through the published root.
  Read the pack back in runs of up to 2 MiB per member. Check every
  shard CRC, stripe, tail replica and the complete pack CRC.
  Publish F = H with the existing two head phases. Keep the slot
  containing a partial segment and its header digest. No body bytes
  are reused during the drain scan. Recompute credits from the new
  base and any remaining frames. If a single frame exceeds the edit
  bound, run forced steps through it before the full drain scan.
* A cut leaves the previous checkpoint or a certified new root.
  Before completing a partial certificate fan-out verify the bound
  predecessor, any preparations and all selected metadata replicas.
  A lagging certificate alone cannot prove receipt of the new CoW pages.
  If F trails H, writable recovery checks the still-protected chain and
  repeats the last pack check before completing certificates and
  publishing F.
  That check covers every shard and tail copy of the pack. The commit
  already compared all new pages before certification. With complete
  certificates recovery can use one good metadata copy. Both `audit()`
  and detach check the others.
  The coordinates are needed because the consumed logical frames do
  not identify their HDD placement. At most one batch can await release.
  Steps cannot share a checkpoint under this rule. It describes only
  the last pack and each step may release its own prefix.
  Remap advanced physical pointers before resuming appends.

Close the session before offline detach. Require F = H = R = D and complete
heads on all legs. One checkpoint restores the Format 3 context and
removes the fence. Copy that root to the other bank and verify both.
Ordinary descriptor feature 17 carries a retry receipt with u64 S,
u64 final store sequence and the common head digest blob. It has no
log dependency and the next ordinary publication drops it. Retry
interrupted detach with the same devices.

In the [simulator](../../tests/fs/logged_session_test.cpp), 64 synced
4 KiB writes scattered across eight files became one 256 KiB append.
10,000 synced overwrites of one page became one 4 KiB append. Both
used a two-member mirror and one log leg. Each drain issued 18 member
writes including two data writes. Detach added 14. Counts exclude
flushes and log I/O.

With a 768 KiB log, each of 20 rounds synced 32 writes to four hot
pages and eight writes to distinct scattered pages, then drained.
The 800 writes became 240 pages in 20 appends and 322 HDD member
writes including 40 data writes. Hot pages were written once per round.
There were no CARRY frames. Floor updates added 40 log head writes to
the 1,600 for user commits.

For the same mirror with a 192 KiB log, reopen writable after syncing
a 31-byte overwrite of one installed page, then drain it. The background
file occupies half a zone. Counts include both members' metadata and
data reads, excluding the log. Run `shora_tests "write log drain"`.

| Volume | Background | Open before (B) | Open now (B) | Batch before (B) | Batch now (B) |
|---|---|---:|---:|---:|---:|
| 2.5 MiB | 256 KiB | 6,877,184 | 4,440,064 | 1,773,568 | 77,824 |
| 40 MiB | 4 MiB | 18,874,368 | 4,509,696 | 17,649,664 | 86,016 |

On both volumes the log added 49,152 bytes per open before reuse
and 32,768 now. It added 49,152 bytes per batch in both cases.
These are simulator byte counts. Recovery still scales with metadata
and the protected log. A shrink or deletion can retire many extents.

### Edit bounds

Count changed slot pairs separately from allocations. Charge two per
affected non-root inode including parents and the next surviving link
after a removal, plus new name continuations. Free slots are reconstructed
from reachability. Releases change the context counts and need no radix
writes. The largest arena has 402,653,184 slots. AVL height 41 needs
433,494,436 nodes by the minimum-node recurrence. With h = 40 charge
each image 6h + 25 pairs for one erase, three inserts and their proofs.
An erase changes at most three nodes per level. Insertion rotations
stay on the insertion path. For a hole or EOF cut allow 26h + 24.
Two splits cost at most 9h each, removing the minimum and joining cost
at most 6h, and two edge inserts cost 2h. Each split follows one path.
Extra join descents charge increases in the two resulting heights.
Six or more adjacent pages can pay for the same split and join.
Retirement still visits each removed run. Cap the mapping charge by
the file's allocated pages. Each run and its proofs fit in one slot
per mapped page. Later images can add at most one page each.

When consecutive frames of one file start on pages beyond the old
EOF, every surviving insert follows the right spine in increasing
order. Charge one path for the group and one slot per new page.
Allow another 3h + 12 pairs to erase and extend a contiguous predecessor.
A CARRY can land after later edits and still pays the isolated-page cost.

For S slots the dense radix has ceil(S/32) leaves, then ceil(children/64)
per level to the root. Bound high water by the greater of the old high
and live plus charged slots. A second bound uses seven slots per existing
or created inode plus installed and charged data pages. Use the tighter
bound. For M changed pairs require 2M ≤ 65,536 keys. Sum the smaller of M
and the dense count at each resulting level. For root creates with
no free holes or initial orphans only the consecutive new slots change.
At each level of span W count ceil(new/W) − floor(old/W) pages instead.
The sum must fit the index dirty limit and the arena space outside the
old dense tree. Leave one spare path after publication. Recheck the
exact batch before submission.

For a background prefix of writes to existing files without clips,
orphans or forward copies, try the actual edit outside the guard.
The union of changed paths can be much smaller than the sum. If it
does not fit, discard the local edit before switching the namespace or
issuing writes. Commit racing replacements into R before trying a
shorter cut. Halve the target down to the conservative 128-frame
selection. Keep the original individual admission and restart bounds.
With just the checksum and file indexes, allow the file edit the
unused share of the 16,384 dirty pages after the checksum reservation.

For scattered cuts, reuse the old slot and current AVL links for
the first surviving piece. Insert the other pieces normally. Cache
up to 65,536 original extents while editing one file. Skip unchanged
pairs only when the complete original agrees with the decoded slot
and the edit has no earlier change there. Keep skipped ancestors in
the verification walk to propagate allocation changes.

On an empty overlay, a file edit can also clear short gaps ahead of
the physical allocation cursor. Look ahead three times the number
of visited pages. Move at most one resident leaf per 32 visits, only
with an already changing parent naming that exact page. Require at
least that much lookahead space free, at most a third of the arena
live and room within the dirty limit. Use normal CoW allocation,
replica comparison and retirement. No journal key changes for a move.

Fund a whole frame with at least one surviving image if any. Reserve
single-image publication at the tail for mandatory copies. While those
copies are outstanding, check their largest page cost against the new
high water after each admission. Check optional copies at selection.
Shorten a pack before the first unfunded frame, copying excess images
of a wide first frame. Rebuild the same bounds from H and the protected
suffix on restart. Reusing slots before extending high water keeps
each prefix within its original bound even when earlier frames split.

Report ordinary data capacity less the evacuation reserve and installed
plus outstanding pages. Charge replacements until publication, without
charging new data twice. Report short-file slots separately. For an empty
volume with enough metadata, a single sequential stream of page writes
can fill all but the last empty zone after write-back. The ordinary
reserve can initially withhold up to three more zones. Fixed larger
requests can strand less than one request at the end. Metadata exhaustion,
other writers, open limits and unreclaimed garbage can stop writes earlier.

### Budgeted drain (stage 4 subset)

Call `logged_session::drain_step(max_pages, force)` between requests.
It syncs V first. A positive budget limits HDD payload pages. The result
counts edits, appends, pages, copies and overlay visits. A remap turn sets `remap`.
Zero work means wait. Use `force = true` for progress regardless of age
or stripe fill. A clean ENOSPC also requests pressure relief. Ordinary
`drain()` ignores retention and uses only already funded copies.

The cold target is 64 pages. Wait for that many
cold pages across the log, capped at the native ticket, and enough to
finish a stripe. A smaller call budget limits placement. A 30 s cold
deadline, pressure or an uncertain clock can start a short batch. With
no dirty pages a metadata prefix can run immediately.
Use the maximum occupancy of the ring, HDD pages, slots, frames and
copy reserve. Start and stop cleaning at 90% and 80% on rings
of at least 256 MiB, 50% and 35% from 8 MiB and 70% and 50% below
that. At 95% include hot pages. When a deadline expires, include
hot pages due in the next second in the same selection.

[Dirty selection](../shorafs-dirty-set.md) considers current versions in
the oldest prefix. Prefer cold, then oldest. Leave trailing deferred
frames in place. Below cleaning pressure on rings of at least 8 MiB,
shorten the prefix when a group of hot pages exceeds the copy budget.
Copy live pages blocking the cut, preserving the user LSN and age.
CARRY metadata holds u32 version 3, u64 source storage LSN,
u64 last user time in milliseconds, u32 rewrite count, u8 hot flag and
u64 visible length. Preserve a clipped page across growth and write-back.
One page follows. A backward clock makes pages eligible. Replay can
lose promotion history if the first surviving user write replaced a
consumed version. Its first-dirty deadline still holds.

* Reserve one HDD page and the corresponding slot cost once per dirty
  lifetime. Transfer both through replacement or copying. The first rewrite
  of a submitted image costs another page and 25 slots. Retain
  charges for killed pages until the cut passes them.
* For each frame with N current pages reserve N−1 single-page copies
  before success. Charge both frame counts and actual space on each leg,
  including the partially occupied floor segment, PAD and headers.
  Optional copies use only surplus. Without surplus shorten the cut to
  fit the ticket. If one atomic frame exceeds the budget, install at
  least one survivor and copy the excess. These copies each have just
  one page. A retry sees fewer survivors in the original frame. Forced
  steps therefore finish even with no space for another user record.
  This replaces the proposed fixed sweep reserve for the unpinned
  subset. Pins would break the one-placeable-page argument.
* Commit copies before HDD publication. Persist K and the resulting D as
  H and R. Open verifies the span on every supplied leg. A step
  checks the prefix on every leg against those exact anchors. Retain the
  visible suffix in RAM and recompute clipping and credits. Only release
  after the same checkpoint, graph and pack checks as explicit drain.
  A cut before H replays a copy against its source. After H the copy or
  a later partial update can be the first surviving image of a hole.
  A missing predecessor at or below H is allowed through R. Comparing
  preserved bytes against the stale mapping there would reject a valid
  crash image. Above R the only exception is a version 4 replacement
  naming exactly H. Its predecessor was placed. Require a mapping and
  check all preserved bytes against the composed base. With the old H
  the original image is still in the chain and must match as usual.
* Track the last modifying LSN per inode, including parents and victims.
  Both interpreters borrow the validated inode and name indexes at H.
  Each keeps root and its own changed keys. An edited inode hides its
  base name, even after deletion or a second rename. Prepare shadows
  before admission and discard them on refusal. The installer checks the
  prefix on each leg and packs selected (inode, offset, storage LSN)
  triples. Discard its previous prefix outside the request mutex.

A synchronous step commits at most one 16 MiB pending user group.
It may fold the pre-bind journal once. It runs one 1 MiB remap quantum
per member or one indexed edit. Check up to 128 frames or one per
page of a larger ticket. Limit predecessors to the larger of 2,176
and the frame budget plus 16. Limit data changes to 128 files.
A namespace-only prefix can span 2,048 frames, subject to the same
edit bounds. One namespace frame fits one block. Copy at most 16
pages and release once. Each frame has up to 17 predecessors. Dirty
pages cannot exceed the frame and copy budget, ring blocks or one
third of the slot count. Native reports cover at most 65,535 zones.
Deletion, shrink, proof reads and checkpoint work can still reach the
metadata or extent limits. Device and scheduler latency have no fixed
upper bound.

Run `shora_tests "write log steps"` and `shora_tests "step cuts"`.
In a release run a one-page turn with 16,384 overwrites read
1,224,704 log bytes and took 1,120 µs. With two legs, a full pending
group, 128 maximum-size frames and 16 copies, a one-page turn took
16,018 µs and 566 simulated events. These are samples on a shared host.

In the [write-back comparison](../shorafs-logged.md), a 768 KiB log
and 800 hot and scattered writes took 164 HDD pages and 272 member
writes at the default budget. The earlier 12-page policy took 176
pages and 430 writes. Random overwrites used more payload pages with
the new budget. No RAID+XFS comparison has been made for these traces.

### Mounted service

[Mount and detach](../shorafs-operations.md#write-log) use the existing
regular-file log adapter. Refuse incompatible options before opening
writable media. Require funding for an unaligned 4 KiB write before
head repair. Split larger application writes at the negotiated FUSE
limit. Each request has one admission decision. A ZERO_RANGE too large
for one frame first drains, then issues one ordinary allocation and
verifies its checkpoint before returning. GC likewise runs only at an
empty, still bound cut.

The [owner](../../apps/shorafs/logged_mount.cpp) sleeps until the
earliest service deadline. Recheck after each request and turn. Wake
on an earlier deadline, a refused request, recovery work or repair.
With no inline pages, coalesce names for 10 ms and wait for 200 ms
idle after a reference append. Pressure and credit waits bypass both.

Start a log commit 29 s after the first pending frame, allowing 1 s
of the 30 s batch interval for a running turn and log I/O. Later
writes and heat cannot extend that deadline. Installation and remap
can commit sooner. An empty selection alone issues no barrier.
Scheduling and device stalls can delay completion. Only an explicit
sync guarantees durability to the caller.

Use a minimum budget of 64 pages. Grow with the backlog and native
ticket, up to 16 MiB of inline data or a 64 MiB [group](0052-shorafs-grouped-installation.md).
Limit ordinary scattered edits to 1,024 records or up to 2,560
behind a full pack of dirty pages without an inline append burst.
Start with at most 1,024 pages on recovery or with little room.
Use 64 pages when writers wait on an exhausted frame budget.
Wake at 64 cold pages, the cleaning threshold or 128 frames with
a namespace head. A create prefix with enough inline data for the
cold trigger can coalesce on a group-capable worker. Empty files
retain the namespace trigger. The [worker policy](../shorafs-random-writes.md#hdd-load)
limits seek deferral to half the observed overwrite credits.
Admit writers in FIFO order. With inline pages reserved, space the
last credits over the predicted remaining turn on a shared clock.
Cap spacing at 10 ms. Release the mutex while waiting. Hard admission
still applies.
Force placement when outstanding charges leave fewer than 17 pages
or 425 slots. One worker calls `background_step`. A prefix of page
images and aligned references for linked files can try the exact index
edit, with up to 2,048 frames if it has only references. Limit replay
of direct overwrites to 128 MiB per turn, including hidden versions.
Each can cut many old mappings in a fragmented file. Fall back to
conservative bounds on a short ticket. A trial has no room for forward
copies. A wide trial waits for active blockers to move or cool.
On expiry, sweep or pressure, take them in the same pack. For
ordinary trials during cleaning or with references, include hot pages
if they are at most a quarter of the others. Otherwise use a funded
shorter cut. Pinned pages always stay in the log.

A direct append can find the native barrier running or the space
behind the pack used up. Queue refused appends by arrival. Only the
oldest waits for the flush, trial edit or turn. Keep its place until
the previous submission finishes. Later direct appends queue up behind them even
if they would fit. The next turn starts after all of them have retried.
Inline writes do not wait for this queue.

While inline data is pending, pace direct writes over the frames from
H through the last reference. Divide the reference window by the peak
depth in frames plus 16,384, capped at two units per frame. Withhold
that share for each pending frame through the reference. Later inline
writes cannot extend this wait. All versions keep their actual charges
and pins until retirement.

On a compact direct overwrite that replaces inline pages, cap the
withheld share at 8,192 units for nearby requests on the same file.
This leaves room to reach the sweep trigger. Only forward progress
over dirty data renews the [200 ms placement delay](../shorafs.md#format-3-write-log).
With at least 128 MiB of references, start sweeping when free append
space after reserves falls to one zone plus 1/8 of the referenced
bytes. A 128 MiB turn can admit another 16 MiB behind it.

In the last 16,384 units allow a sweep even without a cold batch.
Move retained images forward and install surviving references without
appending their data again.

1. Select K against V, saving conservative cuts in the same walk.
   Flush outstanding references and verify the native checkpoint
   outside the request mutex. Refuse new references during this flush.
   Inline writes can join the pending group. Under the mutex commit V.
   If V changed, recheck the budget and select again. Commit forward
   copies and freeze R at that D. All surviving pages through K now have
   either a placement or a newer storage LSN. Keep F fixed. Appends,
   PAD, copies and pending groups above R still pay against this floor.
   Every later log commit preserves F. No copy can follow a racing kill.
2. Outside the mutex build a reader with its own I/O queue, caches,
   zone mappings, tails and the old file and checksum index roots.
   Switch readers under the mutex between requests. The installer
   alone mutates the physical graph. Stage replacements off-lock. Under
   the mutex swap inode values in place for unchanged keys. Remove
   deleted and moved keys before inserting any new ones. V shadows
   every affected inode except unchanged successors needed for chain
   links, so the in-memory switch cannot change a request result. HDD
   publication, flush, verification and accounting run off-lock. One CoW
   checkpoint preserves the old roots. Use separate reader lifetimes
   for a journal fold, remap or edit. Pin old bands through a remap.
   Reads and partial writes resolve V first and use the old roots for
   missing bytes. They can still wait for their own verified reads and
   serialize other callbacks while doing so.
3. Under the mutex switch back, publish the new subtree counts, rebase
   roots and replay outstanding shrink and hole masks. Retire only
   exact installed versions and then frame records in slices of 128.
   Locate surviving records from V. Through the last slice keep K and
   the old charges. An erased page is already readable
   on disk. Drop shadows through K. Each frame counts charges it
   transferred to successors. Subtract only untransferred charges and
   remaining copy obligations. Charge one visit for an intact direct
   span on a large mounted ring, otherwise count its pages.
   Look up the inode anew after each yield. Unlink or
   replacement can remove it. Drop its physical pins with the record
   after erasing the last matching page. Return reference, page, slot
   and frame credits together after the last slice.
   Commit pending writes unless the group contains queued references.
   Publish F = K on every leg with the **current** D, which can exceed
   R. No later HDD checkpoint starts before release. Destroy the
   reader off-lock.
4. Fence on uncertain log I/O or failed installation or verification.
   A foreground failure can leave an already submitted HDD cut durable.
   Check both owners before release. Reassemble from the certified H
   and its required R, replay through the selected D and repair lagging
   heads as for explicit drain. Never roll D back to R.

See the [counted bursts](../shorafs-logged.md#scattered-installation).
The [large cut tests](../../tests/fs/logged_install_test.cpp) interrupt
a 2,048-page installation at each persistence site, including both head
phases on two legs. Check recovered data, holes, charges and floor.

The worker holds the mutex for log I/O, including up to one 16 MiB
user group at either end. Selection and retirement visit the bounded
prefix, at most 16 copies and the changed
inode keys, including any initial orphans. Ordered lookups and clips
on these inodes still apply. Clips can span the frame backlog.
Reader setup scales with zones, cached references and any pre-bind index overlay.
Statfs uses cached capacity and incremental visible allocation and
file counts. Open directory handles save the first previous value of
each changed name and a restart key per 64 entries read. Edits visit
open handles of the affected directories. Replies merge the saved and
current names, skipping hidden keys. Close frees that handle's history.

Format 3 open follows the entire inode chain, name and attribute slots,
AVL links and proofs. It must check reachability, parents, unique names
and allocation ownership. Split physical claims at 128 MiB boundaries.
Track a single run per occupied interval until a gap requires a 4 KiB
bitmap. Seed it with the entire run and reject every repeated page
across all owners. A full bitmap becomes a full run. Discard this
state after open. Index nonempty free words in groups of 4,096 slots.
Keep subtree byte totals in RAM in 4 KiB blocks per group of 512
slots containing mappings. A clip counts each unmasked base range
with at most two AVL paths, plus overlapping dirty images. Use the
root total for the upper bound at the verified base EOF. A temporary
reader can have a clipped EOF, so use both paths there. Compute changed
totals bottom up during verification. Allocate missing blocks privately.
Existing blocks stay at fixed addresses. Once the old reader retires,
link new blocks and store only changed counts at the prepared addresses.
Native ZERO_RANGE refreshes its edited paths. GC moves preserve lengths and
links. Actual removal still visits every freed mapping and proof on
the installer. [Scale and barrier counts](../shorafs-logged.md#scale-and-barrier-counts).

A [sync group](../../apps/shorafs/log_group.hpp) takes a fixed count of
WRITE callbacks already waiting at the request mutex. Yield for that
many admissions and commit the visible prefix once. Check D against
each caller's cut before replying. No timer or extra handoff for a
lone writer. Already covered syncs need no commit. Group size, space
pressure or a finishing checkpoint can split a burst.

Funded requests need zero member turns. On a clean refusal release the
guard and ask the worker for one turn. Keep serving funded requests.
Give waiters the first retry after each turn, before starting another.
Repeat lookup, check for open victims and resolve append offsets again.
Only a pre-admission refusal can restart a callback. Count waits and
successful collection retries in `log_retries`.

After any in-flight turn, let N count remaining frames plus reserved
copies. Without competing edits at most N forced edits suffice. Each
retires at least one frame and can add only copies already paid for by
that frame. Stop at the first sufficient turn. Releasing a segment may
take several edits. Remap adds separate turns. Try collection once at
an empty cut. There is no time bound or fixed turn bound under contention.
Large ZERO_RANGE and GC need exclusive native allocation and a drained
log. Other requests can wait behind these operations, including a
collection triggered by an earlier refusal.
These paths can stall requests on member barriers.

The [packet test](../../tests/integration/shorafs-log-dispatch.py)
holds member barriers while serving requests and compares bytes after
restart and detach. Its `--case packed` checks both block sizes at
depths 1, 8 and 32. Add `--mounted` to run through the kernel.
Simulator cuts commit a replacement before each
member write and drop caches at each persistence site. SIGKILL alone
does not simulate volatile media loss.

### Optane layout

Use little-endian fixed-width fields, length-prefixed strings, 16-byte
UUIDs, u64 counters and offsets, u32 lengths within a segment. Zero
reserved bytes and alignment padding. Check sizes, arithmetic, version,
feature bits and bounds before allocating or following an address. Stop
before any counter wraps. Each leg has two 4 KiB head banks
[as above](#why-both-heads-are-written), then N equal segments (suggested
8 MiB each). Use the smaller leg's geometry.

| Object | Fields and validation |
|---|---|
| A or B, also the commit record | Magic, version, copy index, array incarnation, volume ID, filesystem and log UUIDs, E, geometry digest, alignment, N and segment size, own ordinal and device UUID, mode, generation, previous common commit digest, D and absolute end position, digest at D, reuse floor F with absolute end position and digest, optional sweep target, whole-block CRC32C |
| Segment header | Magic, E, absolute segment number s, physical slot s mod N, first LSN, predecessor digest, header CRC32C |
| Transaction header | Magic, version, type, flags, E, s, absolute position, LSN, predecessor digest, payload and padded lengths, item count, header CRC32C |
| Body and trailer | Typed, length-delimited items, each page's CRC32C, repeated LSN and total length, end magic and chain digest |

Use the checksums and digest inputs in [Version 5 bytes](#version-5-bytes).
Generation one has a zero predecessor. Keep the mutable device roster
on HDD so replacing a leg leaves the common chain intact.

Start and end frames on the bound 512-byte or 4 KiB alignment.
One frame holds one atomic mutation. Segment headers stay 4 KiB.
Never split a frame across segments. End a short segment with checked PAD
to the boundary, then write the next header. PAD has no LSN. Record
absolute positions across laps. Check the containing header even
when replay starts mid-segment. Never modify a committed frame to fill
free space. The superblock commits a contiguous run of whole frames.
Ignore any bytes beyond its end, even a valid-looking next
frame. A bad frame, gap, wrong lap, fork or digest mismatch **inside**
the required run stops normal assembly. Recover from a known current
survivor separately.

## Admission, visibility and sync

1. Serialize logical mutations in one sequencer. Validate against the
   visible namespace and reserve all resources below. Prepare the entire
   frame and replacement RAM entries before assigning its LSN. Publish
   the entries, invalidations and V together. Ordinary writes, creates
   and renames may return now. A clean refusal has no effect. No part of
   an uncommitted transaction may enter the HDD filesystem index.
   Unpublished data appends follow the rules below.
2. On fsync, fdatasync or fsyncdir capture V after earlier completions.
   For O_SYNC and O_DSYNC include the write itself before replying. Use
   one volume-wide cut, including earlier changes to both parents and
   other files. Close a group promptly at a waiter, timer or byte limit.
   Later arrivals cannot postpone the cut. Concurrent callers may share
   a commit. A covered cut needs no I/O after checking the error latch.
   The shared FUSE receiver can freeze the current buffers and pass
   reception while waiting for log I/O. Later funded inline edits use
   separate buffers and pinned images. Charge both groups against the
   old D and F. Hold staging, native submissions and retirement until
   publication returns. Only the frozen prefix advances D.
3. Serialize all head changes, including reclamation, through one
   committer. First satisfy the HDD dependencies below. On each leg
   write all frames through the cut, then **flush that leg and wait**.
   If a single FUA write covers the entire body on that leg, waiting for
   it satisfies this step. There can be no other pending range, including
   padding or a segment header. Once all legs finish, publish the new
   end and digest using the [bound head protocol](#why-both-heads-are-written).
   Finish publication before starting another. A multi-range flush matters
   because FUA alone need not order earlier writes
   (`include/tau/shora/device/device.hpp:46-57`). The mirrored phases
   can run concurrently across devices.
4. Advance D and wake covered waiters only after all phases succeed.
   Close and FUSE flush convey errors but provide no sync guarantee.
   Keep each visible value in memory or at a checked location. Loss
   of an uncommitted suffix is allowed.
   A failed or ambiguous persistence operation fences the writer, fails
   outstanding syncs with EIO and requires reassembly. An error does
   not prove absence. Never retry an append at a newly computed EOF.

### Large writes

The [session](../../src/fs/logged_direct.cpp) normally takes this path above
64 KiB per resolved request. In kernel-cache mode a contiguous buffered
continuation at EOF can join the native batch after a write of at least
one page. Small rewrites and partial edge pages stay inline. A funded
[inline burst](../shorafs.md#format-3-write-log) can also absorb aligned appends at EOF
during remap or behind dirty pages. Reserve the complete group,
including padding and copies, before publishing its first frame.

The sequencer reserves the log frame in memory and excludes competing
admissions through native submission. A staged write is visible in the
native FIFO before its submitting thread drives member completions
outside the request mutex. New requests may submit during completion.
Zone boundaries use the synchronous native wrapper. The native FIFO
groups up to 8 MiB and can [defer CLOSE](../shorafs-band-close.md)
between batches. Allow up to 17 spans per request. On a mount, let
two callbacks complete native batches concurrently. Before admitting
another direct write outside installation, commit a group already
covering 4 GiB of direct data to bound native checksum work.

Keep one overlay entry per visible piece of a direct span. Splits
share the immutable original extent and its page CRC states. Below
2 GiB of usable ring charge one unit per page, with a window of the
ring size in pages or 32,768 units, whichever is larger. Otherwise
allow 524,288 units. Charge four per span plus one per 32 pages
rounded up, capped at the original page count per record. Physical
page and index reservations still apply. The session excludes collection
while any records remain and holds band pins for references, including
hidden versions. Only inline images can be carried forward.

During a background checkpoint reserve up to 16 MiB of the same zone
immediately after the frozen pack. A speculative edit can open this
queue only after its exact ticket fits. Accept complete spans against
the usual credits. Keep immutable bytes by LSN for reads and later
submission, even after overwrite or unlink. An exhausted span, remap
or unfinished trial can require a retry after the turn. Inline writes
can still use the remaining group and credits.

When the queue is nonempty, release F without publishing or discarding
the pending body. Until F reaches H on every leg, restart can require
the certified pack to end exactly at the native write pointer. Only
then submit the queue in LSN order outside the mutex and pin its band.
Wake waiting syncs for the usual array flush and log commit. On any
uncertain completion fence the session and wake all waiters.

1. Before issuing data, reserve HDD append space, native tickets,
   reference records, RAM and the later index edit. Resolve append at
   visible EOF. Serialize conflicting range, size, pin and namespace
   changes while the request is prepared. Drop the sequencer during
   I/O. Merge partial edge pages from the current view and zero holes
   and padding. Reject overlap with a dirty pin before admission with
   EBUSY. Do not bypass a placement promise.
2. Append the data once through the native HDD zone path. Keep the old
   mappings. Protect each new allocation against GC and reset from
   reservation onward. After the appends complete, publish one WRITE
   at V with the usual logical results and an ordered extent list.
   For each extent record inode, logical offset and visible length,
   volume zone, zone generation, zone offset, padded length and CRC32C
   over the padded bytes. Include the proof information needed to
   reconstruct slices. Only partial edge images enter the log. Reads use the new
   locations immediately. A buffered write may return at V.
3. Before committing **any** group covering a new reference, wait for
   the native writes and a successful `array.flush()` covering their
   data, parity or protected tail, checksums, zone generations and
   write pointers. An already completed covering barrier suffices.
   Only then submit the log group and run the log barriers. This applies
   to timer and space commits, unmount, fsync, fdatasync, fsyncdir,
   O_SYNC and O_DSYNC, including a sync on another file that closes
   the same prefix. Even a superseded reference must replay until H
   passes it. A group containing only inline pages and metadata with
   no outstanding HDD dependency needs no foreground HDD flush.
   A covered sync needs none. Publishing H still needs its own barrier.
4. On a failed or ambiguous barrier, fence and reassemble. Before a
   valid log commit the new locations can be unreachable after a cut.
   Keep the native write pointers. Reclaim orphans only after recovery
   accounts for all base and replay references. Never infer a WRITE
   from an advanced pointer. After a valid commit the complete extent
   list is a replay dependency, even if the caller received no reply.

### What replay applies

Use a single interpreter for admission and replay. Log logical after-images
and expected prior identities. Only direct WRITE carries physical
extent references. Never replay slot allocations, tree paths, clock
calls or a second invocation of a pathname syscall. Key pages by
`(E, inode, aligned file offset)`. Allocate from the visible monotone
next-inode counter and persist each advance even if creation and deletion
cancel. Never recycle a committed number in E. Discard volatile LSN and
inode allocations beyond the selected head on recovery. Existing creation
uses `tx.next` and advances it independently of the allocated slot
(`src/fs/shora_fs.cpp:108-134`, `src/fs/format.cpp:195-213`).

* **WRITE** records the resolved offset, inode, old and final EOF, final
  attributes and either the direct extent list or complete 4 KiB page
  images. Each inline page item carries the inode, aligned offset,
  user LSN, first-dirty time, CRC and bytes.
  Use the same item for SETATTR and CARRY. Merge partial edges from
  the latest visible version, zero holes, gaps and padding past EOF.
  A full-page overwrite needs no read of the previous contents. A small
  new file takes the same path as an overwrite. No append window needs
  draining. Include the exact timestamp and mode changes made by the
  content operation (`src/fs/attributes.cpp:54-60`).
* **SETATTR** includes resize, ownership, mode and times as one result.
  Log access-time updates too when enabled. On shrink mask the old base
  from the new EOF onwards and kill dirty pages beyond it. For a dirty
  straddling page include a replacement with the preserved prefix and
  zero suffix. For a clean boundary retain only its visible prefix.
  Growth changes EOF without lifting that mask. For example, shrink to
  length 5, grow to 4096 and write at offset 9. Bytes 5–8 must still
  read as zero after replay.
  Retain the lowest clipping point until applied to the base. This
  preserves the resize and attribute ordering in
  `src/fs/extents.cpp:311-324` and `src/fs/attributes.cpp:89-139`.
* **CREATE/MKDIR, UNLINK/RMDIR, RENAME** encode exact source and target
  parent IDs, names, expected entries or absence, object IDs, types,
  victim and resulting inode and parent attributes as applicable.
  Rename including victim removal is one frame. Dirty pages and policy
  follow the source inode. Format 3 keeps referenced victims as
  parent-zero orphans through release. Reclaim kills their pages and
  pins. Writable restart reclaims abandoned orphans after replay.
  Exchange both links in one frame. Preserve directory snapshots
  and both parent-chain checks. The namespace
  edit itself needs no HDD publication. A sync covering earlier direct
  writes still waits for their data barrier.
* **PIN/UNPIN** change interval policy. **CARRY** contains a complete
  page item with the original user version and dirty age. Its new LSN orders
  the storage copy. It changes neither EOF, attributes nor heat. Replay
  accepts it for a live page within the current file, even when the
  original frame has already been consumed.

Serve lookup, readdir, stat, permission checks and reads from the same
composed view. Check visible EOF and deletion first, then newest pending
or committed page or direct extent, clipping masks, then verified base
bytes or holes. Verify frame identity and the page or extent checksum
on each load. Never fall through to stale HDD data on error.
Invalidate the FUSE window and
clean cache on visible changes. Tag cached and prepared reads with the
logical version and recheck it before delivery, or disable those fast
paths. The existing cache snapshot uses the published inode version
and mapping (`src/fs/cache.cpp:28-68`), and current staged reads overlay
only the published size outside the append window
(`src/fs/staging.cpp:1017-1069`).

## Publishing an HDD prefix

Keep the physical inode graph and free-slot allocator private to one
HDD writer. Keep a RAM overlay for logged namespace changes, masks and
page locations. Only that writer runs GC. It may combine many logical
transactions into one physical edit. It must never use a newer visible
inode image when publishing an older prefix.

1. Choose a whole-frame prefix `(H, K]` of the committed stream.
   Prepare the namespace, attributes, sizes, pin table, next inode
   and truncation cuts **as of K** on a private edit of the base.
   Process cuts and removals in order, including a shrink followed by
   growth in the same batch. An overwrite can leave its old base mapping
   hidden. No stale bytes may become visible through a hole or regrowth.
2. Install surviving direct mappings at their recorded HDD locations
   without appending their data again. Apply overwrites and clipping in
   LSN order. For each inline page version, find its last covering event.
   Drop it if a **durable** newer full image, truncate or deletion makes
   it irrelevant. This may depend on a record after K. Otherwise either
   put that version in the HDD pack, or append a CARRY beyond K for a
   pinned, hot or excess page. Recheck the source LSN and pin policy
   under the sequencer before assigning copies or marking a page for
   HDD placement. Commit any intervening user group on which the plan
   depends. Retry selection if the version changed. Never put an old
   copy after a newer write or kill. Verify each selected image before
   copying or packing it.
3. Commit all dependencies, including copies, on Optane. Freeze R at
   that D and save its digest. Only now may the HDD edit be submitted.
   Later writes can proceed against the overlay. Keep credits for both
   an in-flight HDD version and its replacement. Serialize overlapping
   pin decisions with selection, as described below.
4. Append any packed inline data and install **one** native indexed
   transaction containing all changed slot pairs, roots, context,
   K as the new H, new replay position and R. With no new data to
   append use `index_apply`.
   Wait for `array.flush()` covering the edit. The current one-piece
   publication embeds an index update while multiple pieces require a
   separate barrier (`src/fs/format.cpp:376-421`). Use only a single
   indexed ticket in v1. Stop at the zone or ticket limit, and carry
   excess pages or shorten the prefix **before** submission. This
   avoids spending append reservations on unreachable prefix writes
   (`src/array/stripe_volumes.cpp:457-491`).
5. After native durability, advance the in-memory base and remove only
   covered versions, retaining the suffix and pending writes. Commit a
   new superblock generation on all legs with reuse floor F = K and
   its digest, preserving any newer D. F starts at zero. Only then
   reuse whole segments completely before the replay position, after
   all readers, transfers and workers release them. Supersession,
   native admission and log sync alone cannot free ring space. On
   uncertain publication stop and reassemble.

For example, let LSN 10 create a file, 11 and 12 write page A and
13 write B. To consume through 13 while retaining A, commit copy 14 of
A@12, append B, and install the file with H = 13 and R = 14. Before
installation replaying 10–14 yields A@12 and B. After installation
replaying just 14 yields the same result. If 15 rewrites A during the
HDD flush, it wins. A sync at 12 or 13 required no HDD write.

### Extent and GC rules

Factor the current per-inode editor so several inodes can contribute to
one `edit`. Resolve keys against the base at publication time. Cut out
selected pages, retain verified slices and holes, and insert only actual
HDD locations with current zone generations. Preserve exact visible
length and CRC over padded physical bytes. Regenerate or rebase the
64 KiB proofs, including the whole-CRC fallback for migrated extents,
rebalance AVL paths and publish final inode roots and slot checksums.
Use recorded attributes without restamping content during drain
(`src/fs/tree.cpp:159-219`, `src/fs/tree.cpp:455-486`,
`src/fs/tree.cpp:1064-1086`, `src/fs/tree.cpp:1138-1169`,
`src/fs/tree.cpp:1196-1241`, `src/fs/tree.cpp:1268-1302`,
`src/fs/format.cpp:215-242`). No log address is an extent.

Native installation joins checksums, index and zone state. The member
data barrier precedes journal FUA, or a checkpoint supersedes the
capture (`src/array/stripe_io.cpp:1764-1786`,
`src/array/stripe_journal.cpp:390-434`, `src/meta/journal.cpp:297-319`).
A spontaneous native commit may thus expose the new H before the
worker's flush returns. Step 3 makes this safe.

Protect direct extents separately from the base tree. Count pending
appends, every reference above durable H (including hidden versions),
in-flight edits and readers. Exclude these zone generations from GC
victim selection and reset. Transfer protection to the base or retire
an obsolete reference only after the mapping edit and new H are durable.
A durable superseding log record alone cannot release it. Keep reader
pins until the last read completes. Entries at or below H need no data
lookup during replay even when F lags H.

GC counts **every** base extent, including hidden ones, until its
replacement or removal publishes. It verifies and moves the base bytes,
preserves H, R and the binding, and invalidates stale placement plans.
Never use the visible overlay to prove a victim dead. Recount references
at the same base transaction and generation. Flush relocated data
and the replacement index before retiring the source. Under exclusion
against new reservations, recheck that the base, direct references,
in-flight I/O and readers all have zero claims. Only then issue the
native reset barrier. Wait for physical release and the new durable
generation before reusing the zone. Existing relocation, independent
audit and deferred physical release provide these boundaries
(`src/fs/gc.cpp:128-178`,
`src/fs/gc.cpp:1066-1129`, `src/fs/gc.cpp:1170-1186`,
`src/array/stripe_reset.cpp:42-77`). Once H owns a mapping, replay follows
the recovered tree and a move needs no Optane redo.

## Recovery and failure model

1. Fence writers. Select the native checkpoint and replay its complete
   journal transactions first, including index contexts, zone maps and
   tails. Reject loss or uncertain history. Perform this discovery
   read-only, before any automatic writable recovery checkpoint.
   Current assembly can checkpoint immediately after replay
   (`src/meta/checkpoint_store.cpp:884-926`,
   `src/array/stripe_journal.cpp:968-995`,
   `src/array/stripe_journal.cpp:1011-1046`,
   `src/array/stripe_array.cpp:333-343`). Validate the base graph,
   slot accounting, AVL shape, proofs, physical non-overlap, generation
   and write-pointer bounds as for Format 3
   (`src/fs/format.cpp:584-639`, `src/fs/tree.cpp:678-730`,
   `src/fs/tree.cpp:771-792`, `src/fs/extents.cpp:73-83`).
2. REQUIRED applies even if the last recorded H equalled R or the
   operator omits the log option. Without a valid log refuse mount,
   read-only export, check-as-current, repair and automatic clearing.
   A diagnostic can report the binding and last HDD cut. Never create
   a replacement empty log on open.
3. Match all identities and geometry against the HDD roster. Require
   matching contents within each generation and consecutive generations
   linked by predecessor digests. Take the highest certified head
   across current legs consistent with this protocol. A higher valid
   header with unverifiable referenced bytes requires refusal. Reject
   conflicting heads, impossible gaps and ambiguous freshness. Apply
   the [phase checks](#why-both-heads-are-written) across legs. Require
   `F <= H <= R <= D`,
   matching anchors and a continuous checked chain from the HDD replay
   position through R to the exact advertised D and end. If F trails H,
   verify the still-protected interval from F to H before advancing F.
4. Before GC, reset, allocation or serving reads, rebuild protection
   for every direct extent in (H, D]. Check volume, generation, aligned
   physical bounds against recovered capacity and write pointer, logical
   coverage, ownership, proofs and checksum of the actual padded data.
   A missing, stale, overlapping or corrupt extent stops recovery. Never
   shorten D or substitute an older mapping. Rebuild the overlay from
   scratch, replaying each LSN above H exactly once. Install references
   at their recorded offsets without issuing another zone append.
   Validate expected identities, namespace connectivity, lengths,
   page ownership, pin limits and reservations before serving anything.
   A mismatch fails closed. No replay writes or original syscall side
   effects are needed. A second cut repeats the same construction from
   the newly selected H. For a writable restart repair only missing or
   lagging copies, flushing verified bodies before heads. Keep a valid
   source untouched throughout. Restore agreement on all legs and finish
   any F update and emergency sweep before admission. Recheck the
   binding under the lease when promoting the assembly.

| Power cut | Only safe recovery |
|---|---|
| Preparing the log or binding | Old unbound checkpoint or required empty binding. No logged success yet. |
| During direct HDD append or its flush | No new log reference. Keep recovered native allocation state. Reclaim unreachable bytes through GC. |
| After direct HDD flush, before log publication | Old filesystem mapping. A later valid head must reference only durable extents. |
| During frames, PAD, wrap or body flush | Old certified head. Ignore the incomplete suffix. |
| During head publication or before reply | Old or complete new group according to the surviving head. A returned success survives on every required leg. |
| After CARRY, before HDD installation | Old base plus suffix, possibly including an identical copy. |
| During member writes, barrier, journal FUA or checkpoint | Native recovery selects the old or new edit including its H and R. Discard placement guesses and use recovered write pointers and native remap. |
| After native commit, before F, or during segment reuse | Replay above recovered H. Reuse waits for durable F. Lap, position and chain checks reject old bytes. |
| During relocation or reset | Use the recovered base references and generations. No log record can point into a freed band. |
| During detach | Required log still intact or fully independent HDD checkpoint. |

**Single device (explicit opt-in).** Honest power-loss persistence protects
syncs across process and power failure. There is **zero log-device failure
tolerance**. Losing the only dirty leg or its only readable committed
record can permanently lose data, names and attributes acknowledged by
fsync. RAID cannot regenerate them. Stop service, preserve evidence and
restore a consistent backup if the log cannot be recovered. An HDD-only
salvage image may contain stale data under newer names or sizes.

**Mirror.** Require 2/2 for every success, including internal copies and
reuse. Losing either independent leg preserves all acknowledged groups
on the surviving current leg. Freeze writes immediately. Allow verified
read-only recovery from a known current survivor under the no-rollback
assumption. Never silently switch to 1/2 writes. Native HDD failures are
a separate budget. A mirror adds no HDD redundancy and cannot survive
both logs being lost or a common failure destroying both copies.
With a missing HDD, allow verified read-only copy-out when native
reconstruction succeeds. Require a healthy native assembly for writes.
The native writer currently requires all member leases
(`src/array/stripe_array.cpp:85-93`). In-place HDD replacement while
bound is outside v1. If the member cannot return, recover the composed
view to a fresh array.

**Return and replacement.** Quarantine a disconnected leg. An old epoch,
removed UUID, head below R, reuse floor ahead of H or divergent chain
cannot rejoin. A leg with the same epoch and an older consistent prefix
is never allowed to overwrite a newer one. Offline, fence the old leg,
copy the verified survivor's required span to fresh media, flush, install
and verify both heads with a fresh device UUID. In a protected HDD edit,
update the expected UUID and hardware ID and increment the roster
generation. Checkpoint and verify before reopening. Keep the survivor and its E
unchanged across the switch. A cut selects the old or new roster.
No hot rejoin, timestamp election or automatic destructive recovery.

**Freshness limit.** A device that silently rolls its *entire* image back
to a valid head between R and the actual last success can fool a lone
reader. The HDD has no evidence of every sync. Assume no such rollback
on a trusted survivor or on the single device. Refuse a suspect return
without a known current peer or independent proof. Protecting against
undetectable rollback would require an independent durable witness on
each commit. UUIDs and checksums alone cannot supply it.

**Exit.** Ordinary unmount stops admission, commits V, joins workers
and closes native I/O with REQUIRED intact. For detach, explicitly clear
pins, quiesce, commit, drain without retention until H = R = D = V,
flush, drain resets and verify the HDD-only view. Atomically remove the
feature and restore the ordinary Format 3 context by exclusive checkpoint.
Verify both banks before authorizing log reuse. Never reuse E. Require
detach before growth, migration, modifying fsck or native jobs in v1.
In particular, growth and job startup currently depend on the stronger
old sync (`src/fs/upgrade.cpp:11-25`, `src/fs/jobs.cpp:87-104`,
`src/fs/fsck.cpp:48-76`). No implicit detach or force-clean on error.

## Retention and placement

The following are starting policies to measure. The existing worker
considers age at 100 or 250 ms and shares the owner guard with foreground
operations (`src/fs/staging.cpp:946-959`,
`include/tau/shora/fs/maintenance.hpp:25-47`,
`include/tau/shora/fs/maintenance.hpp:91-151`).

* Track first dirty time, last user write and a decaying rewrite count
  per page. A second write within 10 s promotes a page. Use the
  [cold batch and deadline](#budgeted-drain-stage-4-subset) above.
  Keep hot pages until 60 s idle or 30 min since first dirtied,
  whichever comes first. Sync and
  CARRY never refresh age. Persist first-dirty time in page records.
  On clock uncertainty after reboot make unpinned pages eligible.
  Eligibility schedules work, it gives no wall-clock completion bound.
* Use the higher of ring occupancy and reserved capacity utilization.
  Use the ring-size watermarks above, cold and oldest first. At 95%
  stop retaining unpinned hot pages. Hard reservation checks override
  timers. Sweep the oldest prefix so cold pages behind a hot one make
  progress. Coalesce only at write-back. Each acknowledged version
  remains recoverable until durably superseded.
* Group current pages by temperature, then by inode and offset. Pack
  unrelated small files, sparse updates and EOF runs next to each other
  physically, with separate mappings and zero-padded final pages. No
  shared sub-page blocks. Fill an existing stripe tail first, then
  multiples of `stripe_bytes()` up to the indexed ticket limit. Keep
  hot and cold zone tails separate when affordable. Respect zone WP,
  capacity, open/active and partial-tail limits. Roll before padding or
  a zone boundary. On timeout or drain allow a protected partial stripe.
  The native code derives stripe width from data members, enforces WP
  and capacity and limits pooled tails (`src/array/stripe_array.cpp:21-35`,
  `src/array/stripe_io.cpp:663-676`, `src/array/stripe_tail.cpp:66-76`).
  For example, on four-member RAID10 with 64 KiB units, 32 one-page
  files can fill a 128 KiB stripe in one append if their combined index
  edit fits (`src/raid/layout.cpp:26-29`, `docs/s6-hardware.md:44-49`).
* Use the [mounted service](#mounted-service) locking and group rules
  for inline writes. A shared base lock held for checkpoint I/O would
  stall even an unrelated cache miss. Private read roots avoid that
  dependency. Bound copy traffic per turn and record queue and service
  latency separately.

### Space is reserved before success

Today deferred slot and byte checks are estimates, and the clean-overlay
fit test holds no space (`src/fs/staging.cpp:17-76`,
`include/tau/shora/array/stripe_array.hpp:717-719`,
`src/meta/paged_index.cpp:1512-1576`). The new mode needs a stronger
invariant. On healthy unchanged media, every admitted mutation can be
synced and eventually drained after unpin **without later ENOSPC**.
Use these conservative admission tests for the pinned design.
[Unpinned steps](#budgeted-drain-stage-4-subset) can instead force
placement at a frame boundary.

1. **Ring.** Charge direct writes for metadata and extent lists only.
   Charge on each leg for whole occupied segments, pending
   frames, headers, padding, wrap loss, outstanding references and
   in-flight copies. Reserve room for one worst-case single-page CARRY
   per distinct dirty page, including pins, and a control margin for
   unpin and rollover. Bound the total copy cost to a quarter of the
   ring and the pinned part to an eighth. Include segment rounding in
   these bounds. Keep at least two extra segments for alignment and
   control. Count copies on both devices, never add their capacities.
   Commit blocks are preallocated outside the ring.
2. **Emergency sweep.** If another normal append or copy would eat
   that reserve, stop new mutations, commit the pending group and
   persist its D as a sweep target in the heads. Advance H to that
   target in bounded edits. Copy each surviving deferred page at most
   once beyond the target. A later copy already there supersedes its
   source on retry. Resume the same target after a crash, even if some
   old segments are already free. The reserved bytes therefore suffice
   without assuming any immediate reuse. Clear the target durably after
   F reaches it. Even a ring of obsolete versions behind one pinned
   page can now be recycled.
3. **HDD data.** Charge the full padded direct append before submission
   and count its actual consumption even if publication fails. Exclude
   zones held by references from reclaimable space. Never rely on a
   reset that first needs this prefix to be installed.
   Charge one fresh 4 KiB page for every distinct dirty inline
   page, including overwrites and pinned bytes. A replacement can
   inherit the charge unless the old version is in a submitted pack.
   Count usable space from actual appendable `capacity - (wp - start)`,
   excluding stranded tails, padding, GC destinations and at least one
   whole evacuation zone. Require enough zones and spare bands at bind.
   Convert sectors to bytes before comparing. For example, an overwrite
   still needs 4096 appendable bytes even if live size stays constant.
   Reserve a feasible single-stream append path including active, open,
   native tail and checksum resources. No reserve loans. Neither GC nor
   other work can spend this promise. Count reclaimed space only after
   verified release and availability. The current reserve and placement
   rules are in `src/fs/gc.cpp:183-208` and `src/fs/gc.cpp:356-410`.
4. **Filesystem slots.** Reserve new inode, attribute and continuation
   slots for each pending create or rename, plus tree splits and proof
   chains. A conservative isolated-page budget without merging is 25
   new slots. Each of two retained fragments needs at most one node
   and 11 proof slots, plus one incoming node overall. This follows
   from 8 MiB extents, at most 128 interior 64 KiB boundaries and 12
   cuts per slot (`src/fs/tree.cpp:13-17`, `src/fs/tree.cpp:159-205`,
   `src/fs/tree.cpp:238-250`). Charge a clipped boundary separately
   for resize. Rotations update existing nodes. Account for those
   changed keys too (`src/fs/tree.cpp:545-592`,
   `src/fs/format.cpp:245-315`). Never budget future frees twice.
5. **Publishability.** Before admission certify a fallback edit for one
   logical operation with data carried forward if necessary, and a separate
   one-page drain. Bound changed slot pairs including AVL ancestors,
   rotations, links, proofs and attributes. For large shrink use an AVL
   split at EOF and retire the detached subtree by traversal without
   rewriting it. Size the reservation by the changed paths.
   If no bound is established, reject the operation before logging it.
   Apply the [edit bounds](#edit-bounds) to the old and new roots.
   Limiting the entire arena to one edit makes an ordinary large
   volume permanently unwritable on binding.
   Check actual per-index dirty limits, context and checkpoint budgets
   including the full pin table, native checksum paths and journal or
   checkpoint fallback. Reject insufficient geometry. Recheck each
   larger candidate with `index_batch_fits`, shrinking only before
   submission. Checkpoint an occupied overlay and retry the funded
   minimum. During forced drain, split excess data into single-page
   CARRY frames. Each such frame at the front must then be placed or
   superseded, so an oversized request cannot circulate forever.
   Relevant limits and pair layout are in
   `src/fs/format.cpp:449-458`, `include/tau/shora/meta/paged_index.hpp:55-61`,
   `src/meta/paged_index.cpp:1671-1685`, `src/array/stripe_index.cpp:8-27`,
   `src/array/stripe_index.cpp:77-95` and `src/array/stripe_format.cpp:693-702`.

Reconstruct credits from the recovered base and log before admission.
Transfer them only on durable supersession or publication. Charge RAM
for the bounded index and pending frames too. If short, throttle new
writes, advance write-back or GC, then refuse with ENOSPC before changing
V if no legal plan exists. Leave previously admitted syncs serviceable.
Report conservative available space after these deductions in statfs,
which currently subtracts live data and reserve
(`apps/shorafs/main.cpp:935-944`). A media or invariant failure fences
the mount with EIO and preserves the log for recovery.

### Dirty pins on an open file

The mount reports log counters in the 232-byte v2 `fs_control` using
`_IOWR('S', 0xb4, fs_control)`. The earlier v1 had grown to 152 bytes.
Proposed actions 6 `pin_dirty` and 7 `unpin_dirty` remain reserved. Retain
size, version and regular-file checks. Existing pin and unpin select
clean cache pages and pin/prefetch can drain staging
(`include/tau/shora/fs/control.hpp:9-42`,
`apps/shorafs/main.cpp:314-350`, `apps/shorafs/main.cpp:483-522`,
`src/fs/cache.cpp:85-115`). Keep them separate. Clean actions must
never force a dirty pin out or serve hidden bytes.

* Require a writable handle and owner or mount-admin authority for
  mutation. Use half-open byte ranges rounded out to pages. Reject
  zero length, overflow and invalid offsets. UINT64_MAX length means
  through future EOF, so (0, UINT64_MAX) selects the entire file.
  Return EOPNOTSUPP outside log mode.
* Union or subtract intervals idempotently by inode. Limit the canonical
  table to 128 intervals. Reject a split exceeding that bound, always
  allow whole-file removal. Charge current covered dirty pages at pin
  time and new ones on write. A policy on clean or sparse bytes does
  not populate them or promise capacity for future writes. Reject quota
  excess with ENOSPC. Reject overlap with an already selected HDD pack
  with EBUSY so success has an unambiguous start.
* Commit the change on Optane before replying. Policy survives restart,
  rename and truncation. Truncate still discards removed bytes. Unlink
  or replacement deletes the victim's policy. Pinned versions can move
  within Optane and be superseded but cannot be destaged by age,
  pressure, sync or shutdown. Unpin restores normal eligibility without
  forcing HDD I/O. For dirty_stats return usable log bytes, mount dirty
  bytes and dirty pinned bytes in capacity, resident and pinned, plus
  selected-file dirty and pinned bytes in live and reserve. Zero unused
  output fields. Leave existing actions and the tier ioctl unchanged.

## Implementation and acceptance

Keep the mode experimental until all stages pass. Each stage has a
standalone test boundary.

| Stage | Deliverable and exit test |
|---|---|
| 1. Media | In-memory and block adapters, codec, head protocol and offline inspector. Round-trip golden images. Cut every write, flush and head update on one and two legs. Reject malformed frames, forks and stale laps. |
| 2. Fence | Bind and detach an empty log. Cut both transitions and retry. Test old readers and raw tools, missing or swapped devices, wrong volume, recreated array, degraded assembly and both checkpoint banks. |
| 3. Replay | A bounded, fill-once test mount with admission credits, logical transactions and sync. Disable reuse. Compare the complete namespace and bytes against a reference interpreter after every cut. Check the HDD barrier before direct references and its absence for inline-only cuts. |
| 4. Write-back | Add one-ticket publication, CARRY, reuse, sweep and explicit drain. Start with one inode then pack many. Run tiny rings, tight metadata, tree splits and GC to repeated wrap. Verify HDD-only contents after detach. |
| 5. Service | Connect FUSE, dirty pins, scheduling, telemetry and offline leg replacement. Exercise concurrent syncs, pressure, worker failure and real adapter power cuts before enabling the mode for deployment. |

### Cut enumeration and fault injection

Follow `tests/fs/staging_test.cpp:855-879` and
`tests/fs/staging_test.cpp:911-971`, with the multiple acknowledgement
points in `tests/fs/gc_test.cpp:2884-2932`. Put HDDs **and** persistent
log images on one `simulation_scheduler`. Record the event count of a
fault-free exercise from a stable `native_rig`. Clone that starting
image per site. At every relative event inject `crash_before`,
`crash_after`, `torn` and `dropped` via `fault_plan`. Assert the cut
fired. Start with the harness's 1024-byte tear and vary across headers,
sector boundaries and trailers. Fork each cut with `drop_all`,
`persist_all`, `prefix` and `random_subset`, recording seeds
(`include/tau/shora/device/device.hpp:152-188`,
`src/device/memory.cpp:177-210`, `src/device/memory.cpp:273-302`).
Discard all RAM. Repeat with full members and each legal degraded set,
each log survivor, no log, and cuts during recovery and resync.

Keep an independent ordered model of admitted requests and returned sync
targets, including operations in flight at the cut. Every accepted
recovery must equal a complete prefix at least through the latest
acknowledged barrier, with no partial transaction,
duplicate append or resurrected byte. Check names, parents, attributes,
IDs, holes, pins, all page contents, credits, tree ownership and
generation counts. Reopen twice. Within the model require successful
recovery when sufficient current media survive. Require explicit refusal
on missing dependencies. Also inject short I/O, EIO, checksum damage,
lost final frames, stale superblocks, failed native flush and late reset
failure. Check latches even on cache hits.

Include write–sync–rewrite, sparse extend, shrink–grow, combined setattr,
cross-directory replacement, unlink–recreate, long names, overlapping
pins, GC beneath a dirty page, rotation and proof splits, RAID5 padding,
in-flight overwrite during drain, exhausted pin quota and crashes at
every sweep boundary. Cut direct appends on each side of the threshold,
between HDD and log flushes and while a referenced zone is considered
for reset. Corrupt the generation, pointer and data independently.
After each clean ENOSPC, sync the accepted prefix,
restart, unpin, drain and verify without increasing any capacity.

### Performance gates

Repeat S6 on the same four HC620 members and native v9 layout per pair,
64 KiB units, with zoned XFS over ublk and its metadata device on that
array. Include HDD-only and volatile T1 controls. Match working set,
preconditioning, seeds, layout and run order across three verified rounds.
Record cache budgets and transport differences. The original rig had
one Optane device. Report single and independent two-device results
separately (`docs/s6-hardware.md:44-55`, `docs/s6-hardware.md:78-96`,
`docs/s6-hardware.md:101-134`). Use the S6 32 GiB direct-I/O matrix,
total latency percentiles and separate post-sync timing. Reverse member
order and verify after log replay and again after clean detach
(`docs/s6-method.md:37-49`, `docs/s6-method.md:71-84`,
`docs/s6-hardware.md:144-158`).

Proposed pass gates, **unmeasured**, per layout and log mode using
medians of per-run results.

* QD1 and QD32 4 KiB random writes must reach at least XFS IOPS with
  total P99 no higher than XFS. Report P50, P99.9, maximum and achieved
  depth too. Repeat past several ring wraps with GC active. Report
  foreground and fully drained rates, backlog slope and drain time.
  Reject sustained claims with growing debt.
* Separately time complete QD1 write + fdatasync, O_DSYNC, and small
  create–write–fsync–rename–fsyncdir cycles on both stacks. Require P99
  at or below matched XFS and zero foreground HDD barriers for inline
  cuts without direct dependencies. Report mixed cuts separately.
  Trace queueing behind GC and Optane group commit independently.
* Sync 10,000 distinct versions of one 4 KiB page within its retention
  window without pressure. Require zero HDD payload placements before
  forced drain and one final image afterwards. Verify the last sync
  after restart. Under pressure require zero pinned payload placements
  through multiple wraps. For a backlog of stripe-sized multiples of
  independent 4 KiB files require at least 90% of payload in full
  stripes. Report tail bytes, GC copies, log copy traffic, physical
  bytes per user byte on both tiers, barriers, stall time and replay
  time. Include an almost-full run and competing sequential traffic.

## Related designs

These are architectural comparisons, independent of particular releases.

| Design | What to borrow | HM-SMR choice here |
|---|---|---|
| ZFS ZIL / separate SLOG | A stable intent record can satisfy synchronous operations before a later transaction group commits. A SLOG gives those records a dedicated device. | All changes share one replay order. Hot data can remain authoritative across many HDD publications through CARRY. |
| bcachefs / bcache writeback | Borrow filesystem-aware foreground and background placement from bcachefs and dirty-block coalescing and pressure control from bcache. | Cache logical file pages and namespace results before assigning a physical location. Choose the destination by stripe width, zone capacity and lifetime. |
| dm-writecache | Explicit persistence boundaries, watermarks and a bounded dirty set. | A block cache lacks the inode and truncate history needed here. Resolve overwrites into fresh sequential appends and atomically change the extent tree before freeing old zones. |

## Summary

Sync commits an ordered prefix on Optane. Large writes first make
their referenced HDD extents durable. The HDD fence makes the log
dependency visible until verified detach. Copying live
pages forward lets cold files share stripes while hot or pinned pages
stay on Optane. Reserve the space to finish before acknowledging work.
Use two independent legs to survive one log-device loss.
