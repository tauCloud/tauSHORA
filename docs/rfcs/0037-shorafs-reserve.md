# RFC 0037 · Protecting append space during shoraFS writeback

This updates the [incremental collector](0036-shorafs-gc-slices.md)
for mounts using `--pipeline-writes` on volumes of at least 20 zones.
It changes neither the disk format nor the sync contract. A successful
sync still requires all staged data to reach the HDD array.

## Problem

The [previous soak](../shorafs-soak.md) found two slow syncs after
8 MiB of overwrites. Only 6.60 and 5.43 MiB remained above the reserve
at the preceding sample. Waiting until all ordinary space was used
left a gap where the next write could not fit and incremental collection
would not start. A large amount of garbage could also be stranded in a
source with a few sectors still writable. The old collector required
a full live source for incremental work and for reserve loans.

## Start before the next publication

Use the same [dynamic reserve](0028-shorafs-batch-gc.md) and measure
ordinary space as unallocated append capacity minus that reserve.
The worker may start one turn when ordinary space falls to one
sixteenth of a zone, capped at four pipeline windows. On HC620 RAID10
this gives 32 MiB of lead for 512 MiB logical zones and 8 MiB windows.

If the first placement attempt fails at the hard reserve, include
the pending physical request in the lead, capped at one window. This
matters when the window exceeds one sixteenth of a small zone. The
allocator can help with one turn, then must replan from current write
pointers before attempting a loan. A background turn still releases
the shared guard between publications. The 1–8 MiB turn budget and
256-record cap are unchanged.

## A source with a writable tail

Let C be the zone capacity, L its live sectors and T its unwritten
sectors. A live partial source qualifies only when
`L + T <= floor(C / 2)`. This counts every possible future append
to the source. Appending consumes a sector of T for each new live
sector. Invalidating old mappings can only reduce the sum. A reset
starts a new generation and no plan survives the unlock.

A loan still leaves at least half a zone contiguous in its destination.
A different full source may justify the loan if its live data fits
after the loan. A different partial source must pass the stronger
test above. Neither case depends on space that the incoming write
might invalidate. A GC turn checks that the current live data fits
one destination, publishes at most one group and discards its plan.
The next turn can change targets. Before releasing a source, an
independent traversal must agree with live accounting and find no
references. The native barrier and physical reset ordering still apply.

When neither ordinary placement nor a safe loan is possible,
synchronous collection remains necessary. For example, a 256 KiB
source with 124 KiB live and 8 KiB unwritten exceeds the maximum
by 4 KiB. A caller cannot assume those eight KiB stay unused.
[Regression and crash tests](../../tests/fs/gc_test.cpp) cover both
sides of this boundary, a staged drain after a partial turn, loss of
scratch, degraded reopen and interruptions of a sync that moves data
and releases a partially filled source.

## Unmount counters

- `gc_early_slices` counts productive turns begun with ordinary
  space remaining. `gc_partial_slices` counts turns selecting a
  live source with a writable tail. The counts can overlap.
- `gc_loans` and `gc_borrowed_bytes` count placements and bytes
  granted from the reserve. `gc_partial_loans` counts those justified
  by a partial source.
- `gc_sync_blocking` counts synchronous collection attempts during
  successful filesystem syncs. Several attempts may belong to one sync.
- For the slowest fallback, `gc_blocking_request`, `gc_blocking_free`
  and `gc_blocking_tail` give the request size, total append space
  including reserve and largest available tail before collection.
  `gc_blocking_moved` reports bytes relocated by that attempt. These
  four byte counts are zero when no fallback occurred. They describe
  a single attempt, which can be part of a longer call.
