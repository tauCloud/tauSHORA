# S6 · Serial work in a direct append

The [probe](../benchmarks/shorafs-direct-write.cpp) writes one aligned
1 MiB buffer per shoraFS call. Each of the 96 calls goes through the
native indexed write path immediately. The optional append window is
off. Each layout sends four member writes per call. There is no change
to the v9 index cache, ticket ordering, durability or I/O concurrency.

## Why encode into member buffers

For four-disk RAID10, a 1 MiB request with 64 KiB units seals eight
stripes. The previous encoder allocated 32 temporary shard buffers
covering 2 MiB, filled them, computed each CRC and copied all of them
into the preallocated member buffers. The new encoder copies the data
directly and computes one checksum per pair of identical input shards.
RAID5 writes P and RAID6 writes both P and Q directly into the member
buffers using the existing parity routine. Each ticket owns its buffers
before submission. No caller span escapes the encoder.

A four-member RAID5 stripe spans 192 KiB of input. Two of every three
1 MiB requests start with a partial stripe. Only that first stripe needs
joining. Over 96 MiB of sequential input, the temporary joined buffers
shrink from 70 MiB to 12 MiB. A partial suffix is still copied into
owned storage before return.

The v9 recovery suite compares member bytes against the layout encoder
with direct and staged writes, including rotating parity and ten-member
layouts. It reuses the caller's input buffer immediately, scrubs the
array, drops volatile caches and checks the logical stream. Publication
fault injection includes a pending tail followed by multiple stripes
and another suffix.

## Paired simulation

The [96 trials](../benchmarks/results/s6-direct-write.csv) use the
253e362 library and the same library with the member encoding change.
Six pairs alternate baseline and patched order. All use four sparse
simulated v9 members, 40 logical zones, Format 3 with 131072 metadata
pages, 16384 index cache pages per index, a 16 MiB file cache and an
enabled pipeline. Both variants verify all data after a final sync and
a simulated loss of all volatile writes.

Timing uses `CLOCK_THREAD_CPUTIME_ID` around each write and separately
around the final sync. The CPU total includes the writing thread's
sparse member work, timestamp overhead and the two marker stores per
request. The wall clock uses `steady_clock` through sync. Both variants
have the same member counters and no internal phase timers. An earlier
instrumented diagnostic run is excluded from this comparison.

Values show medians before and after the change. Percentage columns use the median of six paired
relative differences. The machine was shared with regression tests.
Case order is fixed inside each process. Compare within each row since
allocator warmup and simulated image allocation also affect timings.

| Layout | Split cache | CPU µs/MiB | CPU change | Call P50 CPU µs | Wall MiB/s | Rate change |
|---|---:|---:|---:|---:|---:|---:|
| RAID0 | Off | 706.2 → 704.8 | +0.8% | 699.3 → 695.3 | 1020.0 → 1026.0 | -0.1% |
| RAID0 | 64 MiB | 339.0 → 328.3 | -2.8% | 325.5 → 311.3 | 1792.5 → 1879.2 | +3.2% |
| RAID10 | Off | 846.6 → 685.3 | -19.3% | 612.7 → 470.6 | 713.3 → 799.5 | +15.2% |
| RAID10 | 64 MiB | 633.2 → 439.4 | -30.9% | 622.6 → 417.5 | 891.6 → 1037.9 | +16.0% |
| RAID5 | Off | 737.6 → 626.2 | -17.3% | 513.1 → 421.7 | 1194.1 → 1391.2 | +17.6% |
| RAID5 | 64 MiB | 724.9 → 634.6 | -12.9% | 518.5 → 441.1 | 1225.5 → 1374.8 | +12.0% |
| RAID6 | Off | 619.7 → 562.1 | -9.3% | 586.4 → 541.4 | 983.5 → 1044.1 | +7.9% |
| RAID6 | 64 MiB | 633.1 → 569.2 | -10.6% | 603.8 → 550.0 | 968.7 → 1027.4 | +5.5% |

With only six pairs, small differences can reflect host noise. The
data support no statistical significance or sustained-load claim.
RAID0 already gathered full stripes directly and serves as a control.
These simulations omit FUSE, physical media and volatile cache latency.
The results measure host work and cannot establish HC620 throughput.
With 96 samples per case, the nearest-rank P99 in the CSV is the maximum.

## Reproduction

For a single run on this revision, configure a release build with
`--benchmarks=y`, build `shora_fs_direct_write` and run the executable
directly. The eight rows cover the four layouts with both cache settings.

Use the same probe against each library built with Clang 18 at `-O2`.
Name the two binaries `baseline` and `patched`. Run each six times in
alternating order, starting with baseline on odd rounds. Aggregate
the eight rows from each invocation, prepending the binary name in
`variant` and round number in `run`. Adapt the affinity mask to the
available CPUs.

```sh
clang++-18 -O2 -std=c++20 -pthread -Iinclude -Itests \
  benchmarks/shorafs-direct-write.cpp build/linux/x86_64/release/libtau_shora.a \
  -o baseline
taskset -c 16,17 ./baseline > baseline-1.csv
```
