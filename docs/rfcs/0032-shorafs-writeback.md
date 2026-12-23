# RFC 0032 · Early payload writeback and file barrier timing

This experiment applies to Linux regular-file members. It leaves the
on-disk format, RAID publication protocol and cache policy unchanged.
A writable shoraFS mount can request `--early-writeback` independently
of [barrier merging](0031-shorafs-adjacent-flush.md). Both default to
off. The C++ entry point is the final `file_writeback_options` argument
of `open_zoned_files`. The separate `probe` flag is for measurements.

## Submission

After the zone pointer reservation and a successful buffered payload
write, the [adapter](../../src/device/file_zoned.cpp) enqueues its file
offset and length. The caller has already released the zone mutex.
Metadata, pointer records and range FUA bypass this queue.

Each open member owns one [worker](../../src/device/file.cpp). It keeps
32 pending ranges plus one batch in flight. Consecutive adjacent hints
can share a range up to 1 MiB. The worker collects up to 256 KiB or
one millisecond before issuing a batch. A full queue or a pending
barrier also triggers submission. These thresholds trigger work and
cannot bound scheduling or device delays. Overflow discards a hint and
counts it. All writes remain covered by the usual durability protocol.

The worker snapshots the queue under its mutex and submits
`sync_file_range(WRITE)` outside it. Linux can block this call. New
producers can continue appending hints to the next batch. The worker
only asks the kernel to start writing dirty pages. It owns no user
buffers and performs no deferred pwrite that could overwrite a reused
zone. Shutdown joins the worker before closing the descriptor. Pending
hints can be discarded at close. Close provides no durability guarantee.

## Ordering and failures

Each real synchronous file barrier snapshots the accepted hint count
and wakes the worker. It waits for submissions through that count
before issuing a flush ticket. A later producer cannot extend this
target. A worker completion advances only the submitted hint count.
The whole-file ticket still needs a successful fsync. A merged caller
rechecks coverage under the barrier mutex. Journal FUA, checkpoint
certificates and the mandatory post-reset pointer flush retain their
existing ordering.

A failed worker, probe or fsync invalidates coverage on the open
handle. The worker wakes blocked callers and propagates the exception.
A later successful syscall cannot lift that failure. Recovery reopens
the file and starts with new counters. Request the feature only on
systems supporting Linux range writeback. An unsupported operation
fails the opted-in path.

## Measurements

`array_options::data_flush_phases` receives the member slot and a
`flush_sample` after the batch joins. As with `data_flush_observer`,
callbacks must return promptly without throwing or reentering the
array. Intervals are monotonic wall-clock nanoseconds, including time
descheduled. The threaded benchmark records the following intervals
inside member service for each separate foreground data barrier.

| Trace column for member N | Interval |
|---|---|
| `lockN_ns` | Acquire the per-file merge mutex, including uncontended acquisition |
| `workerN_ns` | Snapshot the hint queue and wait for worker submission |
| `priorN_ns` | Probe only, wait for existing writeback with WAIT_BEFORE |
| `wb_submitN_ns` | Probe only, submit dirty pages with WRITE |
| `wb_waitN_ns` | Probe only, wait for writeback with WAIT_AFTER |
| `fsyncN_ns` | Whole-file fsync including EINTR retries |
| `mergedN`, `issuedN` | Count covered requests and actual fsyncs |

The merge lock timer is distinct from the filesystem maintenance guard
(`lock_us`) and the engine queue (`data_queueN_ns`). A covered request
reports only the lock interval. If one logical operation causes multiple
barriers, each column sums its intervals per slot. Summing the four
members double-counts parallel work. Use `flush_ns` for the caller's
overall journal data barrier. Shared checkpoint flushes, journal FUA
and background reset phases have their own counters.

An ordinary fsync can include kernel writeback. An active probe runs
three extra whole-file calls before fsync, covering metadata and
pointers as well as payload pages. The two waits measure foreground
exposure to page writeback. The remaining fsync may still wait on
filesystem transactions, new dirties and device flushes. These
intervals cannot recover the kernel's internal timeline for an
unmodified fsync. An earlier asynchronous submission can overlap
foreground work. Its worker wall time is reported separately.

See the [paired writeback study](../shorafs-writeback.md).
