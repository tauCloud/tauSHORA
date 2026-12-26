# S6 · Cold recovery and random overwrites

Start with `--index-cache-pages 8192` for the simulated 32 GiB file.
Use 16384 if the file will fragment further and there is room for
about 117 MiB of decoded pages. The default stays at 64 pages per
tree. A larger ceiling allocates memory on demand. It does not enlarge
the metadata arena or change the disk format.

## Policy

Before assembly, set `array_options::index_cache_id` to the exact
`fs/<volume>` ID and `array_options::index_cache_pages` to a value
from 1 to 65536, inclusive. The named tree and `native/checksums`
each get the configured limit. An empty ID adjusts only the latter.
Other indexes retain the default. The same policy applies when creating
an array or adding an index. Standalone paged indexes keep their 4096-page
ceiling. These limits cover clean decoded radix nodes. Account separately
for dirty overlays, file data, the stripe cache and any other open arrays.

Assembly walks the protected reachable pages in physical batches as
before. It retains verified nodes from the first pass. Raising the limit
later cannot recover previously evicted nodes. On a cache hit the code
checks the slot, generation, CRC, level and key prefix. Publishing CoW
changes retires stale references. Strict scrubs still read each replica.
Neither a successful sync nor an array restart depends on the cache.

## Simulated RAID10 and Format 3

The [filesystem probe](../benchmarks/shorafs-v9-index-cache.cpp) uses
four sparse members with HC620 geometry, 64 KiB units, 130 logical zones
and 393216 arena pages. It creates one 32 GiB zero file with 8 MiB writes,
syncs every 128 MiB and overwrites random aligned 4 KiB pages using
`mt19937_64` seed 2026. It syncs every 1024 updates and checkpoints at
1000, 10000, 21000 and 64000 updates. The simulator elides zero payload
storage while carrying out the normal allocation, checksum and commit work.

Each policy starts from its own copy of the same durable image. The probe
disables the stripe cache, assembles writable, mounts, reads 1024 random
pages, then writes 1024 random pages with a nonzero pattern, syncs and
checkpoints. These probes use seed 42. A separate cold read-only assembly
with the default cache checks every extent and the final overwrite after
each trial. The last validation is outside all timed phases.

[Phase counters](../benchmarks/results/s6-shorafs-v9-index-cache.csv) count
4 KiB metadata pages read, including any gaps inside batched transfers.
They cannot predict physical seeks, device IOPS or FUSE latency. The
table excludes the mandatory assembly walk. Each pair gives file-index
and native-checksum pages, in that order. “Late” uses the existing
post-assembly setter on just the file index.

| Prior overwrites | Policy | Mount | Random reads | Overwrites + sync |
|---:|---|---:|---:|---:|
| 21000 | Default 64 | 28883 / 0 | 11346 / 1615 | 9455 / 1594 |
| 21000 | Late 4096 | 3157 / 0 | 0 / 1615 | 0 / 1594 |
| 21000 | Early 4096 | 0 / 0 | 0 / 96 | 0 / 19 |
| 21000 | Early 8192, 16384, 65536 | 0 / 0 | 0 / 0 | 0 / 0 |
| 64000 | Default 64 | 113942 / 0 | 15166 / 1623 | 15718 / 1587 |
| 64000 | Late 4096 | 21059 / 0 | 1943 / 1623 | 2765 / 1587 |
| 64000 | Early 4096 | 19080 / 0 | 1943 / 98 | 2765 / 29 |
| 64000 | Early 8192, 16384, 65536 | 0 / 0 | 0 / 0 | 0 / 0 |

After 21000 overwrites, 3221 file-index pages fit in 4096 slots.
The 4176-page checksum tree needs a higher limit. At 8192 per tree
the assembly heap increase was about 27.9 MiB, compared with 2.0 MiB
at 64. At 65536 it was still about 27.9 MiB.

At 64000 overwrites the file index grew to 6673 pages. The checksum
tree occupied 4197 pages. With 8192 per tree the heap increase on
assembly was 40.3 MiB. All policies paid for the same initial reads
of 8393 file-index and 4200 checksum pages including gaps. Only the
subsequent metadata passes benefited from reuse. All file payloads
still went through the normal integrity checks.

## Memory and lookup cost

A [separate saturation probe](../benchmarks/native-index-cache.cpp)
builds a synthetic native mirror index with 65536 leaves and 66577
reachable nodes. One key per leaf fills the LRU independently of file
contents. Each row below uses a fresh read-only assembly. Heap delta
includes fixed assembly overhead. The two-tree column estimates two
equally full trees. Values vary with the C++ implementation and allocator.

| Page limit | One saturated tree, MiB | Two trees, MiB | Fixed 16 hot leaves, ns/lookup |
|---:|---:|---:|---:|
| 64 | 0.248 | 0.50 | 369 |
| 4096 | 14.644 | 29.29 | 491 |
| 8192 | 29.270 | 58.54 | 524 |
| 16384 | 58.520 | 117.04 | 461 |
| 65536 | 234.020 | 468.04 | 474 |

[Raw lookup results](../benchmarks/results/s6-native-index-cache.csv)
are one run on a shared host. All 262144 measured lookups in each row
hit verified pages. Lookup uses an ordered map in O(log N) time and LRU
promotion uses a constant-time list splice. A larger active working set
still costs CPU time. Expanding from 2048 to 32768 hot leaves raised
average lookup time from 0.88 to 4.41 microseconds.

## Reproduction

Both probes use glibc `mallinfo2` to sample in-use heap bytes plus
direct mappings. The reported deltas are approximate and exclude host
page cache. Run from a Linux release build on a machine with sufficient
RAM for the sparse images.

```sh
export MALLOC_MMAP_THRESHOLD_=33554432 MALLOC_TRIM_THRESHOLD_=1073741824
for name in native-index-cache shorafs-v9-index-cache
do
    clang++-18 -O2 -std=c++20 -Iinclude "benchmarks/$name.cpp" \
        build/linux/x86_64/release/libtau_shora.a -pthread -o "$name"
    "./$name" > "$name.csv"
done
```
