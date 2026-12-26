# RFC 0035 · Indexed write pipeline and packed Optane writeback

[RFC 0036](0036-shorafs-gc-slices.md) updates the relocation budget,
reserve loans and drain scheduling for large staging areas.

The [Linux and file-backed mount](../shorafs.md) keeps format 2 and the
existing HDD-only recovery contract. The previous [T1 policy](0034-shorafs-t1.md)
describes page ownership, clean-cache retirement, failure semantics and
the original 1 MiB append buffer. This change adds an opt-in pipeline
and replaces the large scratch scheduling and I/O rules.

## Data before reachability

`--pipeline-writes` enables an 8 MiB window for a single file. It accepts
aligned EOF writes and consecutive in-file overwrites from 128 KiB up
to but excluding 8 MiB. Overwrites require allocated bytes at least as
large as the file size and must end at or before EOF. Changing between
appends and overwrites drains the window. Readers see the pending bytes
between the original prefix and suffix. Only appends extend EOF. It has the
same ordering, idle drain and visibility rules as `--batch-appends`.
Both options require a write-back build. The two flags together select
the pipeline. Normal FUSE requests still take the same filesystem lock.

The [extent editor](../../src/fs/extents.cpp) keeps individual mappings
at most 1 MiB. If the placement plan stays in one logical zone, a single
index update can publish the full window. When a request exceeds the
native indexed I/O limit, the [array](../../src/array/stripe_volumes.cpp)
admits 1 MiB prefix writes followed by a final indexed write. On the
four-drive RAID10 with a 64 KiB unit, a full window consists of four
1 MiB prefixes and a 4 MiB final write. With array staging, the prefixes
can share a member run. Admission of the final indexed ticket forces
that batch ahead of the publication.

All tickets use the same volume lease and zone FIFO. Installation order
makes the mapping reachable only after the earlier data. A checkpoint
between them may cover unreachable bytes. The caller owns every request
through completion, including a rejected later admission. Array budget
pressure can retire earlier tickets before the entire window is issued.
The `pipelined` counter records admissions with an outstanding predecessor.
It does not count physical commands issued simultaneously to a single
sequential zone. Member write pointer ordering still applies.

A plan spanning different zones follows the original data writes, array
flush and separate index edit. The pipeline never joins independent zone
FIFOs. FUA, per-request durability and an absent lease preclude the longer
indexed operation. A successful file sync still requires the final native
barrier. An error on a full window removes only the last unacknowledged
request from the pending tail. Check sync errors for a shorter pending tail.

With this mode, GC can also evacuate up to 8 MiB into one destination
per publication. A group has at most 256 mappings. Verified bytes move
before the index update. Reclamation still requires a live-sector recount
and the reset barrier. The move timer includes selection, reads, writes
and publications. Barrier and remaining logical reset time are separate.
Physical resets can run later.

## Scratch slots and writeback

The FIFO and initial thresholds below describe the original pipeline.
See [adaptive drain scheduling](0036-shorafs-gc-slices.md) and
[grouped allocation](0038-shorafs-staging-groups.md) for current behavior.

On areas of 1 MiB or more, the slot allocator and loader group adjacent
slots into requests up to 64 KiB. Checksums remain per 4 KiB page.
Allocation is tentative until the entire request has been written. A
short or failed request cannot overwrite an earlier live slot. A fixed
FIFO of free addresses puts released slots behind unused slots. This
prevents a few recently recycled, scattered pages from immediately
fragmenting the next large request. The FIFO uses eight bytes per slot,
or 8 MiB for a 4 GiB scratch area, in addition to the live dirty map.

The initial dirty threshold is the minimum of 75% of the scratch size,
16 MiB plus 1/32 of that size, and 64 MiB. This limits how much data
a large scratch area can accumulate before the worker becomes eligible.
A sync drain over 50 ms halves the threshold only if it serviced at least
a quarter of that threshold. The floor is one quarter of the initial
threshold. A drain under 10 ms that exercised at least half the threshold
raises it by 25% up to the initial value. The hard space bound is unchanged.

The worker also services data aged 100 ms on large areas. One background
pass covers up to 1 MiB, while a synchronous drain under the pipeline
can combine up to 8 MiB of contiguous data. Smaller areas retain the
earlier age and pressure rules. Both worker and foreground publication
take the filesystem lock. These are scheduling thresholds. They do not
guarantee a maximum latency.

## Packing separate ranges

[RFC 0038](0038-shorafs-staging-groups.md#publishing-a-verified-prefix)
allows verified prefixes and placement under reserve pressure.

With the pipeline and at least 1 MiB of staging, the
[drain](../../src/fs/staging.cpp) can combine up to 64 updated ranges
within 16 MiB of one file. The packed data is bounded by 4 MiB and the
pass budget. The chosen region must have complete allocated pages and
verified CRC checkpoints in every old extent, at most 256 old records,
sufficient metadata slots, space outside the GC reserve and a single
destination zone. Otherwise the existing contiguous or dense drain
applies.

The loader checks every dirty page before publication. The edit maps the
packed bytes in ascending logical order and retains unmodified intervals
as slices pointing to their original physical data. Clean gaps consume
no new HDD space. New links and the inode change together in the final
index update. The hot stream accounts only for rewritten regions. The
worker releases slots only after success. Unauthenticated data, partial
final pages and holes cannot enter this path.

## Tests

[Software fault injection](../../tests/fs/staging_test.cpp) exercises
append and overwrite prefix interruption, lost scratch, dense and disjoint publications and
checkpoint interruption. Recovery checks a complete mirror and each
single survivor. Separate tests cover array staging on and off, combined
slot errors, ring reuse, retained gaps and degraded RAID10 readback.
[Evacuation cuts](../../tests/fs/gc_test.cpp) interrupt relocation of
a multi-extent survivor, the reset and subsequent writes. They check
both degraded reads and resuming the interrupted collection.
The [hardware study](../shorafs-capacity.md) records the policy changes
between runs and separates foreground writes from explicit sync latency.
