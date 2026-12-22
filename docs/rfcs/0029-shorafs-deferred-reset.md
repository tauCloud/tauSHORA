# RFC 0029 · Deferred physical resets for shoraFS

Implemented in S4. Builds on [batch release](0028-shorafs-batch-gc.md)
and [native ownership and journaling](0023-write-back-journal-and-async-io.md).
The queue is volatile. There are no new on-disk fields or mount requirements.

## Release and reuse

A logical zone may be reused as soon as its new generation and the mapping
changes that emptied it are durable. Its old physical band may still hold data.
Keep the two lifetimes separate.

1. Under the drained administration section, remember the mapped bands of
   the validated batch. Release live ownership. Commit the mapping changes
   and logical releases together. Journal FUA completion on every replica
   or the equivalent checkpoint publication still precedes physical reset.
2. With admission still closed, claim each released band under the allocator
   lock. Rule B1 checks both owner views and outstanding pins. Hold the
   claim through queueing, member I/O and completion. Tail-only releases
   with no physical mapping need no job.
3. One [worker](../../src/array/stripe_reset.cpp) per active array consumes
   tickets in FIFO order. Submit a physical reset on every member and
   release the pin only after all completions succeed. The ordinary allocator,
   synchronous reclaim and remap cannot take a pinned band. A fresh append
   to a released logical zone may use a different band immediately.
4. Saturation waits for a queue slot. When first-band allocation would
   exhaust reserved spares, wait for progress and retry. Snapshot the
   outstanding count before allocation to handle racing completions.
   If there is no outstanding reset, propagate the allocation error.

The jobs lock serializes producers. The pending lock protects the FIFO,
counters and stored exception. Its condition variable releases that lock
while waiting. The consumer never needs the jobs, commit, array state or
zone locks. Member commands execute outside the pending lock. Other
administrative sections drain before changing members, rebuilding the
zone table or checkpointing explicitly. Flush and ordinary journal
checkpoints can run while a retired band remains pinned.

## Scope and errors

`array_options::deferred_reset_limit` bounds queued plus running jobs.
Zero preserves the synchronous API default. A nonzero device open or
active limit also keeps physical resource reconciliation synchronous.
Single-zone block commands and recovery cleanup keep their existing
semantics. Writable format 2 FUSE mounts use depth eight and threaded
per-device queues. On the threaded backend, adapters advertising
`concurrent_reset()` on every member can use separate reset queues.
The regular-file emulator guards its zone pointer changes and permits
flushes concurrent with unrelated writes. Other adapters share their
existing engine, preserving fault ordering in the simulator.

A worker error poisons the array and wakes waiters. Keep the failed and
unissued bands pinned. The original exception surfaces at
`drain_resets()` or clean close. Normal close joins outstanding work
before folding the journal. Destruction without close joins an issued
command and abandons the remaining queue. After a crash, replay rebuilds
the durable owner map. Unowned dirty bands are eligible for ordinary
reclamation, including the stale-pointer check before use. A partially
reset band cannot contain acknowledged live data by B1.

## Observability

The serialized [steady workload](../../benchmarks/shorafs-steady.cpp)
samples cumulative array counters under the filesystem guard. It runs
journal commits on the caller. Deltas belong to that operation only under
these conditions. Concurrent applications see array-wide counters.

- Journal preparation includes capture, encoding and placement. The data
  barrier measures flushes of dirty member domains. Journal FUA measures
  publication through the last replica completion and writer bookkeeping.
- Checkpoint wall time includes the data barrier and checkpoint page flush.
  The checkpoint flush column reports their subtotal. A superseded capture
  before checkpoint fallback remains in residual wall time.
- Inline reset measures the foreground member batch. Reset wait measures
  a full FIFO, waiting for allocation headroom or an explicit drain.
  The filesystem reset counter tracks logical releases. Its reset timer
  also includes validation and handoff.
- An optional diagnostic callback receives the issuing ticket, band,
  queue delay and all-member service time. It runs on the consumer and
  must return without blocking, throwing or reentering the array. The
  benchmark attributes these intervals to the submitting request by ticket.
  They can overlap other work. Adding them to request time double-counts
  overlapping I/O.

See the [measurements and recovery tests](../shorafs-reset.md).
