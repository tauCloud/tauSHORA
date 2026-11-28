# RFC 0010: bounded native multi-group pool

Status: implemented experiment, not a production disk format.

`NativePool` adds a protected HDD directory over independent `NativeArray`
groups. Mirror, RAID5 and experimental RAID6 groups may coexist. A volume has a
stable UUID and an ordered list of whole-zone extents. Its protection layout,
member width, sector size, zone length and capacity remain fixed across growth
and migration. Different groups can have different numbers of zones.

## Authority and ownership

The first group is the catalog anchor. Four of its native zones back a
`BlockVolume` holding 17 conventional 4096-byte blocks; its remaining zones form
the group's data volume. Additional groups dedicate all their native logical
zones to data. Reserved native volume names bind the pool UUID, group UUID and
role. The initial native volume directory is published atomically, preventing
concurrent creators from claiming different pieces of the same group.

All supplied groups must have disjoint member identities, including members
pending replacement. Pool data and catalog views retain exclusive native volume
leases. File adapters additionally retain host-local writer locks. A read-only
catalog fences every pool mutation, including data writes and zone resets on an
otherwise healthy group. A data group's own read-only state fences its writes.
The reserved native volumes are internal: operating on them with raw native or
block CLI commands after closing the pool can violate the pool contract.

The catalog requires its anchor group's protection budget. Loss beyond that
budget makes the whole pool unavailable. An unavailable non-anchor group affects
its mapped extents; other extents remain readable. Whole-volume zone reports and
strict pool scrub require every referenced/committed group respectively. This is
not a replicated catalog across independent groups.

## Directory transaction

Block zero contains a framed root pointer with format version, pool identity,
sequence, selected bank and bank checksum. Two eight-block banks hold framed,
checksummed directory snapshots. To publish:

1. Validate and encode the next directory, retaining the previous active bank.
2. Write the inactive bank through the protected conventional translator, flush,
   and compare its readback with the intended bytes.
3. Publish one root block, flush, then replace the in-memory directory.

Only the root-selected bank is authoritative. Corrupt roots/banks are errors,
not permission to roll back acknowledged changes to an older snapshot. An
uncertain publication poisons the current pool object; reopen from members
before further mutation. A zero root during initial formatting is resumable.

The bounded limits are 16 groups, 64 volumes, 1024 extents in total and a 32 KiB
encoded directory. The encoded-size limit can be reached before the count
limits. These are explicit experimental limits, not paged or scalable metadata.

## Enrollment and allocation

A new group must be writable, empty, unowned and idle. Its native binding is
committed before catalog membership. Interrupted enrollment can retry with the
same bound candidate; an already committed but omitted candidate can reattach.
Existing extents and UUIDs never change during enrollment or volume growth.

Allocation chooses compatible writable groups with the fewest assigned zones,
retaining at least one unallocated compatible zone for migration. New extents
are reset before catalog publication. Orphan data from an interrupted allocation
or cancelled move cannot become visible without that reset. Allocation and
growth validate the complete next directory before preparing any new extents.

CLI `--group` separators identify candidate member sets. Native member UUIDs and
HDD bindings determine authority and permit reordering both groups and members.
Automatic partitioning of an arbitrary flat device list is not implemented.

## Cross-group movement

A durable job reserves one destination and records source volume/zone,
generation, write pointer and state. Only that source logical zone is frozen
for mutation, including while paused. Reads and unrelated-zone writes continue
between steps. Destination protection and geometry must match the source.

On the first step after start/reopen, reset the destination. Copy at most the
requested logical byte quantum (sector aligned, at most 1 MiB), then run a
separate incremental readback comparison against the frozen source. A completed
copy is given the source's zone state. One catalog publication switches the
extent and clears the job. Logical generation remains unchanged; subsequent
reset increments it. Full zones copy their capacity, including zero-filled
unwritten bytes, and remain full after promotion.

Copy/verification cursors are volatile: reopening repeats the unfinished zone.
Pause and cancellation are durable. Cancellation releases only the destination
reservation. The old source is never reset before promotion; afterward it is
unallocated and reset before reuse. A copy failure poisons the current pool
object without invalidating the last committed source mapping.

This RFC defines explicit zone movement. The opt-in directory-v2 extension in
[RFC 0022](0022-persistent-pool-balance.md) schedules these moves automatically. The quantum
bounds logical copy bytes, not total RAID/CMR/GC I/O or latency. Strict shared
resource admission, bounded foreground GC and scheduling remain outstanding.

## Validation and remaining integration

The simulator injects crash-before, crash-after, torn, dropped and I/O-error
faults at enrollment, allocation, growth, move start/promotion/pause/cancel and
pool-format persistence events. It checks acknowledged data and identities
against independent byte oracles, with independently rotated maximum-loss sets
in the two committed groups. The separate-process file test enumerates all
maximum-loss combinations across three groups: 8 mirror, 27 RAID5, 216 RAID6.
It also covers reordered discovery, missing-group isolation and restartable
migration. See the exact runs and source manifest in [VM validation](../vm-validation.md).

The pool has core and CLI interfaces plus the [RFC 0011 VM zoned export](0011-pool-zoned-frontend.md).
It is not yet a general backing interface for translated user volumes. Earlier
filesystem tests exercise single NativeArrays; they do not qualify filesystem
growth onto a newly enrolled pool group. That growth qualification and live pool
administration remain separate gates.
