# RFC 0003: native stripe placement and pointer divergence

Status: implemented simulator protocol. This separates native data
placement from RFC 0002's bounded CMR metadata checkpoints.

The placement rules remain current. The embedded-tail schema described below
is historical: [RFC 0004](0004-replicated-partial-stripe-records.md) replaces it
with schema 3 and fully replicated outboard partial-stripe records.

## Authority and geometry

Each metadata member has a matching zoned data adapter with the same persistent
identity. These are separate address spaces in the simulator; a physical-device
adapter must map them to reserved conventional and sequential regions of that
member. Mirror, RAID5 and RAID6 use a fixed member roster and stripe unit.
Full stripes occupy consecutive, sector-aligned positions in a physical zone
on every member. Checksums identify erased/corrupt shards before reconstruction.

Each logical zone records its generation, condition, physical band, sealed stripe
checksums and a partial-stripe tail. The complete mapping and tail are currently
protected by the CMR checkpoint codec. This bounded tail mechanism establishes
ordering correctness; the separately replicated, scalable HDD partial-stripe WAL
from the roadmap is still required. Full-stripe data is outside the checkpoint.

Logical capacity is the number of complete physical stripe units times the
number of data members. Logical zone length rounds up to a power of two; its
unused capacity tail reads as zero. Finishing a zone preserves its valid-data
length, while reporting a full write pointer. Reset increments the logical
generation and removes the old band mapping before physical reuse.

The native payload schema is version 2. Named volumes contain ordered logical
zone indices; each zone has at most one volume owner. Growth appends free, empty
zones to the extent list, so physical contiguity does not affect exported logical
addresses. Pool growth exposes more existing bands while retaining a spare;
adding a new redundancy group is a separate, unimplemented operation.

## Write and recovery ordering

1. Validate sequential position, zone resources and bounded metadata capacity.
2. Combine the protected old tail with new bytes. For each completed stripe,
   write every shard at the expected physical pointer, then flush every member.
3. Publish the new mapping, checksums, condition and remaining tail through the
   CMR commit protocol. Only this publication makes the new bytes visible.
4. A successful small write or flush already has HDD protection even if no full
   physical stripe was produced. A crash before publication retains the old
   logical state; a committed state refers only to flushed shards.

Physical pointers can advance independently of data durability. Recovery never
derives logical progress from them. Before another append, compare each reported
pointer with the committed sealed length. If they differ, reconstruct committed
stripes into an unreferenced spare band, flush and verify them, then atomically
publish the new band mapping. Only afterwards may the old band be reset.

Unreferenced bands are reusable because the last authoritative checkpoint has
no references to them. A crash during copy leaves the old mapping intact and an
unreferenced destination; a crash after mapping publication leaves an unreferenced
old band. Repeated recovery may redo copy work without changing visible data.
Reserve at least one physical band and one active-zone slot for this operation.

All mutation is synchronous and serialized. Degraded assembly permits reads,
including tail reads and checksum-directed stripe reconstruction, but no writes.
Any failed mutation poisons the live instance; reopen from durable state before
retrying. Physical reset does not imply zero-filled media. Logical valid ranges
and generations provide zero-read and cross-zone isolation guarantees.

`repair_zone` forces the same copy-and-publish sequence after checksum-directed
reconstruction; readback checks require every destination shard to be valid.
Scrub reports a bad shard even when ordinary reads can reconstruct it. This is
not physical member replacement: the generic CMR checkpoint replacement protocol
alone cannot authorize new membership for outboard native data.

## Required tests and remaining integrations

Exercise every pointer, shard-write, barrier and metadata-publication boundary;
after recovery compare with an independent logical byte oracle. Combine crashes
with each supported member-loss set. Test remapping crashes, stale bytes after
reset, partial tails, finish, unequal pointer progress and checksum corruption.

This layer does not yet qualify a Linux physical-device adapter, filesystem
frontend, multiple redundancy groups, concurrent physical rebuild, scalable WAL,
or conventional translation atop physical segments. Those remain M0–M5 work.
