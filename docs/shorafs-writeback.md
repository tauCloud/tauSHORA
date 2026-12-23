# S4 · Early file writeback at 95% occupancy

[Design and clocks](rfcs/0032-shorafs-writeback.md)
· [Windows](../benchmarks/results/s4-writeback-windows.csv)
· [Request tails](../benchmarks/results/s4-writeback-tails.csv)
· [Checkpoint members](../benchmarks/results/s4-writeback-members.csv)
· [Previous study](shorafs-pressure.md)
· [NAS reset pacing study](shorafs-pacing.md)

**Second-scale stalls remain.** With early writeback, 16 uniform
writes still took at least one second. On 12 of them a single member
spent at least half the caller's time in fsync. The option stays off
by default. All eight ordinary runs and four diagnostic runs include
read-only reassembly and a full byte comparison after cache loss.

## Ordinary runs

Each pair changes only early payload submission. Adjacent flush merging
is enabled throughout. The competing column reports achieved MiB/s.
All latency columns use milliseconds. The last column counts writes
and explicit syncs taking at least one second, including warm-up.

| Region | Early | Competing MiB/s | Write MiB/s | Write p99 / p99.9 | Write max | Sync max | Stalls W / S |
|---|---|---:|---:|---:|---:|---:|---:|
| Uniform | Off | 0 | 6.80 | 141.75 / 417.70 | 2,450.88 | 2,410.21 | 16 / 2 |
| Uniform | On | 0 | 7.88 | 146.57 / 345.47 | 1,665.78 | 822.21 | 8 / 0 |
| Uniform | Off | 26.25 | 8.57 | 117.82 / 218.23 | 1,265.13 | 403.68 | 1 / 0 |
| Uniform | On | 24.84 | 7.49 | 117.48 / 224.92 | 1,758.15 | 435.21 | 8 / 0 |
| Hot | Off | 0 | 61.54 | 2.34 / 30.60 | 120.33 | 1,406.43 | 0 / 2 |
| Hot | On | 0 | 74.59 | 1.50 / 45.54 | 170.58 | 176.79 | 0 / 0 |
| Hot | Off | 22.52 | 53.03 | 0.75 / 27.98 | 220.15 | 1,751.26 | 0 / 1 |
| Hot | On | 21.71 | 41.76 | 1.23 / 118.59 | 300.01 | 312.41 | 0 / 0 |

Without the competing writer, uniform throughput rose 16% and the
number of slow writes halved. Under competition, throughput fell 13%
and slow writes rose from one to eight. Hot writes stayed below a
second throughout. Their p99 largely misses GC. Under load the median
window GC p99 rose from 98.73 to 169.18 ms with the worker.

There was one run of each configuration. The competing file shares
the host filesystem with all four members. Other host activity varied
throughout. The no-competitor baseline was slower than its loaded
counterpart. These differences give no reliable speedup or guarantee
of bounded latency.

## Where the time went

There were 180,224 ordinary writes and 2,816 explicit syncs. For each
second-scale call take the member with the longest total data service
and compare each component with half of caller wall time. Check
journal FUA, preparation, checkpoint and reset waits separately.
The four members run in parallel. Their times must not be added to
estimate caller latency.

- Without early submission, 17 writes and five syncs stalled. The
  slowest write was operation 328 in window 6 without competition.
  Slot 0 queued for 0.399 ms and spent 2,425.89 ms in fsync. Its
  merge lock took less than one microsecond.
- With early submission, 14 of the 16 slow writes ran GC. Twelve
  were dominated by fsync, one by journal FUA and one by waiting for
  reset capacity. Under competition, operation 311 in window 19 spent
  1,635.20 of 1,758.15 ms in slot 2's fsync.
- The remaining two writes had no GC, publication or measured reset
  wait. Operation 897 in window 9 without competition took 1,357.59 ms.
  Operation 896 had queued a reset lasting 1,369.3 ms. Under competition,
  operation 763 in window 5 took 1,122.68 ms after operation 757 had
  queued a 1,134.0 ms reset. Those background intervals can overlap
  foreground calls. These samples alone cannot explain the stalls.

The largest per-request merge lock interval on any member was 609.18 ms
on demand and 343.04 ms with early submission. The longest foreground
wait for the worker was 18.28 ms. No one-second stall in the ordinary
runs was dominated by either wait. The next trace should time ordinary
payload and pointer writes and match their start and finish times to
the reset worker. Repeat on isolated storage before qualification.

## Active writeback probes

These four shorter runs insert Linux WAIT_BEFORE, WRITE and WAIT_AFTER
calls for the entire file before each measured foreground data fsync.
The waits expose pending page writeback and the submission can block.
The extra calls change timing. They cannot partition the unmodified
fsync in the ordinary runs or reveal time inside a physical drive.

| Early | Competing MiB/s | Write MiB/s | Write p99 / p99.9 | Write max | Sync max | Stalls W / S |
|---|---:|---:|---:|---:|---:|---:|
| Off | 0 | 8.02 | 98.89 / 236.61 | 1,203.81 | 268.54 | 1 / 0 |
| On | 0 | 8.69 | 109.69 / 212.80 | 787.25 | 228.60 | 0 / 0 |
| Off | 23.89 | 5.98 | 150.53 / 350.68 | 4,284.95 | 1,874.96 | 3 / 1 |
| On | 25.47 | 4.61 | 176.82 / 514.90 | 3,041.16 | 1,311.83 | 4 / 1 |

Three examples illustrate why changing submission time alone cannot
guarantee a faster commit. All times below are milliseconds.

| Competitor | Early | Window / write | Slot | Caller | Prior wait | Submit | Final wait | fsync |
|---|---|---|---|---:|---:|---:|---:|---:|
| Off | Off | 3 / 803 | 3 | 1,203.81 | 0.001 | 0.171 | 1,182.058 | 2.675 |
| On | On | 9 / 137 | 0 | 1,022.69 | 906.733 | 0.126 | 0.383 | 3.976 |
| On | On | 5 / 831 | 2 | 2,466.39 | 2.467 | 0.038 | 0.435 | 2,375.545 |

The first call stalls while draining newly submitted writeback. The
second waits on pages already being written. The third stalls inside
fsync after both waits. Under load, different slots in the same barrier
also stalled in different phases. In window 4, write 807 on demand,
slot 1 spent 1,833.06 ms in the final wait while slots 0, 2 and 3 each
spent over 1,833 ms in fsync.

The longest diagnostic write on demand, window 10 operation 596, spent
4,237.64 of 4,284.95 ms waiting for reset capacity. With early submission
the longest write, window 9 operation 938, ran GC and took 3,041.16 ms.
Its data barrier and journal FUA together took only 18.73 ms. The
remaining time is unresolved. The early sync in window 3 at operation
640 took 1,311.83 ms, with 1,311.62 ms in a checkpoint. Slots 0, 1
and 3 each spent more than 1,257 ms in checkpoint flushes.

The early workers submitted 285,139 payload ranges in the ordinary
runs and 109,424 during the diagnostic runs. No queue dropped a hint.
The peak foreground worker wait in the probes reached 280.42 ms.

## Method

We reused the [640 MiB workload](shorafs-pressure.md#workload) on ext4
in /tmp on Linux 6.18.40.1-microsoft-standard-WSL2. Four regular files
emulate zoned RAID10 members. The measured C++ filesystem path bypasses
FUSE. This study used no HC620 or Optane devices.

Each run starts with 608 MiB live. Seed 51003 drives aligned 64 KiB
overwrites across the entire 606 MiB data file or its first 4 MiB.
Each write is followed by a verified 4 KiB read of a second file.
A 64 MiB window contains 1,024 writes, 16 explicit syncs and a drain.
Ordinary runs have 32 uniform or 12 hot windows. Each diagnostic run
has 12 uniform windows. The competing writer cycles over a separate
256 MiB file with one fsync per MiB, targeting 32 MiB/s. Demand runs
first without a competitor. Early runs first under competition.

The same release binary ran all 12 jobs sequentially before regression
builds. Throughput includes reads, GC, syncs and the drain. Exclude
window 1 for throughput, percentiles and maxima in the comparison
tables. Percentiles are medians of per-window nearest ranks. The p99.9
is the second slowest write per window. Stall counts and per-member
phase peaks include warm-up. Durations include descheduling.

## Recovery and regression

The [file tests](../tests/fs/gc_test.cpp) stall a worker before it
enters the kernel, coalesce adjacent hints, fill the queue and check
that an overflow write survives reopen. Two barrier callers share one
successful fsync. An injected submission failure must fail both callers,
block later flushes and reject journal FUA. Two pipe fixtures force
actual Linux range-wait and fsync errors. Restoring the descriptor
cannot clear the failure. A three-zone reset with one lost pointer
tests reuse, timed submission, merge coverage and neighbor readback.

The [software fault runs](evidence/s4-writeback-cuts.log) cover 736
scheduled GC recovery images with write-back and 768 with per-request
durability. Those images exercise simulated publication and recovery.
The adapter tests above exercise actual file writeback. The store
suite also checks 1,950 crash and member-loss scenarios. All 218
release tests passed across 16 shards. The shoraFS subset passed ASan,
UBSan and leak detection. The benchmark validators
also reject mislabeled trials, missing member records and overlapping
timings.

In [QEMU](evidence/s4-writeback-vm.log) on Linux 7.0.0-44-generic,
RAID0, RAID10, RAID5 and RAID6 mounted with both options, survived a
process kill and cache-tier loss, passed the checker and remounted
with both options off. The legacy read-only and idle collection cases
also passed. Physical power interruption remains untested.

## Reproduction

Build the release target `shora_fs_steady` with benchmarks enabled.
Use a new results directory on the first invocation.

```sh
python3 benchmarks/shorafs-writeback.py /tmp/s4-wb --run "$BIN/shora_fs_steady" --scratch /tmp
python3 benchmarks/shorafs-writeback.py benchmarks/results --verify
python3 benchmarks/test_shorafs_steady.py
```

The [runner](../benchmarks/shorafs-writeback.py) retains raw traces in
the run directory. Omit `--run` to summarize existing raw files in a
directory with no summary files. Published tails include every
checkpoint, one-second outlier, and each window's worst ordinary write,
GC write, sync and reset wait. Window columns sum each slot's request
values and record the corresponding `max_` peaks. `wb_submit_ns` counts
worker time separately from foreground probe columns `wb_submitN_ns`.
`wb_bytes` counts hinted payload bytes submitted across replicas,
including relocations. Kernel and physical traffic can differ.
