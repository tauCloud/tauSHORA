# RFC 0030 · Physical reclamation and publication scheduling

Implemented in S4. Extends [deferred reset](0029-shorafs-deferred-reset.md)
and [batch GC](0028-shorafs-batch-gc.md). The persistent format, remap
reserve, journal placement and recovery rules stay unchanged.

## One reset group per durable release

The [worker](../../src/array/stripe_reset.cpp) takes up to four bands
from a single durable logical release. It splits at the configured depth.
The depth counts outstanding bands, including in-flight work. For a group
of size K, wait until K slots are available. Never delay a smaller batch
in anticipation of another transaction. Hold each B1 claim through the
last member completion. Any failure poisons the array, retains claims
and wakes waiters. Recovery reconstructs ownership from durable state.

On dedicated threaded queues, the [regular-file adapter](../../src/device/file_zoned.cpp)
checks the complete list for duplicates and bounds before any I/O. Each
member flushes once before editing the pointer records, then once after
publishing the group under the existing alternating-slot rule. Neither
flush holds the pointer lock. An interrupted group can leave different
subsets durable on different members. Each band was already unowned
before issue, so a stale pointer can be reset again before reuse.
Shared queues retain individual commands, including simulator fault
sites. Open or active zone limits still require synchronous reclamation.

## Budget for relocation

The [collector](../../src/fs/gc.cpp) samples available physical bands
above the persistent remap reserve. It charges only fresh destinations.
Multiple victims can share a target. Dead zones and existing writable
tails use no additional budget.

- Without outstanding resets the requested batch limit applies.
- With pending work and two or more bands ready, permit one additional
  destination in anticipation of a completion. With fewer, allow one.
- When an actual allocation runs out of headroom with resets pending,
  use a conservative budget for eight group completions. Protect up to
  two ready bands, bounded by outstanding bands. Always allow one target
  to make progress. An empty queue removes the restriction immediately.

These limits guide selection. The allocator checks the hard reserve
again for every allocation and waits for physical completion if needed.
The estimate never authorizes reuse of a pinned band. The soft budget,
history and queue are volatile.

## Journal and checkpoint paths

1. A [journal commit](../../src/array/stripe_journal.cpp) still waits
   for dirty data domains before submitting replicas. Each scheduled file
   metadata view uses [pwritev2 with RWF_DSYNC](../../src/device/file.cpp)
   for FUA where available. A successful range write advances no file-wide
   flush mark. Unsupported calls fall back to write plus fsync. A short
   write or media error on this path fails the commit. Every replica
   must complete before acknowledgement.
2. The file data and metadata views share a flush domain on scheduled
   opens. For a full checkpoint the member metadata flush covers earlier
   data writes on the same descriptor before verification and certification.
   Other dirty domains still flush separately. Independent members can
   prepare in parallel and later certify in parallel. The phase boundary
   remains mandatory.
3. At an ordinary commit, consider checkpointing when any ring reaches
   7/16 occupancy and no reset group is waiting in the queue. A group
   already executing may finish concurrently. Exclusive GC releases skip
   this early trigger. The half-full trigger, overlay pressure and space
   checks always apply. The checkpoint runs in the committing call.
4. A pending journal or checkpoint publication gives a new reset group
   a reason to yield for up to 2 ms. Publication does not cancel or wait
   for an issued reset. The timeout bounds intentional deferral under
   continuous commits. Device and host waits have no such deadline.

## Configuration and counters

Writable format 2 FUSE mounts enable the policy. Embedders can select
`array_options::schedule_reclamation`, a positive `deferred_reset_limit`
and threaded I/O for grouping. Use `open_zoned_files(paths, true, true)`
to also enable range FUA, shared checkpoint flushes and independent
member phases. Defaults preserve the original library behavior.

The observer reports each band's ticket plus the first ticket and size
of its group. Count queue delay and service once per group. Service
overlaps the foreground. `reset_groups` counts completed groups,
`reset_yields` counts groups that saw publication before dispatch,
`reserve_limits` counts reduced budget decisions even when no destination
was needed, and `early_checkpoints` counts early selections. A range
FUA counts one successful member write. Whole-file fsyncs have a separate
counter. See the [95% comparison](../shorafs-schedule.md).
