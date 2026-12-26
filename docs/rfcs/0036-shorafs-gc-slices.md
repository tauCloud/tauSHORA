# RFC 0036 · Yielding between relocations and pacing dirty data

[RFC 0037](0037-shorafs-reserve.md) updates when the worker starts
and how sources with writable tails can qualify for incremental GC
and reserve loans.

This extends [the write pipeline](0035-shorafs-pipeline.md). The file
format, scratch ownership, physical reset policy and HDD durability of
a successful sync are unchanged. The worker and FUSE operations still
share one mutex.

## Collection while clients are active

Previously the [maintenance worker](../../include/tau/shora/fs/maintenance.hpp)
waited for an idle interval before starting collection. A stream could
consume all ordinary space before the worker got a turn. The next
allocation then waited for a whole victim.

With `--pipeline-writes` on a volume of at least four zones, publication
of new mappings makes a collection check eligible during foreground
activity. The worker alternates dirty drains with eligible GC checks.
It drops the guard between turns, waiting 1 ms when work remains or
staging is busy. The ordinary idle interval is 25 ms. This is a yield
point, without a hard latency guarantee.

A [collection turn](../../src/fs/gc.cpp) selects at most one victim.
A fully dead zone can be released immediately. A live source must be
full and at most half live. A full source cannot receive further appends.
The collector must find space for **all** of its live bytes in one
destination before copying any of them. One publication covers up to
256 mappings and a sixteenth of the zone capacity clamped to 1–8 MiB.
That gives 8 MiB on the four-HC620 RAID10.

Each turn verifies the source bytes and publishes replacement locations
using the usual data-before-index ordering. If work remains, it returns
with both zones allocated. No iterator, destination reservation or list
of future writes crosses the unlock. The next turn reads current write
pointers, identifies live mappings again and can select a different
victim. A foreground overwrite can supersede both relocated and unmoved
bytes. A crash between turns needs only normal index recovery. Before
release, a complete live-sector recount must agree with cached accounting
and find no references to the victim. The native reset barrier remains
mandatory.

## Resuming a sealed Format 3 source

When the next turn selects the same sealed source and generation,
reuse up to 65,536 pairs of inode number and logical byte offset
from the previous sort. The hints contain no physical location, tree
slot or reserved space. Ordinary turns allow 512 probes and 256 matches.
For a single sealed tree source, a writeback worker can match up to
one append limit of 4 KiB pages with twice that many probes.
Stop resolving keys when their physical bytes reach the destination's
publication budget. A mapping that straddles this limit stays atomic.
Leave later keys for the turn that might actually move them. An unlink
in the meantime must still invalidate the corresponding hint.
Resolve each key from the current inode and tree root. The extent must
still start at that offset in the selected source and generation.
Validate its new length, bounds and checksum before publication.
Recompute temperature, destination and available capacity on every
turn. A change of victim or generation discards the hints.

Staged writeback can leave a prefix at a known offset and new fragments
elsewhere in the same sealed source. Multiple edits can split a source
before relocation ends. Record up to 256 new logical starts across those
edits within the same 65,536-key budget. Allocate the extra 4 KiB only
when needed. Make the starts visible only after a successful edit. Keep
the original plan first. If no original key resolves on a later turn and
the retained count fits the remaining probe budget, sort and deduplicate
the extra starts once, then look up each unique mapping. Use the results
only when their total physical bytes exactly match the remaining live
count. Otherwise enumerate the tree in the same turn. Missing, stale or
excess keys can force discovery even on a small edit. On the admin
socket, `gc_fragment_plans` counts exact plans,
`gc_fragment_fallbacks` counts failed attempts, and `gc_full_plans`
counts all full discovery walks including those fallbacks.

Even if the running count reaches zero, require the independent full
reference audit before issuing the native reset. No recovery step depends
on this state.
The [regressions](../../tests/fs/gc_test.cpp) cover a split, a completely
stale list, truncate, deletion and slot reuse, and a simulated cut and
mirror loss during a resumed publication. They also cover 64, 65, 256 and
257 new starts, an interrupted final audit and cold recovery without staging.

## Reusing the final audit for the next worker turn

When dirty staging reaches its active threshold, the final count for a
sliced writeback collection can also record logical keys for one other
sealed source. Pick the least live of the full, partially dead sources
that did not receive relocated data. This step has no effect on the
next victim selection. Finish counting every reference even if allocation
fails or the key list overflows. A list of at most 65,536 records needs
up to 2 MiB of temporary sort space. Order it by temperature and physical
address, then discard those two values. Reuse the ordinary 1 MiB key
buffer. Keep the list only after the full count agrees and the reset
has been accepted.

The next collection plans normally. Only a writeback turn that selects
the same single sealed source and generation can reuse these keys. A
selection mismatch discards the list. Each surviving entry still needs
a current mapping, a fresh bounds and data check, a new destination and
the independent final count. `gc_predictions` counts prepared lists.
`gc_prediction_matches` and `gc_prediction_misses` measure selection,
so a match can still lead to a stale key or a full walk. At most one
list can be awaiting selection. Tests cover a different victim after
a drain, a rename between victims, interrupted publication, and the
reference audit after a matching prediction.

## When to start and when to help

The first hardware variant began copying at one third of a zone above
the reserve. It sometimes copied data the next stream pass would
invalidate. It could also keep lending space while relocation fell behind.

The revised policy keeps that lead only for pipelined volumes with 4–19
zones. At 20 or more zones, where [reserve loans](0028-shorafs-batch-gc.md)
are available, it waits until free append space reaches the dynamic
reserve. If ordinary placement fails on the first attempt at the hard
reserve, the allocating thread can do one bounded turn. When that turn
makes progress, placement restarts with fresh write pointers. The
eligibility check and ordinary placement rules still apply.

A pipeline loan of up to 8 MiB stays contiguous in a single tail with
individual checksum extents of at most 1 MiB. It must leave at least
half a zone free and enough room for all current live bytes of a
different full source. The proof cannot count any space that the
incoming update might free. If placement and a safe loan both fail,
synchronous collection remains possible. The pipeline limits each such
attempt to one whole victim. A request can still wait for several
attempts. Explicit collect and batch operations retain their full
collection semantics.

## Dirty backlog

For scratch areas of at least 16 MiB, start the worker at 8 MiB dirty.
Both packed and ordinary drains of at least 512 KiB measure elapsed
time per MiB. Each sample is clamped to 1–100 ms/MiB. The first sample
initializes the estimate. Subsequent samples have weight 1/8. The
trigger is 100 ms divided by that estimate, rounded down to whole
pages and clamped to 4–8 MiB. This is a scheduling target. It excludes
the final HDD barrier and cannot predict every seek or GC pause.

A busy pipeline worker can drain up to 2 MiB at once. If dirty bytes
already exceed the trigger by at least 2 MiB, a new eligible overwrite
first helps drain one group of up to 1 MiB. The ordinary hard capacity
check still runs. A sparse group can be smaller, so the trigger plus
2 MiB is not a hard limit. Read or publication failure retains the old
overlay. If the drain succeeds and the next slot write fails, the
earlier group remains published and the new update is rejected.
Smaller areas retain the previous feedback and age rules.

## Interpreting unmount counters

- `gc_slices` counts productive incremental turns. `gc_assists` counts
  the subset run by the allocating thread. `gc_yields` counts turns
  ending after a publication with references still to move.
- `gc_blocking` counts placement fallback attempts, including attempts
  that find no victim. The slice and fallback maxima are per turn, not
  per syscall. Explicit GC is outside those two counters.
- `gc_read_us` and `gc_publish_us` are subsets of `gc_move_us` for
  completed work. The latter also covers selection, sorting, copying
  and accounting. Barrier and remaining logical reset durations are
  separate. Physical reset work may continue asynchronously.
- `paced` counts extra drains before a new eligible write.
  `cost_ns_per_mib` and `threshold` are final values, not peaks.

[GC tests](../../tests/fs/gc_test.cpp) interrupt both assisted writes
and a two-turn evacuation. They also interleave a wide loan and an
overwrite with a partially relocated source. [Scratch tests](../../tests/fs/staging_test.cpp)
separate a failed read during pacing from failure of the next slot write.
