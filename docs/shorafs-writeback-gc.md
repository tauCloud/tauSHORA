# Reclaiming space during staged writeback

Uniform overwrites at high occupancy can leave every sealed zone
almost full of live extents. A foreground drain then needs to move most
of a zone before it can append a much smaller update. An earlier
[19 GiB trace](s6-realzone.md#longer-runs) ran 43 blocking collections
in 96 batches. Its hottest 1 GiB trace instead ran four.

## When a worker can help

The [staging worker](../src/fs/staging.cpp) may spend an eligible
writeback turn moving one slice before draining more dirty data. This
applies to pipelined Format 3 mounts with a paced stage, at least 20
logical zones and a zone capacity above four pipeline windows. It skips
streaming traffic. The usual occupancy gate and the check for excess
unreserved space still run first.

1. Account for the live bytes of the cheapest sealed source before
   estimating how much room remains for dirty data. Require at least
   one window of garbage in that source. Include the unspent part of
   the staging threshold since the last successful sync, room for a
   worker drain and the 2 MiB assist margin. A resumed move may
   continue without a second threshold crossing.
   After a completed reset, an unchanged queue only needs space for
   its remaining dirty bytes and one drain. A newly staged write
   restores the extra margin, even if it replaces an already dirty page.
2. If writers have passed the high watermark and there is still time
   to drain, let a publication go first. The destination check funds
   all remaining live bytes in a separate tail. A loan still cannot
   cross the half-zone floor or rely on the next overwrite succeeding.
3. Move at most one slice. A sealed single-source writeback slice can
   include up to 2,048 page mappings in an 8 MiB pipeline. Check the
   exact destination keys against the index budget first. Fall back
   to the original 256 mappings on a tight index. Foreground slices
   retain that smaller limit. The actual publication checks its
   changes again.
4. Recheck the current mapping for every saved key. If no source bytes
   remain, skip candidate discovery. Always traverse the live references
   independently before reset and require the full per-zone counts to
   match. A lost hint never authorizes reuse.

After sync, replay needs only HDD members. No hint, worker progress
counter or external cache becomes part of the on-disk format. A worker
can encounter temporary resource pressure or insufficient space for its
optional move. On a healthy array it still attempts the ordinary drain.
An actual drain failure, an I/O error or a poisoned array still propagates.

## Giving the worker a turn

The fixed-schedule benchmark gives the filesystem a writeback opportunity
after every 16 small writes under pressure. With an actual background
thread, a fast foreground writer can retake the guard hundreds of times
during the worker's 1 ms wait. A sync arriving at that point can inherit
the entire evacuation.

On a busy, paced Format 3 mount eligible for dense collection, the
[maintenance owner](../include/tau/shora/fs/maintenance.hpp) offers
the worker one turn after a further 64 KiB of staging. This accounts
for replacements even when the number of dirty pages stays constant.
A known surplus of empty zones, streaming writes, enrollment or a failed
job suppresses these offers. The offer happens before returning the
foreground guard. A caller has no inode or handle reference to retain
across this wait.

Several arrivals can join the same request. They wait for its turn
counter to advance. The worker takes the guard, acknowledges the turn,
and prioritizes the ordinary writeback path over idle collection. It
still runs the existing placement and durability checks. The 2 ms wait
allows the caller to retry acquisition if the worker has yet to run.
The elapsed time to regain the guard can include the entire publication.
All returning callers check for worker failure under the guard.

The mount summary counts `handoff_requests` once per new offer,
`handoff_turns` once per offer accepted by the worker and
`handoff_timeouts` once per waiter whose timed wait ended before
acceptance. Several waiters can time out on the same offer. A turn
can find that the queue has already been drained. With
[`--request-stats`](shorafs-request-stats.md), waiting for these turns
is part of the reported guard acquisition time.

## Regression coverage

See the [19 GiB maintenance thread results](s6-worker.md) for the
frequency of blocking collections, lock waits and slow syncs under
the different foreground admission policies.

The [dense writeback case](../tests/fs/gc_test.cpp) uses four simulated
RAID10 members and 64 MiB logical zones. A 19 MiB margin beyond the
candidate must start early work. A 24 MiB margin must let the dirty
backlog drain. Another source contains over 500 small mappings. The test
checks the byte bound, no speculative reset of live records, cuts during
relocation and a degraded cold read without scratch.

The same fixture injects resource refusal, lack of space and a hard
I/O error at the first relocation read. The first two must let the
oldest range drain. The hard error must surface with the dirty pages
intact. After retry and sync the degraded cold image must match.

The threaded version checks an 8 MiB queue with no subsequent writes.
Three concurrent callers must see worker progress, a requested turn
or the injected failure. Leaving the backlog unchanged can request
at most one turn.
The worker used to relocate two 56 MiB sources before draining it.
The first reset now leaves enough room to drain the same queue.
The test also reopens the full image without either scratch tier or
one HDD. A persistent read failure must reach two successive foreground
lock acquisitions and leave all staged bytes available for retry.

These checks exercise logical progress and recovery. Bounded bytes
per turn do not bound wall-clock time. The production maintenance
thread and foreground requests still share the filesystem lock.
Measure the wait to acquire it alongside writeback time, sync latency,
write amplification and throughput before selecting a scheduling tradeoff.
Use the [maintenance thread benchmark](shorafs-maintenance.md) to
measure that wait with one to eight writers and to attribute relocation,
resets and blocking work to the thread which executed them.

In an initial 96-batch uniform scheduling trial all 45 resets ran in
writeback turns. The longest foreground write took 317 ms and the
longest turn 2.96 s. The companion hot trace still had a write over
one second. These development runs preceded the transient-error fallback.
Both passed 19 GiB readback without caches. Throughput fell under
contention, so keep this result separate from controlled comparisons
and from the fixed-binary NAS campaign.
