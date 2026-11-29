# RFC 0001: bounded experimental CMR checkpoints

Status: implemented laboratory format, version 1. **Not a production array
format and not an SMR placement implementation.** This RFC is narrower than the
release requirements in [durability.md](../durability.md).

The current implementation uses the incompatible descriptor extension in
[RFC 0002](0002-membership-and-file-devices.md), including membership authority
and maintenance pages. The original descriptor below is historical; its images
are rejected by the current implementation.

## Purpose and assumptions

Exercise the same C++ engine, codec, barrier ordering, parity implementation, and
recovery path under deterministic faults before introducing physical append-only
segments. The backend represents HDD conventional storage. External caches never
hold authoritative bytes. Each transaction writes a complete bounded checkpoint;
this intentionally incurs high write amplification. It is unsuitable for real
filesystem capacity or sustained-write benchmarking.

One synchronous writer owns a store. Callers must not construct simultaneous
writable stores over the same media; cross-process fencing is not implemented.
Membership is immutable. Devices must honor successful flushes; latent corruption
is detected by CRC32C, not cryptographic authentication. Up to one member can be
missing/corrupt for mirror and RAID5; the experimental RAID6 codec permits two.
An incomplete initialization is not a usable array.

## Byte encoding

All integers are unsigned, little endian. Strings and blobs have a u32 byte
length. IDs are nonempty, at most 128 bytes when creating a store. Parsers cap
string lengths at 256 and validate member counts before allocation. No C++
structure layout is written to media.

Every record has this frame:

| Offset | Field |
| --- | --- |
| 0 | u32 magic `0x54415553` |
| 4 | u32 frame version, currently 1 |
| 8 | u32 payload length |
| 12 | payload bytes |
| 12 + length | CRC32C of the header and payload |

Trailing bytes in a bank are ignored, but every decoded record payload must be
consumed exactly. A frame, descriptor, member slot and shard checksum must all
validate. This rejects misplaced valid shards as well as torn records.

Each member reserves two 256 KiB banks at byte offsets 0 and 262144. A bank's
first 4096 bytes contain a commit certificate; its remaining bytes contain a
preparation record. Generation `g` uses bank `g % 2`. The total logical checkpoint
budget is 192 KiB, independently enforced before any I/O. Capacity exhaustion is
an error; it does not trigger unsafe reclamation. The simulator's media-image
file wraps an identity and the durable bytes in the same frame; it is a test
artifact, not a crash-safe host file adapter.

Descriptor fields, in order:

1. Pool identity string, u8 layout (1 mirror, 5 RAID5, 6 RAID6), u32 member count.
2. u64 generation, u64 predecessor generation, u64 incompatible features (zero).
3. One member identity string per slot, in stable slot order.
4. u32 logical checkpoint length, u32 checkpoint CRC32C.
5. One u32 shard CRC32C per slot.

A preparation payload is u8 kind 1, descriptor blob, u32 member slot, shard blob.
A certificate payload is u8 kind 2 followed by the descriptor blob. Mirror uses
two full copies. RAID5 uses k data shards and XOR P. RAID6 adds Q with coefficients
`2^i` in GF(256), primitive polynomial `0x11d`. Data is split contiguously and
zero-padded to equal shard sizes. The descriptor records the unpadded length.
Checksums identify corrupt shards as erasures; reconstruction verifies all
available shards against re-encoding and checks the complete payload checksum.

The pool checkpoint contains a schema version, geometry, zone generations,
committed pointers/conditions/data, volume identities/modes/extent ownership,
conventional redo records/base map, and one optional resumable job. Its exact
encoder and decoder are in `src/pool/engine.cpp`. It validates disjoint ownership,
a free repair slot, geometry, lengths, modes and job progress before use.

## Commit protocol and crash boundaries

For each mutation, validate and encode a private copy of the next logical state.
The currently published state stays unchanged until completion.

1. Invalidate the inactive bank's certificate on **every** member, flushing each.
   The active bank remains intact throughout this phase.
2. Write each member's preparation and flush it. Do this for every configured
   participant before writing any certificate.
3. Write the identical certificate on every member, flushing each.
4. Publish the in-memory state and acknowledge only after all certificate barriers
   succeed. Any failed I/O poisons the writer until fresh assembly.

A valid certificate proves that all preparations previously passed barriers. It
is not merely a high generation number or a single valid payload. A crash before
any certificate preserves the old generation. A crash after some certificates
may publish the complete new state or preserve the old state if all new
certificate holders are lost. Such writes were not acknowledged. Once all
certificates were persisted, every permitted surviving set contains evidence
and enough shards for the acknowledged state. Old and new data never mix.

Before reusing a bank its old certificate is durably invalidated on all members;
interrupted writes cannot leave a certificate authorizing overwritten payload.
Reset, conventional overwrite, discard, destage, extent relocation, growth and
job progress use this same protocol. Reset publishes a new logical generation,
not physical pointer manipulation. This does **not** yet qualify physical SMR
reset recovery or the planned partial-stripe redo/seal transition.

## Assembly and operational behavior

Read both certificate locations on each supplied member. Reject duplicate IDs,
foreign membership, different pools, and conflicting certificates for the same
generation. Choose the newest certified generation only within this immutable,
serialized history. Never fall back to an older generation if the newest
certified checkpoint cannot be reconstructed. Decode shards by member identity,
not device argument order. Missing/corrupt preparations consume the RAID failure
budget. All recoverable reads are from the reconstructed, checksum-verified state.

Writable assembly requires the current certificate and preparation on **every**
member. Missing, corrupt or stale members yield read-only recovery. There is no
automatic stale-member promotion, degraded write, online replacement, repair, or
membership transition in this format. A scrub re-reads media and reports degraded
evidence rather than silently repairing it.

## Resource limits and next format

The laboratory limits are 128 zones, 192 KiB total checkpoint state, one reserved
logical repair zone, 32 live redo entries per conventional volume, and 1024
optional cached blocks. Limits are deliberately small and return explicit
backpressure. Pool and volume growth only adjust logical allocations within the
checkpoint budget. They do not add physical members or resize a Linux device.

The next format needs independent bootstrap/anchor redundancy, durable member
replacement and fencing, protected append-only partial-stripe logs, physical
zone remapping, checkpoint reclamation, multiple failure-domain groups, bounded
indexes proportional to configured limits, and real-device power-cut evidence.
Do not reinterpret this RFC's snapshot banks as that implementation.
