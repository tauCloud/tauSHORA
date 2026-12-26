# S6 · Optional FUSE foreground admission

`shorafs mount files MOUNTPOINT --workers 4 --fair-requests MEMBERS...`
orders foreground callbacks at the point where they request filesystem
ownership. It is off by default and requires 2–32 workers and a libfuse
build with multi-worker support. Omit the switch to keep existing
scheduling. Try it when a worker repeatedly wins the maintenance guard
and other requests suffer long waits. The measured throughput cost is
substantial.

The [adaptive option](s6-adaptive-requests.md) allows brief competition
for the guard. See the [paired comparison](s6-adaptive-evaluation.md)
and use [request timing](shorafs-request-stats.md) to separate time in
the queue from time waiting for the guard.

Only the FUSE callbacks join this queue. The service thread, background
maintenance and administration continue to acquire the guard directly.
The queue orders arrival at its own mutex. Kernel submission, physical
I/O and completion can occur in a different order.

## Locking and cancellation

* Each waiting callback owns its node and condition variable. The queue
  mutex protects the list, including notification of the next live node.
  No callback keeps that mutex across a libfuse call, filesystem lock
  acquisition, I/O or reply.
* The head removes itself on successful acquisition or exception. The
  turn ends **before** a writer calls `wait_writable`, which can release
  and retake the maintenance guard during enrollment. A reader can pass
  that writer, and a failed native job or shutdown can wake the writer.
  The live-state check still follows enrollment.
* Queued callbacks poll for a reported FUSE interruption after roughly
  20 ms of waiting and again at the head. An interrupted callback leaves
  without creating a gap. The mount checks again before starting the
  operation. File and directory release still run to clean up handles.
  No interrupt callback or request pointer survives a reply.
* Interrupt delivery depends on libfuse and the kernel. A head already
  waiting on the maintenance guard must finish acquiring it. Interrupts
  do not abort ongoing I/O, undo a started write, or bound shutdown if
  the underlying device stops making progress.
* The mount owns the queue through the worker loop and session teardown.
  On a writable fair mount the final statistics add `fair_requests=1`
  and `request_queue_peak`. The peak includes the head waiting to acquire
  the guard and excludes callbacks that already acquired it.

## Six paired simulations

The [probe](../benchmarks/shorafs-fair.cpp) uses the actual foreground
admission code and maintenance guard in process. Each mode opens a
fresh copy of a simulated four-member v9 array with HC620 geometry,
130 logical zones, 64 KiB units, a 393216-page Format 3 arena, index
limits of 16384 pages each and a 16 MiB file cache. A 256 MiB file
contains one marker per 64 KiB. Four threads take 1 MiB sequential
requests from a simulated queue of depth 16. Each completion issues
another request. Every response is compared with the expected bytes
under the guard. Six pairs per layout alternate the order of the two
modes. The tested code is 66b758c with the growth live-state fix and
fair admission, before the separate read-copy and CRC optimizations.

[All 48 runs](../benchmarks/results/s6-shorafs-fair.csv) were measured
on a shared host. The table uses the median of six per-run values,
default → fair. Throughput uses wall time including guard handoff and
byte comparisons. Guard P99 spans worker arrival to lock acquisition.
Queue P99 spans simulated issue to completion of the read and access-time
callback. The comparison that follows can increase other requests' waits.
Each P99 is the third-slowest of only 256 requests.

| Layout | Wall MiB/s | Guard P99 ms | Queue P99 ms | Member bytes / file bytes |
|---|---:|---:|---:|---:|
| RAID0 | 809 → 543 | 263.88 → 8.85 | 272.64 → 36.85 | 1.004 → 1.001 |
| RAID10 | 721 → 525 | 180.28 → 11.88 | 206.71 → 41.30 | 1.030 → 1.001 |
| RAID5 | 871 → 566 | 204.61 → 8.24 | 205.91 → 33.92 | 1.002 → 1.000 |
| RAID6 | 846 → 480 | 164.30 → 10.02 | 165.61 → 40.52 | 1.011 → 1.000 |

In this short, contended simulation the median queue P99 fell in all
four layouts and throughput fell **27–43%**. The probe bypasses FUSE
transport and kernel scheduling, uses a constant false interrupt probe
and does not model physical media latency. It cannot predict HC620
throughput or the tail latency of a real client. Keep this switch
experimental pending a paired physical run with comparable workloads.

## Reproduction and integration

Build against the matching release library. The probe creates no files
on a disk array and requires no device access.

```sh
clang++-18 -O2 -std=c++20 -Iinclude -Itests benchmarks/shorafs-fair.cpp \
  build/linux/x86_64/release/libtau_shora.a -pthread -o shorafs-fair
MALLOC_MMAP_THRESHOLD_=33554432 MALLOC_TRIM_THRESHOLD_=1073741824 \
  ./shorafs-fair > fair.csv
```

The shoraFS jobs regression covers a canceled middle waiter, head
failure, an exception while checking cancellation, survivor order,
enrollment failure and shutdown. To test actual FUSE with disposable
regular-file members, run the following in a FUSE-enabled guest. Add
`--prepare-only` for CLI and format checks without mounting.

```sh
python3 tests/integration/shorafs-fair.py --bin build/linux/x86_64/release
```

The integration script passed on Linux 7.0.0-44-generic under QEMU
with libfuse 3.14 and four workers. It interrupted a blocked client,
checked concurrent reads, compared fair and default mounts, detached a
read-only mount with open descriptors and performed cold checks. A
killed client's request can be removed by the kernel before dispatch.
The deterministic cancellation test therefore also injects cancellation
inside the admission queue.
