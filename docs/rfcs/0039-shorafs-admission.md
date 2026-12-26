# RFC 0039 · Advancing shoraFS collection during write admission

The [previous stress test](../shorafs-concurrent.md) found 175 slow
client calls in 26 phases. All 26 recorded live relocation. Even with
512 MiB of scratch, the allocator could exhaust the **contiguous**
budget above the half-zone loan floor. Waiting for a complete
evacuation under the shared lock also delayed unrelated clients.

This change extends [incremental collection](0036-shorafs-gc-slices.md),
[reserve loans](0037-shorafs-reserve.md) and [grouped staging](0038-shorafs-staging-groups.md).
It keeps the disk format, sync contract and opt-in write pipeline.

## Admission and recovery of space

The additional pressure checks apply to pipelined mounts with at least
20 logical zones and at least 16 MiB of staging. Check at byte intervals
during staged overwrites and aligned bypass overwrite windows. An
admission check can perform one incremental turn. The worker, a drain
or a later placement can do additional work. There is no latency cap.

Use the capacity of the logical zone, including when it is shorter than
the zone length. Let C be that capacity and T the largest unwritten
tail. When T is within C/8 of the half-zone loan floor or below it,
check every 256 KiB of accepted overwrite traffic. Otherwise check every
1 MiB. Recheck on a switch between bypass and staged traffic. The first
hardware variant only used these checks while cumulative staged bytes
exceeded cumulative bypass overwrite bytes. A long stream could suppress
them for an entire subsequent burst.

The normal stream retains the short lead of RFC 0037 because a later
write in the stream may invalidate the proposed victim. For staged
writes, start at C/8 above the reserve. Increase that lead to C/4 when
the estimated source read time reaches 5 ms/MiB. Measure incremental
publications of at least 1 MiB, cap each read-time sample at ten seconds
before normalizing by size and give new samples a weight of 1/8.
The estimate resets on remount.

## Placement invariants

* An open live source must still fit the original test. Its live data
  plus its entire writable tail must occupy at most half a zone.
* A sealed source can now qualify with up to five eighths of its capacity
  live. It cannot grow. The allocator must find a distinct destination
  fitting all remaining data before moving the first byte. It checks
  again on each turn. If the source has L live sectors and its destination
  has T free sectors, moving x sectors subtracts x from both L and T.
* Opening the final empty zone for relocation can leave another stream
  with a smaller writable tail. Before borrowing, the allocator may
  use that smaller tail for one contiguous request of at most one
  pipeline window. It must leave the largest tail untouched and prove
  that a different source would still fit there after charging the
  entire writable tail of that source. A candidate with no dead sectors
  cannot justify the placement. This proof also covers an interrupted
  foreground update. The code rechecks the current geometry under the
  owner lock and carries no iterator into a later turn.
* A loan against the largest tail still leaves at least half a zone
  contiguous **and** a separate recoverable source. Synchronous
  collection remains available when a safe placement cannot be made.
  The final live reference scan, durable release and reset protocol
  are unchanged.

## Short packs and exact fits

A Format 3 pack of disjoint staged pages can publish the page-aligned
prefix fitting the first zone. The unpublished suffix keeps its slots,
age and admission credit. A sealed source with L live sectors can fund
at most T − max(C/2, L) sectors in another zone. Round down to whole
pages and decline a nonpositive result. Never count space that the
pending publication might invalidate. An open source cannot finance a
short loan. The all-or-nothing paths retain their original checks.

At equal reclaimable bytes, prefer the destination least recently
compacted. The tie-breaker is volatile. When a pipelined volume has
at least 20 zones of at most 1 MiB each, an explicit maintenance turn
may clean a sealed victim exactly filling the only partial tail if
there is no smaller candidate. This leaves the usual proactive limits
in place for larger zones and for foreground admission. See the
[paired pressure tests](../s6-pressure.md#short-packs-and-maintenance).

## Yielding a pressure drain at the loan floor

On a pipelined Format 3 mount with staged collection, a writer can reach
the dirty threshold plus 2 MiB during relocation. A pressure drain used
to assist with one slice, fail to borrow and immediately finish the rest
of the victim under the same guard. Other writers could spend that whole
time waiting.

Allow a writer to postpone this optional drain only while moving a
still-live sealed source with the expected generation. The only writable
tail must be at or below half a zone. No second tail, spare placement or
loan is then available. Require spare scratch slots for the entire new
request and charge all its aligned pages against one extra 1 MiB window
above the pressure mark, even on a replacement. All existing metadata
and live data admission checks still apply.

Require one productive incremental turn in **this** call. Reuse the turn
performed at admission or attempt a foreground slice with the ordinary
256-record limit. With no progress, use the existing drain. The admin
counter and maintenance trace field `gc_pressure_yields` count postponed
drains, including a yield followed by an error writing the new scratch
slot. This rule does not postpone a hard capacity drain, an explicit
sync, a bypass or a writeback worker. A final audit can still take a
long time.

The [late pressure regression](../../tests/fs/gc_test.cpp) fills 19 of
20 zones with 18 live zones and leaves 8 MiB of fragmented live data in
the current source. With a 10 MiB backlog, one write relocates 4 MiB
and returns. A worker completes the move. The test checks interruption
during relocation and an error writing the next scratch slot, then loses
scratch and one HDD before verifying the durable ranges.

## Reading fragmented victims

Within one publication, physically adjacent extents of the same source
can share a native read of up to 1 MiB. The collector checks every
extent's generation, physical bounds and alignment before the read,
then checks each individual CRC before publication. It never reads
through an unmapped gap. The metadata edit retains the separate
logical offsets, record links and checksums. The 256-record and
1–8 MiB publication bounds still apply. A failure before publication
leaves the source mappings in place.

Unmount statistics count source reads (`gc_reads`), verified records
(`gc_extents`), turns beginning above half live (`gc_dense_turns`),
admission turns (`gc_paced_turns`), their streaming subset
(`gc_stream_turns`) and secondary-tail placements (`gc_spare_writes`).
`gc_read_us` times the native read. Checksum verification and metadata
preparation are included in overall move time.

## Disjoint writes on Format 2

The second variant also changes how pipelined mounts with at least
16 MiB of staging publish scattered writes. The first variant scanned
every mapping in a logical span of at most 16 MiB. A sparse batch could
exhaust its 256-record budget crossing untouched gaps.

Walk only the records touched by dirty pages, up to 256 old records,
64 ranges and 4 MiB of new data. The existing checks for complete
coverage and in-memory page checksums still apply. Reacquire physical
records after placement, which may have run a collection turn. Split
old boundary records with their prefix proofs. Preserve the untouched
chains and update only the predecessor of each changed chain, or the
inode head. Recycle removed slots in the same metadata transaction.
The edit publishes one contiguous physical append and one index root.
A failure cannot expose a mixture of old and new links. The ordinary
drain remains available when a single-zone placement or the checks
are unavailable. Format 3 applies the same range and record budgets to a tree
edit. It resolves old mappings again after placement, updates the
affected paths and publishes the resulting tree in one transaction.

## Format 3 packs at a zone boundary

A pack of scattered overwrites can be larger than the writable tail of
the hot zone. Falling back to one page at a time may place every page
in the cold stream. The unused hot tail then blocks each new pack.
For Format 3 compute the largest prefix of the plan in its first zone.
Trim logical ranges at that page boundary, including a cut through a
single contiguous range. Publish just that prefix. Retain the remaining
pages' age, dirty status, external slots and metadata credits until a
later edit publishes them. A single-zone splice is still atomic.

Before a successful sync, recovery can select the old data, the
committed prefix or both parts. After a successful sync both parts must
survive without the scratch devices. The tree regression leaves one
4 KiB page at the first zone's end, crosses it and interrupts 24
persistence events with four faults and three volatile-write policies.
All 288 combinations passed.

### 32 GiB software probe

The [recorded trace](../../benchmarks/results/s6-packed-boundary.csv)
compares `66b758c` to the same engine with writeback slot reservations
and prefix packing. Use the [split-cache probe](../s6-split-cache.md)
with zeros throughout, 131,072 metadata pages, a file index cache of
65,536 pages and 8,192 native checksum pages. Both variants include
the 32 GiB fill, 256 and 257 scattered writes and 32 batches of 4,096
random overwrites with one final sync per batch. These are simulated
four-member RAID10 drives. All non-time counters in the archived
columns agree through batch 31.

| Batch 32 | Original | With prefix packing |
|---|---:|---:|
| Ranges included in packed writes | 3,597 | 4,093 |
| File metadata slot loads | 326,820 | 102,345 |
| CMR bytes written | 203,284,480 | 198,606,848 |
| Checkpoints | 3 | 3 |
| Batch including sync (ms) | 1,874.35 | 1,095.63 |
| Final sync (ms) | 1,405.37 | 590.638 |

The shorter sync coincides with fewer individual edits. The batch
still exceeded one second on the shared host. This single comparison
does not establish a latency distribution or show that hardware stalls
are gone. In the CSV, `ms` includes the final `sync_ms`. Data and meta
traffic counters are bytes except `hdd_reads` and `meta_reads`, which
count operations. `checks` counts checkpoints.

The [stamped writeback test](../s6-writeback.md) now uses distinct
payloads for every overwrite, including the one retried after a space
refusal. It checks the entire file on a cache-free copy taken immediately
after the final sync. Its timings are separate from the all-zero run.

## Tests

[GC regressions](../../tests/fs/gc_test.cpp) exercise a sealed
five-eighths-live source, adjacent records with reverse logical order,
continued foreground updates, use of the smaller tail and a switch
from bypass to staged writes. The fault matrix interrupts evacuation
and subsequent publication, drops scratch and verifies both possible
single-member losses. The [mounted test](../../tests/integration/shorafs.py)
also checks the request trace against the client's monotonic clock.
