# S6 · Experimental adaptive FUSE admission

Use `--workers 4 --adaptive-requests --request-stats` with
`shorafs mount` for a throughput and tail latency comparison. Compare
separate mounts with plain workers and with `--fair-requests` on the
same workload. The default scheduling stays unchanged. Both queue
policies require 2–32 workers and are mutually exclusive.

The adaptive policy starts with the same callback-owned waiting list
as [strict FIFO](s6-fair-requests.md). A new arrival may compete directly
for the filesystem guard if the oldest pending callback has waited less
than one interruption polling interval (20 ms). Once that interval
expires, later arrivals wait for the head. Already admitted contenders
can finish acquiring the guard. The test repeats on every new arrival.

* The oldest pending callback includes a worker already competing for
  the guard. Contenders stay on the list until they acquire it, cancel
  or fail. A sleeping waiter can advance only at the head. Once any
  waiter has aged past the interval, the head is at least that old
  until the waiter leaves. Further arrivals cannot bypass that waiter.
* This bounds the **window for new competitors**. Service times, the
  remaining contenders, scheduling, background work, administration
  and any enrollment delay can take much longer. An admitted callback
  blocked on the guard rechecks interruption after admission. Running
  I/O is never canceled by this policy. Handle cleanup remains mandatory.
* The queue mutex guards timestamps and grants. It is released before
  any interruption probe or guard acquisition. The original scoped
  cleanup removes canceled or failed entries, notifies a live successor
  and relinquishes the turn before enrollment can release the guard.

The mount report includes `adaptive_requests=1`, `request_grace_ms`,
`request_queue_peak` and `request_grace_passes`. The last counts grants
to compete behind a pending callback, including canceled attempts.
A grant can still lose the lock race. In the [request timing report](shorafs-request-stats.md),
direct competitors charge their guard acquisition to lock time. Inspect
queue and lock time together. An application's long completion time alone
does not establish that admission caused the delay.

Run the shoraFS jobs tests for open and expired windows, cancellation,
exceptions and shutdown during enrollment. The FUSE guest integration
test is `tests/integration/shorafs-fair.py --bin DIR`. Its
`--prepare-only` mode covers CLI and file-member preparation.
