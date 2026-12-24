# S4 · Long overwrites and burst syncs on four HC620 drives

The [reserve retest](shorafs-reserve.md) repeats the assisted workload
with an earlier collection trigger and support for writable source tails.

## What was measured

The [capacity study](shorafs-capacity.md) ended with two stream writes
over one second in four passes. This test reuses that 20 GiB logical
volume on tauNAS001. The 19 GiB file occupies 95% of its capacity
throughout. The four physical drives have much more space. Neither
physical 95% occupancy nor a broad random working set is covered here.

Linux 7.3.4+deb13-amd64 ran the userspace mount over native RAID10
with 64 KiB member units and 512 MiB logical zones. Both runs used
`--linux --no-stripe-cache --cache-bytes 65536 --pipeline-writes --pace-resets`
and a new 512 MiB direct staging file. The only Optane mapping was
the existing 8 GiB ext4 region starting at 1 GiB. The external clean
tier was disabled. Drive write caches stayed enabled.

Both variants use the [new dirty thresholds](rfcs/0036-shorafs-gc-slices.md#dirty-backlog),
packed writeback and a limit of one 8 MiB relocation group per worker
turn. **Sliced** starts up to one third of a zone above the reserve
and relies on the worker for incremental progress. **Assisted** lets
overwrites invalidate more old data before copying. It waits for the
reserve on this volume and allows one allocation-side turn before a
loan. A synchronous fallback can still collect a whole victim. The
two runs began with identical file contents but different physical
layouts and write pointers.

## Workload and timing

The [replay](../benchmarks/shorafs-soak.py) issues a single stream of
blocking calls. Each pass updates the same 384 MiB region.

| Phase | Data per phase | Write order | Sync interval |
|---|---:|---|---|
| Stream | 384 MiB | consecutive 128 KiB | 64 MiB |
| Hot 4 KiB | 8 MiB | random within 512 KiB | 256 calls |
| Hot 64 KiB | 8 MiB | shuffled once over 8 MiB | end |
| Burst 64 KiB | 576 MiB | shuffled 1 MiB groups with shuffled 64 KiB writes | end |

Four passes make one group. Every 16 passes a burst precedes the next
ordinary group. The burst covers the 384 MiB region once and revisits
192 MiB. It submits more bytes than the stage capacity but does not
require that much simultaneous dirty space. The earlier low-fill burst
touched 576 MiB of distinct data. Different locality, occupancy and GC
make a direct speedup ratio against that single sample misleading.

The first group boundary after 1,200 seconds of timed phases triggers
one final group with the original data pattern and no extra burst.
The full tables include that group. The first four passes are also
reported separately to match the previous short test. Throughput uses
phase wall time including data generation, writes and syncs. The last
write of each phase is read back and space counters are sampled outside
that time. Latencies are pooled nearest-rank durations around individual
`pwrite` and `fsync` calls. A stall counts at one second or longer.

## First run diagnosis

The sliced worker completed 4,379 productive turns and yielded after
4,230 partial publications. Its longest turn was 389 ms. Allocation
still fell back to synchronous collection 91 times. The longest such
attempt took 1,247 ms. Only one full checkpoint ran, taking 36 ms.

All 54 stream stalls coincided with the call that completed an 8 MiB
window. Another two stalls occurred in 4 KiB writes and seven in burst
writes. These 63 calls fell in 58 phases. Each of those phases recorded
at least 131.5 MiB of relocation. The phase counters and the duration
of synchronous collection point to a backlog at placement. There is
no per-call lock or device trace proving the cause of every stall.

## Equal work and remaining stalls

Compare the first 45 ordinary groups of each run, including 11 bursts
and excluding restoration. This is the full common prefix before the
shorter replay restored the file. Both issued 1,046,016 writes and
2,711 syncs over 76.5 GiB. The CSV window is `first45groups`.

| Policy | Mixed MiB/s | Writes ≥ 1 s | Syncs ≥ 1 s | Longest write (ms) | Longest sync (ms) |
|---|---:|---:|---:|---:|---:|
| Sliced | 64.89 | 61 | 0 | 1,311.55 | 203.66 |
| Assisted | 84.42 | 24 | 2 | 2,454.94 | 1,511.53 |

With assistance, mixed throughput rose 30% and writes taking at least
one second fell 61%. The longest write grew by 1.14 s. The first four
passes alone miss this regression. The same 45 groups moved 18.47 GiB
with assistance compared with 41.34 GiB in the first run, measured
from the initial sample to the end of the 45th group. One run per policy on a reused
volume cannot separate the effects of scheduling and initial layout.

Over the full assisted run, the longest incremental turn took 149 ms.
There were still 75 synchronous collection attempts, the longest
taking 2.37 s. The two slow syncs followed 8 MiB of hot 64 KiB writes.
All 14 syncs after 576 MiB bursts finished within 160 ms. Burst write
calls themselves still stalled three times.

At the start of the two phases with slow syncs, free append space
was only 6.60 and 5.43 MiB above the 512 MiB reserve. Each phase
overwrote 8 MiB, relocated 129.02 or 107.62 MiB and released one
zone. All 27 assisted stream stalls again occurred on calls completing
an 8 MiB window.

The longest sync drain took 1.48 s. No HDD barrier within sync exceeded
65 ms. These are separate maxima. A long drain can include waiting for
append space during publication. The next measurement should record the
available destination tails, live bytes per candidate, rejected loan
reason and fallback duration for each slow allocation. Check whether a
pending publication that barely exceeds ordinary space needs an earlier
collection turn. Keep the reserve proof and HDD sync requirement intact.

## Results

Times are in milliseconds. The two rightmost columns count writes and syncs
lasting at least one second.

| Workload | MiB/s | Write p99 | Write p99.9 | Max write | Sync p99 | Max sync | Write stalls | Sync stalls |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Sliced stream | 90.00 | 40.431 | 91.427 | 1311.553 | 81.909 | 116.391 | 54 | 0 |
| Sliced hot 4 KiB | 9.70 | 0.878 | 2.644 | 1247.975 | 120.152 | 133.152 | 2 | 0 |
| Sliced hot 64 KiB | 34.52 | 45.540 | 59.215 | 93.678 | 185.773 | 203.659 | 0 | 0 |
| Sliced burst 64 KiB | 25.14 | 36.652 | 97.511 | 1266.968 | 131.895 | 131.895 | 7 | 0 |
| Assisted stream | 121.21 | 35.033 | 81.426 | 2454.941 | 72.213 | 134.662 | 27 | 0 |
| Assisted hot 4 KiB | 13.08 | 0.155 | 0.307 | 1202.934 | 106.759 | 168.589 | 2 | 0 |
| Assisted hot 64 KiB | 35.29 | 46.608 | 57.016 | 65.561 | 835.332 | 1511.532 | 0 | 2 |
| Assisted burst 64 KiB | 30.14 | 27.818 | 91.692 | 1424.149 | 159.697 | 159.697 | 3 | 0 |

| Mixed workload | Seconds | MiB | MiB/s | Writes | Syncs | Write stalls | Per 10k writes |
|---|---:|---:|---:|---:|---:|---:|---:|
| Sliced | 1231.5 | 79936 | 64.91 | 1,067,008 | 2,771 | 63 | 0.590 |
| Assisted | 1229.1 | 104064 | 84.67 | 1,388,544 | 3,614 | 32 | 0.230 |

GC totals include work after mount, between timed phases and at
shutdown. Read and publication times are components of move time.
Barrier and logical reset times cover the final release operation.
Deferred physical resets can finish later.

| Mount counters | Sliced | Assisted |
|---|---:|---:|
| First sampled free append space (MiB) | 628.97 | 844.53 |
| Zones released | 240 | 250 |
| Relocated (MiB) | 43513.1 | 25100.6 |
| Productive turns | 4379 | 2427 |
| Allocation assists | 0 | 264 |
| Yields | 4230 | 2252 |
| Fallback attempts | 91 | 75 |
| Max turn (ms) | 388.7 | 149.11 |
| Max fallback (ms) | 1247.03 | 2367.63 |
| Source reads (s) | 177.14 | 98.44 |
| Publication (s) | 226.93 | 130.34 |
| All moves (s) | 420.61 | 239.11 |
| GC barrier (s) | 1.44 | 1.35 |
| Remaining logical reset (s) | 2.97 | 2.27 |
| Peak dirty (MiB) | 8.0 | 9.31 |
| Final trigger (MiB) | 4.02 | 4.38 |
| Worker share of drained bytes (%) | 83.74 | 83.07 |
| Max sync drain (ms) | 180.59 | 1482.66 |
| Max sync barrier (ms) | 31.51 | 64.59 |
| Max full checkpoint (ms) | 36.29 | 36.88 |

## Verification

The [test log](evidence/s4-soak.log) records software fault injection,
VM checks and the hardware digests. Each completed hardware run closed
with zero dirty bytes, removed the stage and reopened on HDD alone.
The verifier compared the entire 19 GiB file with regenerated data.
Drive error and timeout counters did not increase. The bounded Optane
mapping was detached. Physical power loss remains untested.

Use the [offline commands](../benchmarks/README.md#hc620-long-overwrite-and-burst-test)
to recompute the summaries from the compressed request traces.

- Sliced [trace](../benchmarks/results/s4-hc620-soak-sliced.jsonl.gz) and [summary](../benchmarks/results/s4-hc620-soak-sliced.csv)
- Assisted [trace](../benchmarks/results/s4-hc620-soak-assisted.jsonl.gz) and [summary](../benchmarks/results/s4-hc620-soak-assisted.csv)
