# S4 · Hot overwrites and concurrent writes on four HC620 drives

**Second-long delays returned with concurrent writers and wider
random ranges.** The single-writer replay improved 4 KiB write p99
from 0.669 to 0.149 ms and burst throughput from 28.92 to 48.16 MiB/s
at equal work. It had no one-second calls. The wider run had 170
writes and five syncs lasting at least one second. The longest write
took 2.80 s. Every affected phase recorded GC relocation.

## Test setup

On tauNAS001, Linux 7.3.4+deb13-amd64 served a FUSE mount backed by
native four-HC620 RAID10 with 64 KiB member units. The test file held
19 GiB on a 20 GiB logical volume with forty 512 MiB zones. The **95%
figure is logical occupancy**. The member disks had more free space.
Both runs reused the previous disposable volume with drive write caches
enabled. They used `--linux --pipeline-writes --pace-resets`, 64 KiB of
RAM cache, no stripe or external clean cache and a fresh 512 MiB direct
staging file within the same 8 GiB Optane region at offset 1 GiB.
[Grouped allocation](rfcs/0038-shorafs-staging-groups.md) changes page
reuse and writeback. A successful sync still waits for the HDDs.

Throughput includes data generation, writes and syncs. Phase timers
exclude space queries, verification and mounts. Latencies are nearest-rank
milliseconds pooled by syscall. A stall is a call lasting at least one
second. Concurrent calls can stall together. The counts measure affected
calls, not distinct episodes. Each variant ran once. Initial write
pointers, GC work and system load varied.

## Single writer, equal work

The [reserve baseline](shorafs-reserve.md) and this version both ran
the [same replay](../benchmarks/shorafs-soak.py) with a 512 KiB hot
range for 4 KiB requests, 8 MiB for 64 KiB requests and a 384 MiB span
for streaming and bursts. The first 45 groups contain 180 passes and
11 bursts of 576 MiB each, including a final sync per burst.

The 4 KiB write p99 fell by 78% and burst throughput rose by 67%.
The burst sync maximum rose from 85 to 113 ms across eleven samples.
Sequential throughput changed by less than 1%. Neither version saw
one-second calls in this window.

| Policy | GiB | Seconds | MiB/s | Moved GiB | Resets | Writes | Syncs | Write stalls | Sync stalls |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Reserve | 76.500 | 894.1 | 87.62 | 14.26 | 181 | 1,046,016 | 2,711 | 0 | 0 |
| Grouped | 76.500 | 791.0 | 99.03 | 14.21 | 181 | 1,046,016 | 2,711 | 0 | 0 |

| Workload | MiB/s | Write p50 | Write p99 | Write p99.9 | Max write | Sync p99 | Max sync | Write stalls | Sync stalls |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Reserve 128 KiB stream | 132.60 | 0.075 | 35.055 | 78.619 | 373.470 | 72.597 | 100.603 | 0 | 0 |
| Grouped 128 KiB stream | 131.93 | 0.090 | 34.878 | 78.287 | 357.926 | 75.822 | 114.429 | 0 | 0 |
| Reserve 4 KiB hot | 12.44 | 0.092 | 0.669 | 2.088 | 111.976 | 65.658 | 335.016 | 0 | 0 |
| Grouped 4 KiB hot | 13.54 | 0.088 | 0.149 | 0.303 | 133.405 | 55.657 | 101.000 | 0 | 0 |
| Reserve 64 KiB hot | 37.96 | 0.173 | 47.128 | 58.008 | 117.799 | 169.230 | 794.473 | 0 | 0 |
| Grouped 64 KiB hot | 49.32 | 0.160 | 43.522 | 49.836 | 109.251 | 127.646 | 131.119 | 0 | 0 |
| Reserve 64 KiB burst | 28.92 | 0.821 | 30.922 | 92.786 | 178.683 | 85.360 | 85.360 | 0 | 0 |
| Grouped 64 KiB burst | 48.16 | 0.166 | 20.122 | 92.120 | 197.567 | 112.765 | 112.765 | 0 | 0 |

## Single writer, entire runs

The new version handled 1,626,112 writes and 4,217 syncs including
the final restore group. There were 765,952 staged writes and exactly
765,952 scratch writes. Each aligned 4 KiB request always takes one
scratch write. Subtracting these from `slot_writes` leaves an average
of 1.00 scratch write per 64 KiB request, down from 8.92 on the previous
run. These are shoraFS submissions. The device can merge or split them.
The fast path reused 323,966 dirty entries. The other changes and the
different initial layouts prevent attributing the p99 change to this
path alone.

The longest sync fell from 794 to 131 ms. The longest 4 KiB write
increased from 112 to 133 ms despite the lower p99. The collector
used 206 loans, with no synchronous whole-victim fallback.

| Policy | GiB | Seconds | MiB/s | Moved GiB | Resets | Writes | Syncs | Write stalls | Sync stalls |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Reserve | 105.312 | 1227.1 | 87.88 | 19.43 | 248 | 1,439,744 | 3,735 | 0 | 0 |
| Grouped | 118.938 | 1224.5 | 99.46 | 21.82 | 280 | 1,626,112 | 4,217 | 0 | 0 |

## Expanded working sets and concurrency

[Concurrent replay](../benchmarks/shorafs-concurrent.py) alternated
four and eight client threads in complete pairs for at least 1,200
seconds. All used `pwrite` and `fsync` on one shared file descriptor.
A barrier starts each phase. Client ranges are disjoint within a phase.
All client intervals must overlap. The FUSE loop still processes one
request at a time and shares the filesystem lock with maintenance.
Client times include queueing and waits behind another client's sync.
Each sync covers the filesystem. Per-phase throughput uses the interval
from first client start to last completion.

| Phase | Address range | Total writes per phase | Sync per client |
|---|---:|---:|---|
| 4 KiB uniform random with replacement | 32 MiB | 4,096 | Every 256 writes |
| 64 KiB uniform random with replacement | 1 GiB | 1,024 | Every 128 writes |
| 64 KiB burst in shuffled 1 MiB groups | 1 GiB | 4,096 | Once at end |

The random address ranges grew by factors of 64 and 128. The burst
writes 256 MiB across the larger range. Address span differs from dirty
occupancy. The active writeback threshold remains 4–8 MiB. The two
concurrency levels have the same byte counts per phase but different
offset streams and burst sync counts. This is a stress test. It does
not isolate the cost of adding threads to the single-writer replay.

| Clients and workload | MiB/s | Write p50 | Write p99 | Write p99.9 | Max write | Sync p99 | Max sync | Write stalls | Sync stalls |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 4 × 4 KiB hot | 4.64 | 0.104 | 67.418 | 278.728 | 1284.842 | 340.150 | 1153.069 | 7 | 1 |
| 4 × 64 KiB random | 11.03 | 1.508 | 329.078 | 578.108 | 1957.987 | 634.628 | 1921.192 | 3 | 2 |
| 4 × 64 KiB burst | 24.19 | 1.020 | 210.040 | 408.309 | 1309.208 | 219.936 | 434.617 | 18 | 0 |
| 8 × 4 KiB hot | 5.55 | 0.101 | 152.351 | 307.886 | 559.419 | 321.097 | 344.423 | 0 | 0 |
| 8 × 64 KiB random | 10.17 | 14.985 | 585.950 | 1435.111 | 2496.886 | 712.450 | 821.177 | 90 | 0 |
| 8 × 64 KiB burst | 20.96 | 3.013 | 429.924 | 763.374 | 2804.295 | 994.030 | 2326.188 | 52 | 2 |

| Clients | GiB | Seconds | MiB/s | Writes | Syncs | Write stalls | Sync stalls |
|---|---:|---:|---:|---:|---:|---:|---:|
| 4 | 9.844 | 595.01 | 16.94 | 276,480 | 840 | 28 | 3 |
| 8 | 9.844 | 641.58 | 15.71 | 276,480 | 960 | 142 | 2 |
| Both | 19.688 | 1236.58 | 16.30 | 552,960 | 1,800 | 170 | 5 |

### Where calls stalled

All 175 calls lasting a second or more fell in 26 of the 75 phases
that recorded relocation. The other 105 phases recorded neither
relocation nor a reset and had no one-second calls. The
[affected phase table](../benchmarks/results/s4-hc620-concurrent-stalls.csv)
proves overlap in 21 phases, including 16 in which all writers had
overlapping slow calls. In the first eight-client burst, seven writes
and one sync were waiting at the same time. Overlap uses conservative
bounds from the client intervals and individual durations. Counters
sampled between phases cannot attribute a particular syscall to a
particular GC turn.

| Mount counter | Serial grouped | Concurrent |
|---|---:|---:|
| Peak dirty MiB | 9.69 | 9.25 |
| Scratch writes per staged call | 1.00 | 1.00 |
| Worker share of drained bytes | 81.79% | 76.50% |
| Productive GC turns | 2,819 | 2,521 |
| Allocation assists | 242 | 1,321 |
| Synchronous collection attempts | 0 | 41 |
| Of those, during sync | 0 | 3 |
| Max incremental turn, ms | 168.94 | 389.43 |
| Max synchronous collection, ms | 0 | 1,557.33 |
| Max sync drain, ms | 126.15 | 2,321.41 |
| Max sync HDD barrier, ms | 65.43 | 32.26 |

The wider replay moved 18.97 GiB for 19.69 GiB of client data and
released 77 zones. It spent 224.43 s reading GC sources and 109.62 s
publishing moves. It never ran out of scratch slots. The longest
synchronous collection began with a 128 KiB request, 256.37 MiB of
total free append capacity and only 255.875 MiB in the largest tail.
The [loan rule](rfcs/0037-shorafs-reserve.md) requires 256 MiB left in
one destination after the loan. That request could not borrow. The
fallback moved 116.81 MiB in one turn. The longest drain alone
exceeded two seconds. The longest HDD sync barrier took 32 ms.
These maxima can occur in different calls.

The next experiment should start evacuation using the remaining
contiguous loan budget and the measured cost of reading a fragmented
victim. Track queue wait and GC work per foreground request. Preserve
the half-zone safety floor and replan between slices. Compare the
same concurrent replay before changing defaults.

## Verification and reproduction

After the serial run, the service removed the staging file and
compared all 19 GiB with regenerated data on an HDD-only remount.
After the concurrent run it removed staging again, checked the changed
first GiB byte for byte on HDD before restoring that span, then checked
all 19 GiB on another remount. Both full-file hashes matched the
original. Neither mount left dirty pages or reported a cache error.
The drives recorded no new I/O errors or timeouts. The limited Optane
mapping was detached. Fault injection was software-only.

The [test evidence](evidence/s4-concurrent.log) includes build hashes,
recovery counts, sanitizer and VM results and remount digests. Use the
[serial commands](../benchmarks/README.md#hc620-long-overwrite-and-burst-test)
to validate the [grouped trace](../benchmarks/results/s4-hc620-soak-grouped.jsonl.gz)
against its [CSV](../benchmarks/results/s4-hc620-soak-grouped.csv).
The [concurrent command](../benchmarks/README.md#concurrent-hc620-overwrites)
checks the [client trace](../benchmarks/results/s4-hc620-concurrent.jsonl.gz),
regenerates the expected changed-data hash and reproduces the
[concurrent CSV](../benchmarks/results/s4-hc620-concurrent.csv).

The offline verifier keeps one slot per 4 KiB page of the 1 GiB
overwrite range. It can reuse up to eight reference digests for the
fixed seed and plan in one process. Every call still validates the
supplied phase records and compares the complete readback, including
when requesting only a prefix or a detail table. The on-disk workload
generator and restoration code are unchanged.

In a local three-run Python 3.12.13 comparison, the 60-group test with
a 32-group prefix, full report, stall table and invalid inputs took 1.06 s
at the median, down from 2.81 s. Peak RSS fell from 76,876 to
61,588 KiB. All ten published concurrent tables replayed byte for byte.
Some larger Python test runs on the same WSL host terminated with
SIGSEGV, including runs with the original verifier. The cause is
unresolved. The timing comparison covers completed runs only.
