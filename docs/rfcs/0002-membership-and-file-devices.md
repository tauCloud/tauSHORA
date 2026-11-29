# RFC 0002: persistent adapters and checkpoint member maintenance

Status: implemented experimental format. This extends the bounded CMR checkpoint
store; physical native rebuilding is implemented separately by [RFC 0007](0007-online-native-member-rebuild.md).

## Persistent regular-file devices and fencing

A file device has two 4096-byte bootstrap pages followed by the device address
space. Its bootstrap contains a format tag/version, random persistent UUID,
logical byte size and data offset, inside the common CRC32C frame. Creating a
device uses exclusive creation; both bootstrap copies and the parent directory
are fsynced before success. Opening never initializes or truncates anything.
The adapter rejects symlinks, hard links, nonregular files, inconsistent headers
and unexpected file lengths. Device paths may change without changing UUIDs.

Read-only opens acquire a shared nonblocking flock; write opens acquire an
exclusive nonblocking flock. These are host-local cooperative locks, not remote
host fencing. Each opened Device also offers a single Store writer lease to
prevent accidental writers sharing the same adapter instance. Store is movable
but not copyable. Read-only assembly may coexist with the owning Store through
the same adapter, but cannot issue maintenance or data writes.

## Descriptor extension and authority

New descriptors use incompatible-feature bit 0, a random pool-incarnation UUID,
membership epoch, most recent transition sequence, and previous member roster.
Initial membership has epoch zero. Repair without changing identities increments
the checkpoint sequence but not the epoch. Replacing one or more slots increments
the epoch by one and records the old roster and transition sequence. Width and
layout never change. Replacement count cannot exceed the layout failure budget.

Commit certificates retain RFC 0001's meaning: every shard in the stated roster
passed a persistence barrier before the first certificate was written. A new
membership certificate therefore proves the new complete protection set exists;
it is not inferred from a numerically large epoch. The pool-incarnation UUID
prevents independently created arrays with the same display name being merged.
Conflicting rosters within one epoch, conflicting certificates within one
sequence, regressing epochs and inconsistent adjacent-epoch ancestry fail closed.
Retired members carrying older evidence from the same incarnation are quarantined.
Unknown nonempty/foreign devices are rejected unless a valid maintenance intent
names them. Empty devices may be supplied but are not enrolled automatically.
Checksummed certificates carrying unsupported descriptor features fail closed;
they must not be discarded to permit fallback to an older generation.

This is an incompatible experimental descriptor change. Version-1 laboratory
images without the feature extension are rejected rather than silently upgraded.

## Bounded resumable maintenance

Two 16 KiB maintenance pages follow the checkpoint banks. A maintenance record
contains the exact base and proposed descriptors, a monotonically increasing
progress version, phase, member cursor, and byte offset. It is checksummed and
replicated with barriers on every proposed member. The proposed state has the
same logical payload as the base; foreground mutations are frozen for this
bounded checkpoint operation. This does not satisfy the later requirement to
continue unrelated physical zones during a large SMR rebuild.

1. Validate the recovered base, proposed roster, destination capacity and identity.
   New replacement devices must be empty. Every proposed member must be present
   and exclusively opened. Persist the initial intent on the proposed roster.
2. Invalidate each proposed member's inactive-bank certificate with a barrier.
   Keep the active base generation untouched.
3. Write preparations in bounded chunks. Flush a chunk before publishing progress
   to the alternating maintenance pages. After restart verify every prefix that
   progress would skip; restart copying if its bytes do not match the canonical
   reconstruction. Progress is a hint, never data authority.
4. Read back and verify every new preparation against its exact descriptor and
   checksum. Publish certificates with barriers, one member per step.
5. Only after all certificates exist does writable assembly resume. An interrupted
   publication can be completed from a surviving certificate plus all new
   preparations. A fully published generation supersedes its maintenance intent;
   stale journal pages do not resurrect a completed job.

When resuming publication, assembly finds the first member without a matching
verified preparation and certificate. It does not trust the journal's member
cursor or unconditionally restart at member zero. This permits a separate process
for every `file-step` or enrollment step: already published members cannot prevent
the remaining members from receiving their certificates. Tests reopen after every
individual step for both same-roster repair and member replacement.

Progress versions are local to one intent. When the first record of a subsequent
job coexists with the previous job's final record, the job based on the current
certificate takes precedence over the job that produced it. Conflicting
proposals based on the same certificate still fail closed.

Old members remain untouched if removed from the proposed roster. A crash before
new commit evidence exposes the old logical payload; after new evidence it exposes
the same payload under the new roster. Losing the replacement before completion
does not promote an incomplete destination. Acknowledged replacement restores the
full advertised fault budget. During degraded repair, additional failures can
exceed the old array's remaining protection; no extra-failure guarantee is implied.

Tests must stop at every maintenance write/barrier, reopen from durable bytes,
check the logical payload, resume with the named destinations, and verify loss
of any allowed members after successful completion. A replacement certificate
must never authorize a partly rebuilt shard. Corrupted progress and reattached
old members need explicit cases, as do two simultaneous RAID6 replacements.

The fault suite covers 1,505 interrupted replacement/resume scenarios in addition
to ordinary checkpoint fault tests. Separate tests cover consecutive jobs,
copied-prefix corruption, stale member reattachment, two-member RAID6 replacement,
writer exclusion, process restart, and independent file bootstrap recovery.

RFC 0007 extends maintenance with a bounded, checksummed payload suffix so a
native member can be enrolled with an explicit pending-data-rebuild annotation.
The unchanged-payload rule above still applies to ordinary checkpoint repair and
replacement; annotated enrollment must not be mistaken for restored native data
redundancy. Initial intents reach retained members before new destinations.
