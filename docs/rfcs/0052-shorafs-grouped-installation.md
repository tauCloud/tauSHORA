# RFC 0052 · Grouping scattered log writes

**Status** · Implemented for bound Format 3. No hardware qualification.

## Cost

Use the [fragmented trace](../shorafs-logged.md#fragmented-overwrites).
First price redirects. Even if adjacent packs share all their index
paths, releasing each pack separately needs durable native pointers,
checksums and tails, then readback. The log alone cannot reconstruct
a misplaced shard. For N pages, P distinct file pages and C member
checkpoints, estimate seconds as

    (N + 2P) / 64000 + 0.18 C

One RAID10 member writes and reads half the data and all the index at
250 MiB/s. Allow 180 ms per checkpoint for other service (168 ms
median after subtracting transfer in the first 128 full turns).
Assume contiguous index I/O. Omit CPU, log I/O, extra fragmentation
and changes to the tree shape. The second-half unions give these estimates.

| N | P/N | Redirects, pages/s | Keep images, pages/s |
|---:|---:|---:|---:|
| 7,713 | 2.99 | 6,421 | 7,553 |
| 33,400 | 1.61 | 8,738 | 14,020 |
| 65,422 | 0.98 | 11,078 | 20,408 |

Allow one native checkpoint per 4,096 redirected pages, including
the index in the last. Keeping images needs one checkpoint. At
16,384 pages even charging 2.99 gives 8,330 pages/s against 5,339
for the whole old trace. Use this size, four 16 MiB packs, with one
bounded native ticket. The [measured trace](../shorafs-logged.md#grouped-installation)
gives 12,033 pages/s, 1.78 index pages per overwrite and a 1.78 s
maximum turn. Stop here to limit memory and time to the next turn.

## Rejected log extension

A redirect needs more than an address. For an aligned overwrite of
an existing mapped page at unchanged EOF, allow six u64s (source LSN,
inode, offset, LBA, generation and modification time), mode and page
CRC32C, 56 bytes. Limit a table to 65,536 records, 3.5 MiB per bank.
Two sorted RAM arrays at 64 bytes per entry need 8 MiB. Reserve
two alternating banks per leg, 7 MiB plus framing, with sequence,
log anchor and digest. Switch both heads on each leg only after native
verification and bank barriers. Then release whole image segments
through that anchor.
Retain the bank through verified index publication and both head
updates. A ring record behind newer images alone cannot free a prefix
and also survive subsequent wraps.

Replay the selected bank before the suffix. Look up the latest inline
image or mask, then the redirect, then the base. Verify generation,
native data and page CRC for a read or partial replacement. Keep even
hidden entries charged and pinned like direct references. The old
mapping stays live until publication. Exclude both source and target
from reset, including a zone with only redirected data. Drain before
GC, direct writes, namespace edits or clips. Scrub and repair would
need to walk the bank as well as the graph, reconstruct and verify
every pack before release and preserve logical addresses through
native repairs. Loss of one leg still permits only known-current
read-only recovery. This saves ring capacity but adds another durable
root and still needs a larger index edit. Reject it.

## One contiguous installation

Keep [RFC 0047](0047-durable-write-back-log.md) ordering. Freeze a
FIFO prefix of inline overwrites. Stop at a zone end. Sort once,
combine the data into one consecutive range and include its LBA,
byte count and CRC in the same context as the new root and both
anchors. No intermediate durable pointer. Flush all data and compare
all CoW pages before certification. Check the published paths,
all sealed shards including redundancy, every tail copy and the
whole range CRC before releasing either head. A partial segment
stays charged. With a lagging floor, repeat range verification on
writable restart. Before certification the old checkpoint and all
images suffice, even if a band needs remap.

Reads, replacements, log sync on every leg and clean cache pins
keep their existing rules. A racing replacement pays its own charge.
No pack is reachable only through the log. Old mappings remain
protected until the switch. Collection drains first, then checks for
zero live references before reset. Scrub, read repair, offline repair
and mirror loss use the ordinary bound paths. Explicit drain installs
everything. Detach still verifies both banks.

## Limits and shutdown

Require a file arena of at least 49,152 pages. Take up to 16,384
inline pages, counting hidden versions. Include aligned overwrites,
appends, attribute edits at unchanged size and up to 8,192 new regular
files. Keep the 128-file limit for changes to existing content. Charge
a fresh inode once for its new name, including when its first page
follows in another frame. With no removals or orphans, new inode
numbers extend the chain above its old head.
Seal their links in increasing order before checking the exact edit
and switching the namespace. Stop at other namespace or range edits.
A short prefix beginning with a create and its first inline append
can also group fresh files under the ordinary 1,024-frame limit.
Require the conservative index fit for that prefix.
Keep recovery, carry, orphan and inline append burst limits. A direct
overwrite stream can leave a prefix of inline overwrites on the same
inode. Group that prefix even with very few survivors. Stop before
the references. Above 4,096 pages allow one extra page per free overwrite
credit. Take the minimum of free frames after copies, data pages after
reserves and free slots divided by 25. Respect the ring, zone, native
queue, buffer and checksum bounds. Grouping never funds admission.
Only one private file edit on a checkpoint-only writer can use
393,216 changed keys and 49,152 CoW nodes. Count the exact radix
union including leaf moves. Leave the old pages and a spare path.
On refusal halve the cap down to 4,096, then use the usual fallback.
No native writes on refusal. No larger journal record or replay overlay.

A direct waiter can cancel the private trial before the namespace
switch. Retry at ordinary width. After the switch reserve the usual
queue of up to 16 MiB. Sync covering a queued reference still waits
for its native barrier. Count hidden references through retirement
and cap direct rewrite replay at 128 MiB. Release the guard for member
work and between 128-record slices. The [stream model](../shorafs-logged.md#grouped-installation)
keeps the same longest waits. A request arriving during publication
can still wait for the rest of that turn.

After the last request, ordinary close may stop a group between
operations, including between 1 MiB metadata windows. Join submitted
I/O. Without a queued dependency commit the outstanding log suffix,
leave the floor and discard the entire session. A certificate may have
won the race. Recovery selects the root and rechecks any unreleased
pack. Finish queued dependencies, certificate fanout and floor updates
once started. Explicit drain at unmount forces grouped worker turns
until the suffix is empty. It never interrupts. No device deadline.

Use RFC 0047 version 5 in heads, frames and the geometry tag. Insert u32 5
after the binding sequence and before alignment. Bound filesystem
context 6 replaces 5. The detached format stays at 3. Reject previous
bindings and logs. Drain and detach with the previous writer first.
