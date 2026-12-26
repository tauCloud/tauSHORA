# Reusing recently published 4 KiB overwrites

Keep `--tier-recent-writes` off unless small random updates are likely to be
read back soon. In the [32 GiB simulation](../benchmarks/results/shorafs-recent-writes.csv)
it served 96.62% of requests for recently written pages and just 0.16% of an
independent random read stream. Copying 64 MiB of writes into the clean
tier added almost 128 MiB of cache writes and displaced 2.01% of the
previously read control file's hot pages.

## Contract

The mount option requires writable Format 3, `--stage`, `--tier` and automatic
caching with at least one RAM page. It works independently of
[`--tier-random`](shorafs-tier-random.md). Library callers pass `true` as
the fourth argument of `configure_cache` and enable file staging.

* Only complete aligned 4 KiB staged overwrites qualify. A new dirty
  replacement supersedes the old admission decision. Adjacent single-page
  requests on the same inode suppress all but the first in an uninterrupted
  stream. Interleaved streams can defeat this simple filter. Large writes,
  size changes, unaligned writes and clean gaps in a combined request have
  no write admission. Growing small files see little benefit. A single
  caller write split upstream into several requests is classified at the
  filesystem request boundary.
* Publication uses the existing validated scratch overlay. After the HDD
  append and metadata transaction return, the filesystem maps incoming
  runs back to payload pages, skips any retained predecessor and checks each
  candidate against its dirty-page CRC32C. It adds a best-effort clean
  copy to the existing direct-mapped proof directory and record cache.
  Each 8 KiB record uses one header page and one payload page. No extra
  full-file scan, data prefetch, persistent index or second slot directory
  is needed.
* Only an automatic single-page demand read that missed RAM may use a
  published proof. The dirty overlay still wins. A clean lookup checks the
  current inode's extent tree for a complete mapping at the same volume
  LBA and zone generation. It validates zone bounds and the write pointer
  before the record probe. Within a mount, the append-only storage
  contract prevents reuse of an address in the same generation. Reset
  advances the zone generation. Overwrite, GC relocation, shrink and
  partial-tail regrowth miss whenever the whole original mapping is gone.
  An inode version increment on a different page can keep a valid proof.
* The record binds a fresh cache attachment, inode, logical page, volume
  LBA, generation and independently computed expected CRC. Header and
  payload validation run on every external hit. Missing, overwritten,
  torn or unavailable copies fall through to the ordinary verified HDD
  reader. A bad authoritative extent still fails. Explicit invalidation
  and clear rotate the attachment. A new cache or remount starts empty.
  File mutations, cache calls and maintenance use the same mount guard.
* A clean copy may exist before the next durability barrier. It has no
  recovery role, is never flushed for durability and cannot satisfy a
  failed dirty-stage read. Successful sync still requires the existing
  HDD barriers. A power-cut injection at the optional copy interrupts
  the operation. Clean device I/O errors disable that tier without
  changing an HDD commit result. No ioctl, on-disk or recovery format
  changes are needed.

## Controlled comparison

Both policies start from independent copies of one synchronized four-member
RAID10 v9 simulation with a 32 GiB fully allocated file and a separate
64 MiB control file. The test uses 64 KiB stripe units, 256 MiB physical
zones, 16 MiB RAM, 6 GiB clean media (786,431 records), 512 MiB file stage,
512 MiB RAID stage, 64 MiB split cache and random read admission on both
sides. The harness calls the filesystem directly, synchronously. No FUSE
worker, media latency model or background maintenance thread is active.

Run order is off, on, on, off. Each pass reads 8,192 nonadjacent pages
of the control file, then makes four batches of 4,096 uniformly random
4 KiB overwrites of the large file, synchronizing after each batch.
It next revisits the control pages, issues independent uniform probes
and reads each distinct updated page once in shuffled order. All reads
are checked against page contents and the last update serial. The uniform
probes can populate the cache before the final replay. Every pass ends
with a simulated cut dropping all volatile state, then checks every
updated page on an HDD-only read-only mount.

| Demand reads | Eligible | External hits off | External hits on | HDD data requests off / on |
|---|---:|---:|---:|---:|
| Control after updates | 8,192 | 8,192 | 8,027 | 0 / 168 |
| Independent uniform | 8,192 | 0 | 13 | 8,190 / 8,177 |
| Recent updates | 16,371 | 13 | 15,817 | 1,010 / 387 |

The counts repeated in both orders. The RAID cache can already satisfy
many reads of packed data, so each additional external hit need not save
a disk request. The recent replay reduced HDD data requests by 61.68%.
The independent workload touched very few updates because they occupy
just 16,371 of 8,388,608 pages.

During updates the extra 16,381 records wrote 134,193,152 bytes to the
clean tier. Replacements within a dirty batch coalesced. Both policies
wrote 133,955,584 bytes of HDD data and 29,745,152 bytes of HDD metadata.
The sums of the four sync calls were 1,291, 1,047, 1,111 and 1,083 ms in
trial order. These host times include simulator work and scheduling noise.
They cannot establish a sync latency benefit. Copies execute inline under
the mount guard, including during sync. A full batch can add up to 4,096
clean writes. Check device-level sync tails and Optane traffic separately
before enabling this policy on a busy system.

## Reproduction

The benchmark accepts no device paths. Use GCC 13.3 and libstdc++ to
match the captured shuffle order. A smoke run uses smaller files and
caches. The full run emits the CSV header and 32 rows. Compare counters
between trials and exclude the two host timing columns from equality
checks.

```sh
xmake f -m release --benchmarks=y
xmake build shora_fs_recent_writes
xmake run shora_fs_recent_writes --smoke
xmake run shora_fs_recent_writes
```

The `shoraFS recent writes` test covers packed and ordinary publication,
adjacent and wide bypass, replacement, EOF truncation and regrowth,
same-address reuse after reset, GC movement, guarded concurrency,
cross-inode record swaps, damaged data, write and read failures, loss of
dirty scratch, remount, and cuts before, during and after a clean copy.
