# Native RAID10 random-read accounting

The lab accepts `--index-cache-pages N` **before** `--native` or `--xfs`.
It sets the decoded checksum-page cache ceiling before assembly. The
default is 64. The valid range is 1 through 65,536. A paired XFS export
shares the array's checksum tree. Its separate translated block map
retains its own budget. Keep this setting fixed across all comparable
runs and record it alongside the hardware results. For this 32 GiB
trace, 8192 pages already hold the complete 4163-page checksum tree.
Larger written regions may need more. See also
[shoraFS cache budgets](shorafs-v9-index-cache.md).

A single 4 KiB native read goes from the tag handler through
`volume_view::submit`, `read_volume` and `read_segment`. The parallel
random branch of `native_backend::batch` prepares at most eight callbacks
on the queue owner. Each `prepare_stripe_read` looks up the protected
checksum **before** worker dispatch. Both paths verify a complete
64 KiB shard on a miss. A 4 KiB probe can thus require an extra seek to
one or more 4 KiB checksum pages in the conventional region, even when
the verified data shard is cached. Increasing the index budget leaves
the data cache, CRC, recovery and degraded-read paths unchanged.

## Reproduction

Build with the existing benchmark option enabled and run the
`shora_native_random` target. The benchmark uses sparse simulated
members only. For the independent lab parser test, build the lab option
with liburing, then run
`python3 scripts/check_lab_native_index.py /path/to/shora_ublk_lab`.
The test uses an invalid device ID so it stops before opening ublk.

[Raw counts](../benchmarks/results/s6-native-random.csv) use four
HC620-sized sparse members, native v9 RAID10, 64 KiB units, 32 GiB of
written logical zeroes, 4 KiB records, 1 GiB stripe cache and 8 MiB
read-ahead limit. After independent assembly per policy and cache budget, draw
7500 single reads and then 20552 reads in groups of eight from one
continuous MT19937 stream seeded with 47011. These counts approximate
one full run including warm-up. Assembly primes the metadata LRU.
The data LRU starts empty and carries over between the two traces.

| Cache pages | Single CMR reads | Batched CMR reads | Single data reads | Batched data reads |
| ---: | ---: | ---: | ---: | ---: |
| 64 | 11874 | 32481 | 7440 | 19960 |
| 4096 | 185 | 318 | 7440 | 19960 |
| 8192 | 0 | 0 | 7440 | 19960 |
| 65536 | 0 | 0 | 7440 | 19960 |

Each CMR read transferred 4 KiB. Each data read transferred 64 KiB.
The original setting required 2.58 and 2.55 member reads per request.
Both traces triggered zero data read-ahead. At 8192 pages, random
reads needed no further CMR reads during either measured phase.

The batched trace prepares all eight requests first and runs data
callbacks in fixed order for deterministic LRU counts. The benchmark
asserts that every metadata read occurs before data dispatch. This
models the lab's batch width under queue pressure. It excludes the
kernel, host block queues, fio's zoned offset selection, real worker
timing and HDD seek latency. It cannot predict hardware IOPS or P99.

For each batch, `sum_peak` accumulates the maximum number of physical
data reads assigned to any one disk. `sum_floor` accumulates the best
possible such peak after cache hits are known, assuming freely selectable
healthy mirrors and equal request costs. `imbalanced_batches` counts the
batches above that bound. With parity tie-breaking, the four member totals look evenly
distributed, yet 1446 of 2569 batches exceeded the bound (8825 versus 7032 accumulated).
These are command counts. Different seek distances and ordering affect
real completion times.

## In-batch mirror placement

The queue owner gives each random batch a fresh `stripe_read_batch`.
For eligible RAID10 reads, healthy members and live in-flight load take
priority, followed by continuity with the previous head position. When
neither member continues a sequential run, the member with fewer planned
reads in this batch wins a tie before stripe parity. A verified shard
already in cache adds no planned work. The preparation probe takes a
cache lookup lock and may become inaccurate before the worker runs.
No result from it is used to satisfy a read.

The worker retains the original lookup by logical zone, band, generation,
shard, stripe and CRC, as well as full-shard verification and recovery.
The local hint never survives the preparation loop. The volume lease
and exclusion of mutations until every callback completes are still
required. Single-tag reads and coalesced sequential reads pass no hint.

The benchmark compares ordinary parity tie-breaking (`parity`) with the
owner's pending-load hint (`batch`) on the same random stream. In all
four budgets the batched policy assigned 5030, 4981, 4996 and 4953 reads
to the four members. Every measured batch reached its count-only lower
bound, reducing the sum of per-batch peaks from 8825 to 7032 (20.3%).
The metadata, data, read-ahead and single-tag counts did not change.
This trace does not prove optimality for arbitrary workloads. Future cache
evictions, overlapping requests, degradation and sequential preferences
can produce different assignments.
