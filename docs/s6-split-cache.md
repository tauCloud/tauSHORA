# S6 · Checksum caching for Format 3 overwrites

[中文说明](s6-split-cache.zh-CN.md) · [95% pressure trace](s6-pressure.md)

Replacing a 4 KiB page can split an existing extent twice. The retained
parts need CRC32C values at page boundaries. On disk there is a cumulative
checksum every 64 KiB. When a split falls inside such an interval,
a single batch of 64 random overwrites can trigger synchronous reads of
64 different intervals under the mount lock. These reads use the native
volume and bypass the clean file cache.

## Operation and limits

Use `--split-cache-bytes 67108864` on a writable Format 3 mount or
`fs.configure_split_cache(64_MiB)` in the library. The default is off.
Zero releases the memory. The maximum is 1 GiB. Round the budget down
to complete cache lines, each covering 16 physical pages. Use the volume
page address, zone generation and validity bits. A collision evicts the
old entry. At 88 bytes per line in this build, 64 MiB can cover about
46.5 GiB of contiguous addresses. Sparse placement, gaps and reuse affect
coverage.

* On write derive each page's CRC from successive cumulative states.
  Install hints only after publishing the file index. Normal reads fill
  hints after verification. GC fills them after verification and
  publication of the new locations. Growth preserves volume addresses.
* Check generation, capacity and write pointer. For each interval, start
  with the prior checkpoint, advance the state by 4,096 bytes and XOR
  with each page CRC. Use intermediate states only if the combined result
  matches the stored endpoint. Fall back to a verified read on a missing
  page, collision, changed generation or mismatch. Reuse a fixed-size
  array of intermediate states for multiple splits in one interval.
  Aligned boundaries keep the existing checkpoints.
* Hints store no file bytes and have no role in persistence. A hit avoids
  rereading the old bytes, so damage since the last verification can
  remain undetected until a later read or audit. Retained pages keep
  their expected CRCs. Normal reads and volume checks still verify data.
  The design preserves the on-disk encoding and CRC32C detection limits.

In `tree_stats()`, `split_cache_hits` and `split_cache_misses` count
intervals that required splitting. `split_cache_rejects` counts failures
to reproduce an endpoint, a subset of misses. `split_cache_bytes` counts
the allocated lines. This memory is separate from file and RAID staging
and from CMR index caches.

## Simulated 32 GiB comparison

The [stage counters](../benchmarks/results/s6-split-cache.csv) report
traffic and timings by policy and phase. Blank fields were unavailable
in that build. The experiment used a snapshot based on `72724b1`,
Clang 18, C++20 and `-O2` with sparse v9 members in process. Four RAID10
members each have 160 zones of 256 MiB, 4 KiB sectors and 64 KiB stripe
units. There are 156 logical zones. File and RAID staging use separate
512 MiB sparse memory adapters. Enable the pipeline, disable clean
file caching and retain the default native stripe cache. The trace
excludes FUSE, fio and physical service time.

Write 32 GiB of zeros in 1 MiB calls. Overwrite 256 pages followed by
257 pages at `((i * 19) % (32768 * 16)) * 16 + k` with k=7 then k=5.
For the next two batches draw 4,096 page indices each from a continuous
`std::mt19937(47011)` stream modulo the file page count. Each 4 KiB write
uses its within-batch index modulo 250 plus one as the fill byte. Every
16 writes, run a proactive step when dirty bytes reach 8 MiB. Sync after
each batch. Discard volatile data and all temporary caches. Every run
passed the full read-only check and byte comparisons on 8,698 modified
pages.

| Policy | Data reads 1 | Data reads 2 | CMR reads 1 | CMR reads 2 |
|---|---:|---:|---:|---:|
| Default | 4,075 | 4,074 | 4,796 | 3,040 |
| File and native checksum indexes at 4,096 pages each | 4,075 | 4,074 | 0 | 0 |
| Same plus 64 MiB of split hints | 0 | 0 | 0 | 0 |

The two random batches at default settings read 267,059,200 and
266,993,664 bytes of member payload. With hints they recorded 4,081 and
4,077 interval hits with zero misses. Generating hints takes CPU.
Sequential fill time on a shared host changed from 32.22 s with only
index caching to 35.58 s with hints. One such pair can locate I/O
sources but cannot predict HDD throughput or latency.

## Interpreting partial-stripe counters

A separate trace used the same geometry and a 128 MiB file across all
four layouts, comparing file-only and dual staging. The first 256 pages
formed four 256 KiB publications. RAID0, RAID10 and RAID6 have payloads
of 256, 128 and 128 KiB respectively. All three bypassed RAID staging for
the sequential write and the first batch. Their `stripe_staged_bytes`
remained zero despite configured capacity. The next 257 pages left a
4,096-byte tail on each. RAID5 has 192 KiB stripes and staged 8,454,144
bytes during the sequential phase alone.

Enabling RAID staging left data traffic and CMR writes unchanged in
the five phases of all four layouts. It stores journal patches for
uncommitted tails. The immutable read view remains in RAM. Completing
a stripe can release the patch immediately. Keep configured capacity,
bypassed bytes and staged bytes separate. A nonzero staging counter
alone cannot demonstrate a performance benefit.

## Regression tests

`shora_tests 'shoraFS split cache'` covers all layouts, 512 B and 4 KiB
sectors, growth, budget boundaries, generation changes, collisions and
fallback. On RAID0 a byte in a retained page was flipped. After a
cached split of the adjacent page, both a normal read and a cache-free
restart audit detected it. Restoring the original byte passed recheck.

`shoraFS extent tree` covers relocation, retry after metadata exhaustion
and recovery with hints. Each ordinary or packed split had 20 persistence
events. Inject before and after writes, torn writes and lost writes under
three volatile-cache policies. Verify 480 recovered images per hint
setting. Split, tree and growth tests passed 5,546 checks in the standard
build and 3,755 with per-request durability.

## Longer trace and resource limits

The extended pressure probe wrote zeros so the simulator could avoid
allocating zero-filled physical pages. Write pointers, CoW, checksums,
flushes and sync after every 4,096 random requests remained active.
This probe measured resource usage only, without a remount check.

The default 9,984 metadata pages allow 239,616 record slots. The high
watermark reached 236,105 after batch 18 and batch 19 returned
`shoraFS metadata full`. Metadata I/O can still dominate even with
a perfect split hit rate.

| Batch | Requests so far | Data reads | CMR reads | CMR bytes written | Checkpoints |
|---:|---:|---:|---:|---:|---:|
| 7 | 28,672 | 0 | 0 | 7,004,160 | 0 |
| 8 | 32,768 | 0 | 84 | 75,587,584 | 1 |
| 12 | 49,152 | 0 | 5,703 | 117,702,656 | 2 |
| 18 | 73,728 | 0 | 29,496 | 158,121,984 | 4 |

The arena, resident verified index pages and deferred publication
budget have independent limits. Size the arena for expected fragmentation.
Measure index reads, checkpoint count and sync duration separately.

An experimental build raised the allowed `max_cache_pages` to 131,072
and configured a 65,536-page file cache for the index, 8,192 pages for
native checksums and a 131,072-page arena. The dirty-page limit was
unchanged. It completed 22 batches or 90,112 requests. Compare the first
18 batches only. These results combine two changes in capacity.

| Metric | Original | Larger arena and index caches |
|---|---:|---:|
| Split hits | 73,169 | 73,169 |
| Split misses | 0 | 0 |
| Data reads | 0 | 0 |
| CMR reads | 135,449 | 1,644 |
| CMR bytes read | 1,494,306,816 | 1,209,008,128 |
| CMR bytes written | 1,372,790,784 | 1,297,948,672 |
| Checkpoints | 24 | 18 |

Batch 18 in the enlarged configuration overwrote 16 MiB and still
wrote 133,980,160 CMR bytes and read 133,038,080. Further measurement
needs to distinguish checkpoint CoW publication, member readback and
the tail of sync latency.

### Retrying after the slot limit

With [writeback slot reservations](rfcs/0034-shorafs-t1.md#format-3-writeback-reservations)
the 32 GiB probe again reached ENOSPC in batch 19 at the default arena
size. The file stage held zero dirty bytes at rejection. Growing the
arena to 16,384 pages, rewriting nonzero data and syncing succeeded.
A cold read-only check with the volatile layers removed passed. This
addresses the retry path. It does not increase the default capacity.
