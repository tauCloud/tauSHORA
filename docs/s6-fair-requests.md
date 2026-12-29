# S6 · Optional FUSE foreground admission

`shorafs mount files MOUNTPOINT --workers 4 --fair-requests MEMBERS...`
orders foreground callbacks at the point where they request filesystem
ownership. It is off by default and requires 2–32 workers and a libfuse
build with multi-worker support. Omit the switch to keep existing
scheduling. Try it when a worker repeatedly wins the maintenance guard
and other requests suffer long waits. The measured throughput cost is
substantial.

In a [4 GiB physical RAID10 diagnostic](s6-hc620-paths.md), FIFO
reduced the largest sequential read from 11,014 ms to 110 ms and
the largest random read from 30,098 ms to 371 ms. The grouped
sequential write rate fell from 398.33 to 365.49 MiB/s. Both
configurations used the same four-worker limit. The diagnostic
preceded the queue storage change below.

The [adaptive option](s6-adaptive-requests.md) allows brief competition
for the guard. See the [paired comparison](s6-adaptive-evaluation.md)
and use [request timing](shorafs-request-stats.md) to separate time in
the queue from time waiting for the guard.

Only the FUSE callbacks join this queue. The service thread, background
maintenance and administration continue to acquire the guard directly.
The queue orders arrival at its own mutex. Kernel submission, physical
I/O and completion can occur in a different order.

## Locking and cancellation

* Each waiting callback owns its node and condition variable on its
  stack. The node carries links in both directions. Enqueue and
  cancellation take constant time and need no list allocation. A new
  head can skip a second acquisition of the queue mutex. The mutex
  protects both links, including notification of the next live node.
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

## Queue storage

The [allocation probe](../benchmarks/shorafs-queue-alloc.cpp) warms up
one uncontended acquisition, then counts calls to scalar `operator new`
for one million more. With the linked list at `2323f34`, both FIFO and
20 ms grace requested 24,000,000 bytes in 1,000,000 allocations each.
With the stack nodes each reported zero allocations on the same Clang 18
x86-64 build. The count is cumulative. It excludes the stack footprint
and says nothing about time spent sleeping, wakeups or disk service.

Build `shora_fs_queue_alloc` with the benchmark targets, or compile the
same driver against the two headers directly.

```sh
work=$(mktemp -d)
git show 2323f34:apps/shorafs/fair_requests.hpp >"$work/fair_requests.hpp"
for header in "$work" apps/shorafs; do
    clang++-18 -O2 -std=c++20 -pthread -I"$header" benchmarks/shorafs-queue-alloc.cpp -o "$work/count"
    "$work/count"
done
```

### Measuring the cost under contention

The [admission probe](../benchmarks/shorafs-admission.cpp) uses the
[same four synthetic and eight filesystem cases](s6-adaptive-evaluation.md)
for the linked list and stack nodes. All trials used four workers on
three shared logical CPUs. The default policy acquires the guard
directly, so a difference between versions in this control measures
variation unrelated to the queue.

The [first series](../benchmarks/results/s6-admission-queue.csv.gz) and
[repeat](../benchmarks/results/s6-admission-repeat.csv.gz) each ran four
separate processes in list, stack, stack, list order. Each process ran
six rounds per case. The table compares the median IOPS of the 12 stack
runs with the median of the 12 list runs for each policy and case.

| Case | Default, first / repeat | FIFO, first / repeat | 20 ms grace, first / repeat |
|---|---:|---:|---:|
| Empty guard | −15.10% / +7.17% | +50.56% / −1.17% | −22.20% / −10.14% |
| RAID10 sequential read | −6.54% / −5.01% | −10.83% / −5.12% | −4.68% / +8.30% |
| RAID10 mixed read | −9.70% / −4.67% | −14.75% / −13.77% | −27.46% / +1.94% |

The FIFO mixed-read loss repeated, but so did a loss in the control.
To reduce drift, the paired build links both versions in one process.
Every two adjacent trials run the same policy and case, starting from
two fresh copies of the same fixture. Each of the six policy orders
appears four times, twice with the list first and twice with the stack
first. Each filesystem trial checks every byte under the guard.

For these [864 pairs](../benchmarks/results/s6-admission-pairs.csv.gz),
each percentage is the median of 24 individual
`100 × (stack IOPS / list IOPS − 1)` results. The last column gives
the median of each run's longest FIFO wait, list → stack. Waiting
includes the handoff and acquiring the maintenance guard. The
[replay test](../benchmarks/test_shorafs_admission.py) checks order,
byte counts, queue depths and timing distributions in all four series.

| Case | Default | FIFO | 20 ms grace | Stack ahead, FIFO | Longest FIFO wait, ms |
|---|---:|---:|---:|---:|---:|
| Empty guard | −5.04% | −31.69% | +3.31% | 9/24 | 2.94 → 4.63 |
| 2 ms hold | −0.98% | −0.73% | +0.82% | 11/24 | 9.76 → 11.37 |
| 8 ms hold | +0.16% | +0.05% | +0.22% | 13/24 | 27.85 → 27.67 |
| Mixed hold | +0.09% | −0.50% | −0.28% | 10/24 | 12.31 → 12.85 |
| RAID0 sequential | −6.63% | +2.00% | +2.58% | 14/24 | 9.36 → 10.06 |
| RAID0 mixed | −6.06% | +12.56% | +16.13% | 15/24 | 6.94 → 8.07 |
| RAID10 sequential | +1.48% | +1.79% | +0.12% | 15/24 | 23.84 → 16.93 |
| RAID10 mixed | +1.36% | +7.20% | −4.27% | 15/24 | 10.89 → 11.62 |
| RAID5 sequential | +1.06% | −0.56% | −0.92% | 11/24 | 9.49 → 9.62 |
| RAID5 mixed | −2.11% | −5.20% | +5.71% | 11/24 | 5.22 → 6.24 |
| RAID6 sequential | −8.80% | −2.88% | +0.54% | 10/24 | 10.39 → 10.44 |
| RAID6 mixed | −4.23% | −14.26% | −2.07% | 8/24 | 6.58 → 6.58 |

Across the 192 FIFO filesystem pairs, the stack led 99 times and
the median change was +0.99%. The earlier RAID10 mixed-read loss
did not repeat. RAID6 mixed reads and the empty guard were both
slower in this series.

To check those losses, a [second paired series](../benchmarks/results/s6-admission-recheck.csv.gz)
ran the same binary with the same CPU affinity after a host restart
with less background activity. The two series used the same
in-process fixtures and independent timing samples.

| Case | FIFO change, second series | Stack ahead | Longest FIFO wait, ms |
|---|---:|---:|---:|
| Empty guard | +1.16% | 15/24 | 0.48 → 0.46 |
| RAID0 sequential | −1.63% | 9/24 | 3.86 → 4.11 |
| RAID0 mixed | −1.06% | 11/24 | 1.03 → 1.09 |
| RAID10 sequential | −2.09% | 4/24 | 10.58 → 11.88 |
| RAID10 mixed | +0.97% | 13/24 | 7.58 → 7.60 |
| RAID5 sequential | −0.20% | 11/24 | 3.60 → 3.51 |
| RAID5 mixed | +0.20% | 13/24 | 0.99 → 1.00 |
| RAID6 sequential | −0.98% | 8/24 | 3.70 → 3.85 |
| RAID6 mixed | −0.05% | 12/24 | 1.01 → 0.97 |

The median FIFO change across the 192 filesystem pairs was −0.87%
with 81 wins. The unqueued control moved +0.15%. All four sequential
medians fell slightly, and the largest mixed-read loss of the first
series disappeared. For all three synthetic holds, the FIFO change
was within 0.14%. These short, scheduler-sensitive tests establish
the allocation savings. A device-level throughput improvement remains
unproven. FIFO and grace remain opt-in.

To build the paired probe, set `bin` to the directory containing the
release `libtau_shora.a` and use the library search path from that build.
Omit `-luring` for a library built without io_uring.

```sh
work=$(mktemp -d)
git show 2323f34:apps/shorafs/fair_requests.hpp |
    sed 's/fair_requests/control_requests/g' >"$work/admission_control.hpp"
clang++-18 -O2 -std=c++20 -pthread -Iinclude -Itests -iquote "$work" \
    -DTAU_SHORA_COMPARE_QUEUES benchmarks/shorafs-admission.cpp \
    "$bin/libtau_shora.a" -luring -o "$work/probe"
taskset --cpu-list 0-2 "$work/probe" >"$work/pairs.csv"
```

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

The shoraFS jobs regression covers cancellation in the middle and at
the tail, a new arrival after cancellation, head failure, an exception
while checking cancellation, survivor order, enrollment failure and
shutdown. To test actual FUSE with disposable
regular-file members, run the following in a FUSE-enabled guest. Add
`--prepare-only` for CLI and format checks without mounting. The
default layout is RAID10.

```sh
for layout in raid0 raid10 raid5 raid6; do
    python3 tests/integration/shorafs-fair.py --bin build/linux/x86_64/release --layout "$layout" || exit 1
done
```

All four layouts passed on Linux 7.0.0-44-generic under QEMU with
libfuse 3.14 and four workers. Each test interrupted a blocked client,
checked 32 reads issued by eight concurrent clients in each of five phases,
compared FIFO, adaptive and default mounts, detached a read-only mount
with open descriptors and performed cold checks. It also checked
exclusive path timings and intervening acquisition counts on the
read-only FIFO and writable adaptive mounts. A
killed client's request can be removed by the kernel before dispatch.
The deterministic cancellation test therefore also injects cancellation
inside the admission queue.
