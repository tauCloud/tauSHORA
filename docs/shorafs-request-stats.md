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
includes its internal durability work. Metadata calls, release, background
maintenance and the final unmount sync have no independent samples here.

| Suffix | Meaning |
| --- | --- |
| `count` | FUSE callbacks including failures and cancellations |
| `errors`, `interrupted` | Replies with an errno, with EINTR counted as a subset |
| `reply_errors` | Negative libfuse reply returns, independent of the requested errno |
| `queue_ns` | Time through strict or adaptive admission, zero when both policies are disabled |
| `lock_ns` | Time acquiring the maintenance guard, including departure from the admission queue |
| `enroll_ns` | Write admission check including any unlock and reacquisition while waiting for native enrollment |
| `wait_ns` | Sum of queue, lock and enrollment times |
| `hold_ns` | Service under the guard, summed over both critical sections for a hinted read |
| `hints`, `hint_ns`, `hint_max_ns`, `hint_1s` | Unlocked read hints, total and maximum duration, and number lasting at least one second. Emitted only when a hint ran |
| `wait_max_ns`, `hold_max_ns` | Independent phase maxima, potentially from different callbacks |
| `wait_1s`, `hold_1s`, `total_1s` | Counts at or above one second in each phase and the complete callback |
| `total_max_ns` | Maximum observed wait plus hold plus optional unlocked hint for **one** callback |
| `worst_entered_ns` | Its monotonic callback entry timestamp |
| `worst_wait_ns`, `worst_hold_ns`, optional `worst_hint_ns` | Its phases, whose sum equals `total_max_ns` |
| `worst_queue_ns`, `worst_lock_ns`, `worst_enroll_ns` | Its admission breakdown |
| `worst_errno`, `worst_reply` | Its requested errno and libfuse reply return |

For `--parallel-reads`, the queue and lock durations include both
admissions if the callback issues a hint. Timing starts before the first
admission. Unlocked hint time runs from releasing the first guard through
the end of the native cache fill attempt. A hint can fail or become stale.
The callback then enters the queue again for an ordinary validated read.
The hint count measures attempts, including those that produced no hit.

All times ending in `_ns` are nanoseconds. A class with no calls has
zeroes throughout. Admission failures charge the interrupted phase with
the remaining elapsed time and have zero service time. Service includes
liveness checks, post-admission cancellation, internal I/O, and any reply
sent while holding the guard. An exception stops service measurement during
stack unwind, before releasing the guard and sending the error reply.
The error and reply outcome are still counted.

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
mode. Add `--prepare-only` on hosts without FUSE to check CLI rejection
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
