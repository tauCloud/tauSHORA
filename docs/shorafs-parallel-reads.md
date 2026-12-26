# Overlapping random reads on shoraFS

Use `--workers 4 --parallel-reads --request-stats` on a writable Format 3
mount. The default keeps one admission per read. The option requires
two to 32 workers, the native stripe cache and no sequential read-ahead.
It is independent of the optional FIFO queue and clean Optane tier.

Add `--retain-read-hints` to try reusing verified point reads for nearby
pages. The flag requires `--parallel-reads` and defaults off. When the
proof interval occupies a whole shard, consuming a speculative entry
moves it to the eviction end of the same bounded cache on every demand.
The next page can reuse it while it survives. Small proofs, ordinary
demand fills and sequential read-ahead keep their previous policies.
The cache still checks its key and checksum, and the filesystem still
validates the current file proof. The unmount report includes
`retain_read_hints: 1` only when enabled. See the [fixed traces](s6-seeded-read.md)
for the difference between adjacent and independent addresses.

## What can overlap

For an aligned 4 KiB read, the daemon checks the current inode, extent
and checksum interval under the filesystem guard. It skips holes,
partial final pages, dirty staging entries, a pending append on the
same inode, potential file-cache hits and intervals crossing a shard
boundary. Native recovery, missing members and insufficient cache
budget also limit eligibility. A miss on the ordinary native read path
can still reconstruct data.

For eligible reads the daemon drops the guard, attempts to fill one
native cache entry and acquires the guard again. Different shards can
overlap on independent members. The holder of a fill slot rechecks volume
mapping, membership epoch, zone generation, physical band and stripe
bounds before I/O. It pins the band for the transfer and checks the
shard CRC. There are 32 shared slots. A worker seeing the same key waits
on the slot sequence without a filesystem lock, array operation or band
pin. The owner wakes waiters even on an error. A full table or exhausted
byte budget can skip the fill.

No inode reference, open handle or cache entry is carried across the
unlocked interval. The fill returns no file data. After reacquiring the
guard, the callback resolves the file again and uses the ordinary read
path, including current overlays, checksum proofs, access timestamps and
error handling. A changed mapping, failed fill or eviction can cost an
additional read. A hint that found a cached shard can also waste a
second admission. Small hot workloads can slow down.

## Checking the result

On clean unmount, `parallel_reads` records that the option was enabled.
[`request_read_hints`](shorafs-request-stats.md) counts attempts. For the
slowest callback, add its two admissions' combined wait and hold times
to the unlocked hint time. fio also includes delays outside the daemon.
Keep the worker count, request size, queue policy and cache state fixed
for paired runs.

The [unit cases](../tests/fs/read_hint_test.cpp) cover overlays, damaged
shards, a rejected file proof, maintenance and GC races, and coalesced
readers during success, errors and shutdown. The [file-backed
mount](../tests/integration/shorafs.py) and [Linux zoned
mount](../tests/integration/linux-zoned.py) exercise the FUSE callbacks.
The [HC620 matrix](s6-hardware.md) pins an earlier daemon and does not
measure this option.

The [simulated comparison](shorafs-parallel-reads.zh-CN.md) uses a fixed
2 ms member delay. With T1 and depth 32, cold read P99 fell from 73.11 to
18.56 ms. For packed reads, joining reduced physical requests from 58 to
16 and cost about 5% throughput. Independent seeks, member queues and
firmware latencies can change both results on hardware.
