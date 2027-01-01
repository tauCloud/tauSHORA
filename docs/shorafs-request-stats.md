# shoraFS foreground request timing

Add `--request-stats` to `shorafs mount` for a bounded summary on a
clean exit. For example, use `--workers 4 --fair-requests --request-stats`
for a FIFO run, then drop `--fair-requests` for a control run. Each report
covers the whole mount. Use separate mounts for independent cold trials or
the live windows below to retain cache state between workloads.

The writable mount extends its existing single stderr JSON object.
Opted-in read-only mounts emit a single object containing worker, optional
queue and request fields. Defaults preserve the old output, including
silence on read-only mounts. The option makes no per-request log entries.
For device-side timing on Linux, [member counters](linux-member-timing.md)
can bracket these callback windows on the same mount.
There is one stack sample per active callback, a fixed aggregate and one
slowest sample per operation. A short statistics mutex protects updates
after releasing the filesystem guard. No callback touches the statistics
mutex or reads a timing clock for this option when it is disabled.

## Measure one workload on a live mount

Mount with both `--admin SOCKET` and `--request-stats`. Use the same
private socket as for [mounted maintenance](shorafs-jobs.md). Read-only
mounts support timing windows too. Only the statistics lock is needed
to copy a snapshot. Formatting the response and sending it to the
client happen after that lock is released.

```sh
shora fs admin "$socket" requests begin
# Run one workload, wait for completion and finish its durability checks.
shora fs admin "$socket" requests
```

Before the first `begin`, window zero shows the lifetime totals.
`begin` starts an empty window and returns its new number and monotonic
`started_ns`. A busy callback prevents rotation. Leave the workload idle
and retry after completion. Each `requests` reads the same window without
consuming it. Keep the result before starting another window. Rotation
has no effect on the lifetime counters emitted at unmount.

Use one controller. Require matching window numbers and start times,
`in_flight=0` and `crossed=0` on the final sample. An active callback
may still be completing its reply or recording statistics. The latter
counter detects callbacks whose entry timestamp preceded the boundary
but whose registration raced with rotation. `sampled_ns` is the snapshot
time. Windows cover callbacks registered by the daemon. The observer
cannot see requests still in kernel queues or force a filesystem sync.
Finish issuing I/O and wait for the workload before sampling.

## Reading the report

[`--fuse-uring-depth N`](shorafs-fuse-uring.md) also enables this report.
In that mode `uring` counts callbacks delivered by a ring and
`worst_uring` indicates whether the slowest callback used one. The
remaining callbacks used the classic transport. The backend's choice of
member I/O engine is independent.

All fields are integers. Prefix the suffixes below with `request_read_`,
`request_write_` or `request_sync_`. The sync class covers fsync, fdatasync
and directory fsync. A synchronous write stays in the write class and
includes its internal durability work. These windows exclude metadata,
release, background maintenance and the final unmount sync.

| Suffix | Meaning |
| --- | --- |
| `count` | FUSE callbacks including failures and cancellations |
| `errors`, `interrupted` | Replies with an errno, with EINTR counted as a subset |
| `reply_errors` | Negative libfuse reply returns, independent of the requested errno |
| `queue_ns` | Time through strict or adaptive admission, including the [large logged read queue](shorafs-parallel-reads.md#write-log-mounts) |
| `lock_ns` | Time acquiring the maintenance guard, including departure from the admission queue |
| `enroll_ns` | Write admission check including any unlock and reacquisition while waiting for native enrollment |
| `wait_ns` | Sum of queue, lock and enrollment times |
| `hold_ns` | Service under the guard, summed over both outer critical sections for a hinted read |
| `hints`, `hint_ns`, `hint_max_ns`, `hint_1s` | Read hints, total and maximum duration, and number lasting at least one second. Emitted only when a hint ran |
| `wait_max_ns`, `hold_max_ns` | Independent phase maxima, potentially from different callbacks |
| `wait_1s`, `hold_1s`, `total_1s` | Counts at or above one second in each phase and the complete callback |
| `total_max_ns` | Maximum observed wait plus hold plus optional hint time for **one** callback |
| `worst_entered_ns` | Its monotonic callback entry timestamp |
| `worst_wait_ns`, `worst_hold_ns`, optional `worst_hint_ns` | Its phases, whose sum equals `total_max_ns` |
| `worst_queue_ns`, `worst_lock_ns`, `worst_enroll_ns` | Its admission breakdown |
| `worst_errno`, `worst_reply` | Its requested errno and libfuse reply return |

For `--parallel-reads`, the queue and lock durations include both
admissions if the callback issues a hint. Timing starts before the first
admission. Hint time runs from releasing the first guard through the end
of the native cache fill attempt. It includes brief guard reacquisitions
between logged metadata reads. A hint can fail or become stale.
The callback then enters the queue again for an ordinary validated read.
The hint count measures attempts, including those that produced no hit.

On logged mounts the first admission interval includes preparation of
an aligned page. Hint time also covers unlocked inline log fetches and
resident image validation. For replies sent after dropping the guard
the last timestamp precedes that unlock. Include client timings when
measuring through reply delivery.

## Time inside a callback

Use `--path-stats` in place of `--request-stats` for diagnostic runs.
It includes the same lifetime counters and `requests begin` windows.
The unmount report also includes `request_OP_count`, `request_OP_wait_ns`
and `request_OP_hold_ns` for lookup, getattr, setattr, create (including
regular mknod), open, release, rename, unlink and statfs. Wait includes enrollment.
Writable mounts add `inline_tails` (indexed tail writes installed at
admission), `journal_transactions`, `commit_hard_bytes`,
`stripe_member_reads` and `stripe_cache_hits`. The last two are lifetime
native data commands and shard hits, including work outside callbacks.
`stripe_member_read_bytes` counts bytes requested by those commands.
These three counters exclude index I/O. On ordinary and logged mounts
`scan_refills` counts asynchronous paired batches. `overlapping_refills`
counts those started while another was submitting or waiting for I/O.
Neither counter measures the queue inside a drive.
The unprofiled JSON retains its existing fields. Read, write and sync gain
`intervening` and the phases below. Each also has a `worst_` field
paired with the largest total callback time, including when that
callback spent almost the entire interval waiting.

| Suffix | Measured work |
|---|---|
| `intervening` | Other measured acquisitions while trying to enter the guard, summed over admission attempts |
| `path_publish_ns` | Filesystem edit publication |
| `path_read_ns` | Native volume reads |
| `path_submit_ns` | Native write submission |
| `path_progress_ns` | Driving native write completion |
| `path_install_ns` | Installing completed tickets |
| `path_close_ns` | Native member CLOSE phase, including waiting for the group |
| `path_durable_ns` | Waiting for durable journal publication |
| `path_checkpoint_ns` | Native checkpoint on the calling thread |

Timers start inside the guarded operation. A nested phase suspends its
parent until return, including on an exception. Each call therefore has
`sum(path_*_ns) <= hold_ns`. The remainder includes uninstrumented
service such as lookup, payload processing and replying. A worker on
another thread does not inherit the capture. Its work can lengthen
a wait on the caller. Do not add member latencies across parallel
devices to callback time.

Only successful acquisitions by measured reads, writes and syncs advance
the counter. A waiter already queued can acquire first. The counter does
not establish arrival order or count distinct requests. An unlocked read
hint is outside the two admission attempts. For a long callback, compare
`worst_intervening` with `worst_wait_ns`, `worst_hold_ns` and the
paired path times. For example, a long wait alongside thousands of
other acquisitions shows that other callbacks got the guard during
the wait. It cannot establish that any particular disk was always busy.

All times ending in `_ns` are nanoseconds. A class with no calls has
zeroes throughout. Admission failures charge the interrupted phase with
the remaining elapsed time and have zero service time. Service includes
liveness checks, post-admission cancellation, internal I/O, and any reply
sent while holding the guard. An exception stops service measurement during
stack unwind, before releasing the guard and sending the error reply.
The error and reply outcome are still counted.

The application may resume before the daemon finishes returning from
the reply. Comparing the sum of callback wait and hold times to the sum
of caller latencies can therefore give a difference of either sign.
The [FUSE reply experiment](s6-full-v9.md#sync-reply-and-callback-end)
checks this timing boundary with a controlled delay after sending
success to the client.

The measurement starts in the userspace callback. Kernel queues, waiting
for a libfuse worker, application scheduling and the cost of aggregating
the sample lie outside it. One application I/O may span several callbacks.
If the slowest read spent 28 seconds waiting and milliseconds holding the
guard, inspect the queue and lock split and look for lengthy service in
other classes. A short callback maximum alongside a long fio latency also
warrants inspecting time before dispatch.

`--trace-requests` remains independent. Its original stdout W/S lines
sample successful writes and syncs just before reply. Combined use shares
the entry timestamp. Hold time then also includes trace formatting and
possible stdout blocking. Use only `--request-stats` for low-overhead runs.

## Checks

The `shoraFS request stats` unit case uses deterministic timestamps with
distinct worst wait, hold and total samples, failure injection, FIFO
cancellation, exception unwinding and concurrent aggregation.
`tests/integration/shorafs-fair.py --bin DIR` exercises real callbacks on
temporary file members with and without FIFO, timer, trace and read-only
mode. It checks path totals both for the slowest callback and for the
remaining callbacks combined. Plain request timing must omit these fields.
Use [`--layout`](s6-fair-requests.md) to select RAID0, RAID10, RAID5 or
RAID6. Add `--prepare-only` on hosts without FUSE to check CLI rejection
and array and filesystem preparation only.

## Checking a complete sequence

The [S6 window collector](../benchmarks/hc620/s6windows.py) opens and
samples each named phase on an otherwise idle mount. Include the warm
pass, reclamation, any final file read and all syncs in the sequence.
Use a separate admin client and wait for the driver inside each context.
The first window must start at generation one.

```python
from s6windows import Windows, audit

windows = Windows(shora, admin_socket, timeout=30)
with windows.phase("read"):
    run_read_and_wait()
with windows.phase("write"):
    run_write_and_sync()
# Finish unmount and parse the daemon's complete JSON statistics here.
phases = audit(windows.rows, unmount_stats, ["read", "write"])
assert phases["read"]["read"]["count"] > 0
assert phases["write"]["write"]["count"] > 0
```

A failed phase invalidates the sequence. The verifier reconciles sums,
maxima, the exact worst callback and transport counts with the lifetime
report. It rejects active or crossed boundaries. Empty phases and zero
ring coverage can be valid. Each workload must also verify its own
expected operation mix, data volume and actual transport use. The
collector cannot establish file integrity or storage durability.

[The nine-phase sequence](s6-sequence.md) retains one mount across warmup, reclamation, six jobs and a final digest.
