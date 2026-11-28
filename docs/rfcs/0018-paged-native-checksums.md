# RFC 0018: Paged native stripe checksums

Status: implemented experimental format; validation is recorded separately.
`native-array-create-paged` creates native checkpoint version 5. Existing native
versions 3 and 4 remain readable and writable with their original checksum
vectors. There is no implicit conversion of populated arrays.

## Authority and namespace

The native array owns a protected index named `native/checksums`, using the same
embedded PagedIndex format and HDD conventional-space allocation as RFC 0017.
Its empty owner identifies an internal array resource rather than a volume.
Other index descriptors retain their existing owning-volume lease requirements.
The checksum root, all consumer roots, zone state, volume directory, partial-tail
references and maintenance state share one native checkpoint authority.

A key is `logical_zone * stripes_per_zone + stripe`, where `stripes_per_zone`
is the physical capacity in bytes divided by the fixed stripe unit. Each 32-byte
value holds up to eight member CRC32C values in roster-slot order; unused bytes
are canonical zero padding. Creation and assembly reject version-5 rosters
wider than eight members. The protected index page binds the Store incarnation,
index UUID, prefix, page generation and checksum. A physical band relocation
does not change a key. Logical zone ordinals remain stable across pool growth.

The root's domain reserves every possible logical zone up to
`min(physical_zones - 1, 1024)`, including zones that can be added later. Formatting
provisions the full possible tree plus a 64-change COW reserve. A compatible
array therefore cannot acknowledge data and later discover that its checksum
index lacks room. Conventional metadata bounds, the maximum index arena, stripe
geometry and the existing zone-directory checkpoint limit are checked explicitly.
Version 5 no longer reserves or serializes a full per-stripe checksum vector in
the 192 KiB checkpoint. Each zone stores only its sealed-stripe count, along with
its existing state, band and partial-tail reference.

## Append and reset transaction

An append holds the native array mutex through these stages:

1. Validate the request, native zone resources, existing volume lease and current
   checksum-index membership epoch.
2. Bring the physical band into alignment, write/flush/read back new full stripes,
   and persist the new replicated partial-tail record.
3. Publish new checksum keys in batches of at most 64. Every intermediate root
   checkpoint retains the **old sealed count and old tail reference**. These
   keys are outside the readable stripe prefix.
4. Publish the final native checkpoint with the new sealed count, tail reference,
   zone state and already protected checksum root. Only then acknowledge success.

An exception fences the writer and requires reassembly. If interrupted before
the final checkpoint, recovery still exposes the old native write pointer and
old data. Some new checksum keys may be durable, but are not readable stripes.
A subsequent append first repairs physical pointer divergence, then overwrites
those keys before increasing the count. This permits appends larger than one
index batch without an unbounded transaction or a second independent authority.

Reset publishes count zero, an empty tail and the next existing zone generation
before physical reclamation. It does not erase every old checksum entry. Old
keys are ignored beyond the protected count and overwritten before later counts
expose them. Repeated reset/rewrite cycles therefore reuse a fixed key domain;
generation history cannot grow the tree indefinitely. Old unused entries may
remain physically present and are still covered by index scrub and reconstruction.

Finish retains the sealed prefix and tail; unwritten capacity remains logical
zero. Read, scrub, relocation and replacement obtain checksums from the index
one stripe at a time. Foreground reads verify the complete data shard covering
each requested range. Missing, rebuilding or checksum-failing data shards
trigger stripe reconstruction. Scrub still verifies all member shards and
parity. A missing committed checksum or noncanonical value is an
error, never permission to trust unverified physical bytes.

## Reconstruction and foreground service

The internal checksum index participates in the same page-by-page metadata
reconstruction as consumer block maps. Enrolling a new Store roster does not
make its auxiliary pages valid. Native data writes and zone commands remain
fenced until the checksum root's membership epoch matches the enrolled roster.
Reads can use verified surviving replicas. All indexes are prepared before
native data reconstruction completes or redundancy is reported restored.

The ublk opener performs this metadata preparation before testing native write
readiness and exposing the device. A paused data-copy job stays paused. CLI
`native-pause` completes enrollment/index preparation before pausing data copying;
repeating it cannot spin on an already paused job. `native-step` stays in the
same process until a checkpoint advances or the job pauses/completes, so volatile
page-verification cursors do not restart forever at the first page.

These are startup/offline administration semantics. They do not implement live
pool enrollment, asynchronous management or a fixed startup latency bound.

## Memory, capacity and remaining limits

There is no vector proportional to sealed stripes on version 5. The checksum
index uses a 64-page cache and a bounded arena bitmap. A write's temporary
checksum list is limited by the existing 1 MiB native I/O limit, and each index
publication contains at most 64 changes. The sparse-file scaling test stores
25,000 mirror stripe checksum records: their 200,000-byte contents exceed the
entire old checkpoint, while the native checkpoint remains below 4096 bytes.
It verifies HDD-only reopen, boundary data, growth and reset/key reuse.

This does not remove every resource limit. The native zone/volume directory,
pool directory, per-zone partial-tail buffers and reserved tail arenas retain
their explicit bounds. Index recovery walks reachable pages to reconstruct the
bitmap; it does not load every checksum value into a retained RAM map. Native
scrub and replacement may traverse stale entries as well as live ones. Metadata
page writes remain synchronous and replicated individually. Faster recovery,
range reclamation, batching, latency and sustained hardware performance remain
separate work; TCG/file-emulator timings are not production throughput claims.

## Commands and reproducible checks

```
taushora native-array-create-paged LAYOUT POOL ZONES MEMBER...
taushora native-inspect MEMBER...
```

Inspection adds `paged_checksums: true`, cached-page and allocator-byte counts,
and retained entry count for version 5. That entry count includes keys beyond
currently live prefixes after reset; it is not a live-data counter.
Ordinary native commands, pool attachment and block/ublk opening detect the
checkpoint version. A version-5 array can host either block-map format.

The native file, replacement, maintenance, pool, block file, GC-pressure, cache,
paired-pool and ordinary-filesystem harnesses accept `TAUSHORA_PAGED_CHECKSUMS=1`.
Combine it with `TAUSHORA_PAGED_MAP=1` where that harness supports paged block
formatting. Pass both through `sudo env` for VM tests. The XFS fixture keeps its
original 40 logical zones with version 5; the 39-zone adjustment applies only to
the preceding bounded native-checksum format.

Tests cover RAID5 widths 3–8 and RAID6 widths 4–8 with both physical sector sizes,
partial capacity, finite zone resources, reset/growth, maintenance and all
supported erasures; every persistence boundary of append/reset/finish/remap;
interrupted three-batch checksum publication; reconstruction of both paged
indexes; and independently degraded multi-group block volumes. Simulator,
process-restart, sanitizer and VM results retain separate scopes in the evidence
record. This format is not real-drive power-cut qualification or a complete
M0–M5 release claim.

### Tail reservation for large physical members

A newly created paged-checksum array with more than 1,024 physical bands uses
native checkpoint version 6. Each tail belongs to a logical zone. Version 6
places the checksum and block-map arenas after 1,024 pairs of tail slots,
which cover the entire logical zone number space, including future growth.
The version-5 address calculation reserved a pair for every physical band.
With 51,632 HC620 bands and a four-member RAID5 using 64 KiB units, the old
reservation was 19.30 GiB per drive. The new reservation is 392 MiB.

Reopening an existing version-5 array preserves its recorded index locations
and version. Version 6 uses the same tail records, checksums, replacement
verification and persistent root ordering. Readers supporting up to version 5
reject version 6. Relocating the arenas of an already populated array would
require a separate crash-recoverable migration.
