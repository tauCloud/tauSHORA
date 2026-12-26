# S6 · Format 3 file I/O on native v9

In the 51,628-zone simulation, the median throughput of 1 MiB appends
rose from 144 to 436 MiB/s with file staging off. The 4 KiB mixed
workload rose from 1.49 to 36.32 MiB/s. On a smaller volume at 95%
logical occupancy, mixed throughput improved 45% without staging and
60% with staging. These figures cover the in-process filesystem, native
RAID10 and simulated members. They exclude FUSE and physical storage.

## Changes and limits

* Every foreground placement previously requested a report of every
  volume zone. Two hints now identify candidate hot and cold tails.
  A hit requires an existing non-empty tail of the right class, a fresh
  single-zone report and enough room for the complete request. The
  filesystem holds a volume lease. Only normal placement and GC can
  consume another empty zone. The slow path counts all planned empty
  zones as consumed even if the edit fails, and leaves four more for the
  maximum dynamic reserve. GC invalidates both hints before moving data.
  Near the reserve, normal space checks and the existing loan policy apply.
* A 4 KiB replacement near the start of an 8 MiB extent used to feed
  almost 16 MiB of zeroes into the CRC32C routines to rebase suffix
  checkpoints. A 2,176-byte table advances the difference between CRCs
  by any page-aligned step through 64 KiB. The media encoding, verification
  interval and split boundary reads are unchanged.
* A direct-mapped array of 512 verified metadata slots costs 36 KiB on
  this build. Every publication changes the transaction number, invalidating
  previous entries. The cache holds no file data. In the large random-read
  phase 9,450 of 9,642 node and proof accesses reused verified slots.
  Reading 4 MiB of random data still verified 64 MiB of file payload.
* Format 3 appends of at least 1 MiB now drain older buffered writes and
  skip the volatile 8 MiB aggregation window. Smaller appends and overwrite
  batching keep their previous behavior. A successful sync still waits
  for HDD persistence. Losing dirty T1 data fails the drain and prevents
  a following append from becoming visible.

## Measurements

The [benchmark](../benchmarks/shorafs-v9-perf.cpp) uses four sparse
RAID10 members with 4 KiB sectors and 64 KiB stripe units. The large
profile has 51,632 physical zones per member and 51,628 logical zones
of 512 MiB each. It writes a 128 MiB file. The compact profile uses
44 physical zones per member and 40 logical zones of 4 MiB each. It
writes 152 MiB to reach 95% of 160 MiB before the random phases. Both
use the default metadata arena. Each profile runs once with clean file
and stripe caches disabled, then again on fresh members with those same
settings plus pipelined writes and a 4 MiB simulated T1 device.

Each run appends in 1 MiB calls, performs 1,024 random 4 KiB reads,
then alternates 4 KiB writes and reads for 512 calls on the large
profile or 2,304 on the compact one. The seeded trace spans the entire
file. A sync follows each group of 32 calls and any final partial group.
The benchmark checks every read, removes the volatile adapters after
sync, reopens read-only and compares the entire file. Each compact
mixed phase reset three zones and relocated 12,111,872 bytes with T1 off
or 12,107,776 bytes with T1 on. Baseline and optimized runs matched in
GC work and payload verification bytes. This short trace measures
addressing and admission cost. It does not establish steady-state behavior
at full-drive occupancy.

[Raw results](../benchmarks/results/s6-shorafs-v9-perf.csv) contain
six paired runs on a shared host pinned to logical CPU 20 with alternating
build order. Each cell shows the median of the six per-run statistics
for 28ca190 → optimized. Compare builds within each row. The fixed
profile order can affect allocator reuse. Throughput includes syncs,
trace generation and data checks. Latencies are nearest-rank call times
including the corresponding trace and check work. The last column is
the phase total of filesystem drain and barrier time, excluded from
individual call latencies.

| Profile | T1 + pipeline | Phase | MiB/s | p50 µs | p99 µs | Sync ms |
|---|---|---|---:|---:|---:|---:|
| Large | Off | 1 MiB append | 143.65 → 436.10 | 6274.45 → 1595.23 | 11292.30 → 2759.48 | 75.35 → 81.43 |
| Large | Off | 4 KiB read | 94.01 → 96.91 | 39.43 → 38.24 | 83.50 → 82.11 | 0.01 → 0.01 |
| Large | Off | 4 KiB mixed | 1.49 → 36.32 | 138.63 → 79.04 | 6764.56 → 247.00 | 2.64 → 2.38 |
| Large | On | 1 MiB append | 460.18 → 806.20 | 102.14 → 685.00 | 16182.03 → 1246.20 | 57.02 → 55.05 |
| Large | On | 4 KiB read | 85.54 → 98.37 | 42.67 → 37.15 | 98.07 → 96.02 | 0.01 → 0.01 |
| Large | On | 4 KiB mixed | 1.92 → 40.11 | 21.43 → 24.15 | 89.23 → 83.26 | 1044.12 → 37.39 |
| Compact | Off | 1 MiB append | 766.63 → 748.43 | 736.89 → 710.43 | 1755.54 → 1988.59 | 71.69 → 70.97 |
| Compact | Off | 4 KiB read | 89.30 → 95.85 | 40.10 → 37.58 | 97.67 → 83.04 | 0.01 → 0.01 |
| Compact | Off | 4 KiB mixed | 24.80 → 35.99 | 94.77 → 84.43 | 639.48 → 252.13 | 8.64 → 8.22 |
| Compact | On | 1 MiB append | 610.83 → 871.05 | 125.63 → 666.16 | 14091.90 → 1257.00 | 0.11 → 65.77 |
| Compact | On | 4 KiB read | 91.92 → 98.86 | 40.10 → 36.99 | 90.53 → 93.24 | 0.01 → 0.01 |
| Compact | On | 4 KiB mixed | 24.61 → 39.32 | 20.35 → 19.72 | 85.64 → 76.42 | 308.47 → 176.89 |

The large append phase now needs one full placement scan for 128 calls.
The remaining 127 calls reuse the active tail. The improvement in large
mixed writes with T1 is mainly in sync time. The application still sees
the cost of staging its dirty pages.

Skipping the aggregation window raises staged append p50 because more
calls now submit data themselves. The staged compact append phase also
spends more time inside sync. Compact unstaged append throughput fell
2.4% and p99 increased. Small read differences are sensitive to host
scheduling. Hardware throughput and long-tail latency need separate
measurement.

## Reproduce

Build the same benchmark against each revision's own headers and
matching release library. The helper uses simulated devices and needs
no device privileges. Use the normal write-back build for the T1 cases.
The four diagnostic columns end in dashes when the older headers lack
the corresponding counters.

```sh
clang++-18 -O2 -std=c++20 -Iinclude benchmarks/shorafs-v9-perf.cpp \
  build/linux/x86_64/release/libtau_shora.a -pthread -o shorafs-v9-perf
taskset -c 20 ./shorafs-v9-perf
```

The `shoraFS v9` regression case checks repeated placement, protected
neighboring data, invalidation after publication and loss of both cache
tiers across four layouts. It injects member errors and cuts around
sync, or around the FUA write in a per-request durability build. The
`shoraFS extent tree` case exercises all 16 page positions within a
checksum interval and a failed T1 drain before a direct append.
