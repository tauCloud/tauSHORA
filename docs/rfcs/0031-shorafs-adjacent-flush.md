# RFC 0031 · Adjacent data barriers and member checkpoint timing

S4 extends [the scheduled file adapter](0030-shorafs-scheduling.md).
The native array journal already groups durability requests by completion
target and deduplicates dirty domains within a single barrier. The file
emulator also sees adjacent requests across barriers. For example, GC
publishes a durable logical release before its worker starts a reset.
That worker can often reuse the previous data barrier.

## Coverage

Each open [file](../../src/device/file.cpp) has a monotonically increasing
ticket for each whole-file flush issued and a high-water mark for
successful completions. The file records the largest issue mark sampled
**after** a buffered write or descriptor write completes. Atomic maximum
keeps an older completion from rolling the mark back. This covers data,
pointer records and metadata writes through the same open file.

1. A caller of `flush_adjacent()` checks write access and takes the
   per-file barrier mutex. A concurrent follower waits here. The leader
   never waits to accumulate a batch.
2. Reuse an earlier successful whole-file flush only when its ticket
   exceeds the latest write mark. Equality is insufficient. A flush
   already in progress when a write finished might have missed it.
3. Otherwise issue a new fsync. A follower rechecks coverage after
   acquiring the mutex, including intervening writes. A data barrier
   still joins all dirty member domains before journal FUA. Writes
   completed after capture remain eligible for the next barrier.
4. Failure of a write or flush fences subsequent persistence on that
   handle. A later completion cannot lift the fence. Opening a new
   writable zoned file first flushes the pointers it loaded. Tickets
   are local to an open file and are never stored on disk.

Range FUA protects its own journal range and advances no full-file
ticket. Its portable write-plus-fsync fallback can also cover data.
The reset pre-barrier participates in merging. The reset's final
pointer flush, checkpoint metadata flushes and durable certificate
writes remain explicit. The pointer mutex is released for every fsync.
The data adapter still poisons itself after a failed retirement.

Writable format 2 mounts can enable merging on regular-file members
with `--merge-flushes`. The switch is off by default because the first
long paired sweep showed a throughput regression under variable host load.
The fourth argument of `open_zoned_files(paths, true, true, true)`
selects it separately from scheduling. Default opens preserve previous
behavior. Coverage depends on reporting all writes through the managed
file API, including `end_write` for descriptor I/O. This policy makes
no assumptions about kernel block devices or unrelated descriptors.

## Timings

Each successful checkpoint publishes an immutable per-slot snapshot in
`stripe_array::concurrency_stats().last_commit.members`. A failed phase
cannot replace the last successful sample. All durations are monotonic
nanoseconds. The [store](../../src/meta/checkpoint_store.cpp) measures
both short page lists and queued fragmented transfers.

| Field | Interval |
|---|---|
| queue_ns | Phase dispatch to member start, plus queue submission to start for each queued command |
| invalidate_ns | Invalidate previous certificate and ensure durability, if required |
| write_ns | Preparation and auxiliary page writes |
| flush_ns | Preparation or page barrier |
| verify_ns | Readback and comparison on the short path, queued read service on the fragmented path |
| certificate_ns | Certificate write including its own durability operation |
| queued_ops | Number of individually timed queued page writes, flushes and reads |

Synchronous dispatch delay includes launching workers or waiting for an
earlier serial member. The threaded and simulated backends timestamp
service around device execution. Direct io_uring timestamps span SQE
preparation through CQE processing. The submitter's delay before
collecting completions is excluded. Queued samples are stored per
request until the whole batch joins, then summed per slot. Parallel
operations overlap. Summed queue and service time can exceed wall time.
Use the existing top-level publication timer for the caller's wait.

An optional `array_options::data_flush_observer` records slot, queue and
service times for separate data barriers. These service intervals include
any wait for a shared flush inside the adapter. A checkpoint sharing its
metadata flush domain accounts for the actual flush in the store.
Callbacks run on the commit path and must return promptly without
throwing or calling into the array.

See the [95% occupancy pressure study](../shorafs-pressure.md).
