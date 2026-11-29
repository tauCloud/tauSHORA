# RFC 0017: Native-owned paged block maps

Status: implemented experimental path; validation results are recorded separately.
Native checkpoint version 4 and block header version 2 opt into this path. Native
version 3 and block version 1 remain readable and retain their existing RAM maps.
The standalone index format moves to version 2 to bind a unique index identity,
arena offset and bounded consumer context; unreleased version 1 standalone index
images require recreation, not an implicit migration.

## HDD ownership and publication

A native array owns fixed conventional metadata arenas after its reserved
partial-stripe records. Each index descriptor binds an owning native volume,
name, offset, page count and serialized index root. Recovery validates bounds,
non-overlap, owner existence and agreement between descriptor and index geometry.
Page contents bind both the Store incarnation and a distinct index UUID, so two
indexes in one Store cannot interchange pages. The existing member writer lease
protects all arenas; index mutation additionally requires the owning volume lease.

`PagedIndex` can borrow the native Store. Its publisher installs the proposed
root in the native descriptor and commits the complete native checkpoint exactly
once. Newly written pages are flushed and verified on every member first; old
pages become reusable only after that checkpoint succeeds. Native zone state,
partial-tail references, volume ownership, reconstruction state and all index
roots therefore have one checkpoint authority. A publication error fences the
writer and requires reassembly. It cannot leave a second independently committed
root that is assumed synchronized with native data.

For an ordinary array block volume, its index belongs to that named volume. For
a pool block volume, the index resides on the existing catalog anchor group's
HDD conventional metadata and is named using the persistent pool/volume UUIDs.
The pool's owning native data-volume lease authorizes access. This adds no host
sidecar, external cache authority, or additional required device. Other data
groups retain their independent native durability contracts.

The native checkpoint admits the worst-case checksum map plus an index-root
reservation before creating an index. Adding an index cannot consume capacity
needed to represent the native array's advertised full data zones. Index arenas
cannot overlap tail records or each other. Arena growth, compaction and removal
are not implemented in this version.

## Data, mapping and GC order

Block records and their existing native encoding remain unchanged. A 32-byte
map value contains the latest record sequence, logical zone, slot, tombstone
flag and trusted data CRC. Index context stores the latest mapped sequence.
The block header's version distinguishes the map format and retains the existing
logical capacity and native geometry bindings.

For a chunk on the map's RAID group, the writer computes the destination from the
committed slot count. The native writer checks its write pointer under its lock.
Each member first durably invalidates the target bank's previous certificate.
The writer flushes the preparation record, inactive tail and new mapping and
checksum pages together on that member. It reads back every new auxiliary page
and waits for all members before issuing any certificate. It acknowledges after
every certificate reaches disk. A single native checkpoint publishes the
new zone pointer, final stripe checksum root, map root and sequence watermark.
Earlier checksum batches for unusually large appends can still commit with the
old sealed-stripe count.

For a chunk on another pool group, the data group commits its pointer before
the anchor publishes the map. Recovery can see one durable record batch beyond
the map watermark at this boundary. Both paths update volatile counts and the
optional record cache after publication. GC may then reclaim an emptied source.
Each completed chunk survives reassembly. A request that crosses segment
boundaries can expose a committed prefix after interruption.

The same sequence applies to GC copies and tombstones. Logical map addresses
are relative zone/slot positions, so native physical remapping and offline pool
extent migration do not invalidate them. Stable pool leases still prevent a
translated volume's backing extents from moving while its view is active.

## Recovery without a full RAM map

Opening a version-2 block volume loads its protected index and scans committed
native records in bounded batches. It validates map/log agreement and sequence
ordering. Because a failed append-to-map handoff fences the writer immediately,
at most one 32-record append can remain beyond the index watermark. Recovery
holds that suffix in an overlay of at most 32 entries. A healthy writable open
publishes the overlay before serving mutations. A degraded/read-only open retains
it in memory and serves the verified HDD values without changing any media.

Live-zone counts are reconstructed by streaming logical map entries. There is
no `vector<Entry>` proportional to logical capacity on this path. The map LRU
holds at most 64 pages per index and its allocation bitmap is bounded by the arena
limit. Formatting provisions all possible leaf/internal pages plus a 32-key COW
budget and final reserve, so a supported append cannot exhaust map space after
its data has become durable. A partial format with an empty, matching index and
empty native zones can reuse that format intent; a populated index is not reset.

Opening still scans retained log data and logical map addresses. This is bounded
RAM, not constant-time or bounded-total-I/O recovery. Native checksum vectors,
zone/volume directories and the pool directory retain their previous explicit
limits. This change removes the conventional map's 4 GiB ceiling for the new
path; available native capacity and conventional metadata reservation still
bound the advertised size. The sparse-file test exercises 1,048,577 logical
4096-byte blocks with a small map cache and a bitmap smaller than 4096 bytes.
It is a capacity/recovery test, not sustained performance qualification.

## Member replacement

Generic Store enrollment copies checkpoint banks, not auxiliary pages. An index
with an old membership epoch therefore remains read-only after enrollment.
Native rebuilding now copies/verifies one reachable index page per metadata step,
using any checksum-valid surviving replica as source and verifying every current
member after repair. It publishes the new index epoch only after the entire tree
has been verified. Its bounded DFS cursor is volatile: restart repeats verification
rather than trusting an incomplete progress hint. The final root publication is
a separate step. All index metadata is prepared before native data-zone copying
can complete or redundancy can be reported restored.

Unrelated native volumes can continue between these metadata steps. Reads of the
affected block map remain possible; its writes wait for metadata reconstruction.
The ublk adapter finishes necessary index metadata preparation before exposing a
writable device, just as it finishes incomplete Store metadata publication. This
startup preparation preserves a paused native **data-copy** job's paused state.
It is not live administrative replacement initiation or a startup latency bound.
A replacement with too little conventional space is rejected before enrollment.

## Commands and compatibility

```
taushora native-member-create PATH ZONE_MIB ZONES [METADATA_MIB]
taushora block-create-paged ID BLOCKS MEMBER...
taushora pool-block-create-paged ID BLOCKS GROUPS
```

The optional file-member metadata reservation defaults to 64 MiB and is validated
by the file adapter (maximum 1 GiB). Larger mappings may need a larger reservation.
`block-create` and `pool-block-create` retain version-1 formatting. Read, write,
discard, GC, scrub and ublk export commands detect the header version automatically.
Inspection reports `paged_mapping: true` plus cache/allocator statistics for the
new format and preserves the old JSON fields for legacy volumes. No conversion
of populated version-1 volumes is implemented.

The file, GC pressure, cache-loss, paired pool and ordinary filesystem harnesses
accept `TAUSHORA_PAGED_MAP=1` to select the new creation commands. VM invocations
must pass that variable through `sudo env`. Test logs and source manifests define
which format was actually exercised; prior filesystem logs do not qualify this
new format merely because the same transport was used.

## Remaining gates

The later [RFC 0018](0018-paged-native-checksums.md) implements opt-in native
checkpoint version 5 with paged checksum tables. Descriptions of native checksum
vector/checkpoint limits above apply to the version-3/4 arrays used for this RFC's
original validation, which remain supported.

Faster/bounded replay, live translated
capacity growth, asynchronous durability batching and
sustained near-full performance remain open. The current index publishes and
flushes pages individually, adding substantial metadata write amplification.
This is not a strict total native I/O or latency guarantee, real-SMR hardware
qualification, or a complete M0–M5 release claim.
