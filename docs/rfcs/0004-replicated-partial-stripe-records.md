# RFC 0004: replicated HDD partial-stripe records

Status: implemented and fault-tested. Native payload schema 3 supersedes schema 2.

The bounded checkpoint contains mapping/checksum metadata and a reference to each
partial stripe, rather than embedding its bytes. Each member reserves conventional
space after the checkpoint/maintenance region. Two fixed record slots per logical
zone hold alternating tail versions. Slot size is the full logical stripe size
plus framing overhead, rounded to 4096 bytes; capacity is reserved for the entire
physical zone count so exposing additional logical zones cannot overlap records.

A record binds zone index, logical generation, tail version and bytes inside a
CRC32C frame. Its checkpoint reference includes version, length and payload CRC.
Every member receives a complete copy and a persistence barrier before a metadata
commit can reference it. The previous referenced slot remains untouched. Empty
tails need no record. Versions advance on logical writes; reset starts a new
generation, so old records cannot resurrect data.

Sealing writes and flushes complete data/parity stripes first. Any remaining new
tail is replicated and flushed, then one metadata transaction publishes the
sealed checksums and new tail reference. Reclamation is implicit slot reuse only
after publication makes the previous version obsolete. The same dual-slot protocol
repairs a tail without overwriting its active record. Physical remapping leaves
the referenced tail unchanged until a subsequent publication replaces it.

Recovery uses only members: at least one referenced record must pass frame,
identity, version, length and payload-checksum verification. Ordinary reads can
use a valid replica; scrub requires all replicas. No cache or local configuration
is authoritative. Generic checkpoint member replacement does not copy these
records or native full stripes and must not be treated as native replacement.

This is a bounded replicated redo mechanism, not the final scalable metadata WAL.
Fixed reserved slots avoid a log-GC dependency for partial stripes. Mapping
checkpoints retain their existing size limit. Tests inject faults in record writes,
barriers, full-stripe writes and metadata publication, including member loss,
tail corruption, seal, reset, remap and consecutive rewrites.
