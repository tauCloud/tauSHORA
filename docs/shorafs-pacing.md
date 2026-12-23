# S4 · Reset scheduling and write latency on tauNAS001

[Dispatch and timestamps](rfcs/0033-shorafs-reset-pacing.md)
· [Windows](../benchmarks/results/s4-pacing-windows.csv)
· [Request tails](../benchmarks/results/s4-pacing-tails.csv)
· [Checkpoint members](../benchmarks/results/s4-pacing-members.csv)
· [Earlier WSL2 study](shorafs-writeback.md)

**No one-second stall occurred in either policy.** Across two
counterbalanced trials, 360,448 writes and 5,632 explicit syncs, the
slowest write took 38.19 ms and the slowest sync took 9.47 ms. The
baseline also passed this particular test. These results cannot show
that the new scheduler fixed the stalls seen on the previous host.

**This was an independent-storage simulation.** All four emulated
members were files on a single passed-through Intel Optane device on
tauNAS001. The production goal is four HC620 host-managed SMR members
with Optane as an optional T1 cache. The measured path did not exercise
head movement, hardware zone reset or T1 saturation. No HC620 was
written. The [hardware acceptance work](roadmap.md#s3-to-s8) remains open.

## Results

Each row pools the two trials. Skip the first 64 MiB window of each
run for throughput, percentiles and table maxima. Throughput is logical
bytes divided by total window time, including reads, syncs, collection
and drain. Percentiles are medians of per-window nearest ranks. The
competing rate is measured. Latencies are milliseconds.

| Region | Pacing | Competing MiB/s | Write MiB/s | Write p50 | Write p99 / p99.9 | Write max | Sync max |
|---|---|---:|---:|---:|---:|---:|---:|
| Uniform | Off | 0 | 21.668 | 0.344 | 32.735 / 33.503 | 38.194 | 8.866 |
| Uniform | On | 0 | 21.454 | 0.366 | 32.987 / 33.798 | 36.934 | 8.847 |
| Uniform | Off | 31.90 | 21.486 | 0.344 | 32.912 / 33.713 | 37.033 | 9.471 |
| Uniform | On | 31.90 | 21.482 | 0.360 | 33.081 / 33.866 | 37.112 | 8.989 |
| Hot | Off | 0 | 174.202 | 0.280 | 1.089 / 4.686 | 6.117 | 4.900 |
| Hot | On | 0 | 175.426 | 0.282 | 1.098 / 4.727 | 5.982 | 4.973 |
| Hot | Off | 31.78 | 174.801 | 0.281 | 1.082 / 4.745 | 6.181 | 5.373 |
| Hot | On | 31.90 | 174.752 | 0.279 | 1.125 / 4.709 | 6.042 | 5.310 |

Counting warm-up, verified reads peaked at 2.61 ms, drain at 0.84 ms
and background reset service at 3.16 ms. All 20,568 reset groups
completed. Each run ended with cache loss, read-only assembly, journal
replay and a full comparison of both files.

### What overlapped

A write counts once if any member's actual pointer-lock, publication
or payload interval intersects an executing reset group. This is a
narrower test than a reset running anywhere during the caller's request.
The table covers steady uniform writes in both trials. Each row
contains 4,858 writes with GC and 58,630 ordinary writes.

| Extra writer | Pacing | GC writes overlapping | Ordinary writes overlapping | Ordinary p99 ms | GC p99 ms | Reset service total ms |
|---|---|---:|---:|---:|---:|---:|
| Off | Off | 1,554 | 1,919 | 0.821 | 33.919 | 1,777 |
| Off | On | 172 | 4,191 | 0.821 | 34.217 | 2,488 |
| On | Off | 1,558 | 1,877 | 0.804 | 34.217 | 1,814 |
| On | On | 172 | 4,344 | 0.818 | 34.108 | 2,570 |

The 250 µs grace shifted reset activity from the collecting write to
later writes. It cut intersections on GC writes by about 89%, but
ordinary writes encountered more than twice as many. Reset service
time increased and uniform throughput changed by at most 1%. Keep
`--pace-resets` opt-in. Before changing the default, test shorter or
adaptive dispatch delays on separate HDD members.

### Per-member intervals

Across all windows the largest per-request member sums were 0.132 ms
acquiring the pointer lock, 0.569 ms validating and publishing write
pointers and 1.397 ms writing payloads. These maxima can come from
different requests. The longest single-slot data fsync total was
8.217 ms. All clocks measure wall time, including descheduling.

The slowest write occurred in trial 1, uniform without pacing or extra
traffic, window 16, write 586. It collected four zones. Slot 0 issued
nine payload writes, spending 0.0008 ms acquiring pointer locks,
0.113 ms publishing pointers and 0.700 ms writing payload. It overlapped
reset service for 0.028 ms during those writes. Its fsync took 5.739 ms.
The whole data barrier across four parallel slots took 7.219 ms.
Remaining time includes the rest of GC and filesystem work. The slowest
sync, trial 2 under competition without pacing, spent 9.401 ms in a
checkpoint (window 29, operation 896).

## Environment and controls

- tauNAS001, Debian Linux 7.3.4+deb13-amd64, 16 vCPUs, 31 GiB usable RAM.
  One temporary 8 GiB ext4 filesystem on a length-limited direct-I/O
  loop over Intel SSDPEL1K375GA, 4 KiB logical blocks, separate from
  the QEMU system disk. The job ran unprivileged inside a private
  mount namespace. The mount and loop were released after the run.
- [Same workload](shorafs-pressure.md#workload) as the prior 640 MiB
  RAID10 studies. 608 MiB live, 320 logical zones, 1 MiB physical zones,
  no open or active limit in this timing matrix. 64 KiB aligned writes
  span 606 MiB or a hot 4 MiB. Verify a random 4 KiB page from a second
  2 MiB file after each write. Sync every 64 writes and drain each window.
- Seed 51003, 2 MiB automatic RAM cache, no external tier or stripe cache,
  grouped releases at depth eight, merging enabled, early writeback and
  active writeback probes disabled. Each pair changes only dispatch.
  A separate 256 MiB file on the same Optane volume receives one
  synchronous 1 MiB write per tick when competing I/O is enabled.
- Each of the 16 runs used one release binary. Uniform runs wrote 2 GiB
  each over 32 windows and hot runs wrote 768 MiB over 12 windows.
  In trial 1 the baseline went first without competition and second
  with competition. Trial 2 reversed both orders. Total logical traffic
  was 22 GiB. The 32 raw files matched their remote SHA-256 checksums.
- The limited-zone extension was added after launching this matrix.
  It applies only to devices with finite limits. The benchmark binary
  used the same unlimited dispatch path as the final build. The host,
  kernel and storage all changed relative to WSL2. No individual change
  can be credited with removing the previous seconds-long delays.

## Recovery and checks

The [tests](../tests/fs/gc_test.cpp) cover full versus mixed groups,
the 128-open limit, queue pressure, reset timestamps, a waiting drain,
failure on the second group and recovery over a quarantined predecessor.
Additional four-layout simulations lose the external clean tier at 95%
occupancy and verify the entire file again after reassembly. Protected
layouts also lose one member. These simulations scale down zone sizes.

[Software cuts](evidence/s4-pacing-cuts.log) cover a separate 736 paced
recovery images in write-back mode and 768 in per-request mode, with
reassembly, degraded reads and interrupted checkpoint repair. The
[QEMU FUSE test](evidence/s4-pacing-vm.log) enables all three switches
for RAID0, RAID10, RAID5 and RAID6 before SIGKILL, cache loss, checking
and remount with defaults. No power interruption was performed.

All 218 release tests passed. The shoraFS subset produced the same
output on tauNAS001 and the development host (32,623 assertions), and
passed again with AddressSanitizer, UndefinedBehaviorSanitizer and leak
detection enabled. Per-request durability passed 34,615 assertions.

## Reproduction

Use an existing, writable scratch filesystem with at least 4 GiB free
and a new results directory. The runner creates regular files only.
It does not prepare or format storage.

```sh
python3 benchmarks/shorafs-pacing.py /tmp/s4-runs --run "$BIN/shora_fs_steady" --scratch "$SCRATCH"
python3 benchmarks/shorafs-pacing.py benchmarks/results --verify
python3 benchmarks/test_shorafs_steady.py
```

The [runner](../benchmarks/shorafs-pacing.py) validates all 352 windows
against the raw requests. The published subset retains checkpoint and
slow calls plus each window's worst pointer-lock, publication, payload
and member-overlap request. The window columns `ordinary_shared` and
`collecting_shared` count intersecting writes. `overlapping_writes`
counts intersections anywhere in the request. Time totals prefixed
`ordinary_` and `collecting_` sum across members and can exceed caller
wall time. See [the timing definitions](rfcs/0033-shorafs-reset-pacing.md).
