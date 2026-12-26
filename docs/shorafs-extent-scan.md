# S4 · Reusing verified leaf lookups in a Format 3 walk

A GC pass can visit thousands of extent records from the same metadata
pages. The [full visitor](../src/fs/tree.cpp) now keeps a short-lived
index of verified leaves for one read-only walk of a single inode.
The independent pre-reset check starts a fresh walk.

## Scope and lifetime

* Each walk runs under the existing volume lease. It checks the
  filesystem transaction before looking up each slot. Ordinary reads,
  edits and strict media scrub retain their normal paths.
* The first lookup of a leaf follows the authenticated route from the
  current root. A subsequent access can use a weak reference to that
  immutable page. An evicted page is released immediately. An [overlay leaf](evidence/s6-overlay-scan/README.md)
  can use a weak alias to a token owned by the index. The index mutex
  protects promotion and every use of the leaf. Changing the overlay
  or retiring it after a checkpoint invalidates these aliases before
  replacing or erasing entries. An expired alias restarts traversal
  from the root.
* The array and index still check readiness, key bounds, both halves
  of a paired record and the expected page identity. The filesystem
  verifies slot checksums, inode ownership, extent order and shape.
  No reference crosses an inode, a GC move or the final audit.
* Small walks use ordinary lookup for the first 128 slot loads. The
  directory only applies when both the addressable leaves and the live
  index including its overlay fit the configured page budget. It grows
  in groups of 256 entries. Directory allocation failure disables the
  shortcut for the rest of the walk.
* With 24-byte entries and at most 65,536 leaves, the directory and
  entries occupy about 1.51 MiB at most on this host. That excludes
  allocator overhead and any weak control blocks left by eviction.
  Shared ownership adds allocations to the decoded page cache, even
  for unrelated indexes. It does not increase the cache page limit.

[Regressions](../tests/fs/tree_test.cpp) cover warm and overlaid
walks, failed reads, physical slot reuse, cache eviction and degraded
cold recovery. The GC interruption suite rechecks the data against the
last acknowledged image independently of the scan.

## Same-state comparison

The first experiment selected ordinary traversal or the new walk
inside the same instrumented binary, alternating ABBA for 16 pairs
per size. Each pair traversed one fixed tree with resident index pages.
The rates below are median process CPU times. Savings use the median
of the paired percentage differences. Every pair favored the shortcut.

| File | Extents | Radix hits before / after | CPU ms before / after | Saving |
|---|---:|---:|---:|---:|
| [2 GiB](../benchmarks/results/s6-tree-scan-small-toggle.csv) | 61,794 | 247,176 / 69,675 | 20.42 / 14.70 | 29.2% |
| [19 GiB](../benchmarks/results/s6-tree-scan-large-toggle.csv) | 257,479 | 1,029,916 / 291,658 | 106.00 / 62.22 | 41.3% |

An [independent phase replay](../benchmarks/results/s6-tree-scan-phase.csv)
evaluated each of 32 collection plans twice on the same source before
sorting. It compared every proposed move and repeated the final live
sector audit independently. Both paths visited 1,669,243 nodes per
phase. Total discovery CPU fell from 359.29 to 303.23 ms. Audit CPU
fell from 349.56 to 296.31 ms. Median paired savings were 15.9% and
15.8%. After losing all scratch data, all 2,550,136,832 file bytes
matched. These controlled traces used a development build predating
the small-publication cost correction.

## Integrated measurement

The [release runs](../benchmarks/results/s6-tree-scan.csv) used
`8e24272` and the integrated walk implementation, Clang 18, one logical
CPU, four simulated members and the same benchmark source. Within each
size, runs 1 and 4 used the previous implementation. Runs 2 and 3 used
the new one. Each value below is the median process CPU time of the
walks in one independently populated process.

| File | Walks per run | Previous ms | With shortcut ms | Extents per tree |
|---|---:|---:|---:|---:|
| 2 GiB | 18 | 11.14, 10.36 | 5.64, 5.38 | 61,794 |
| 19 GiB | 8 | 129.30, 76.12 | 44.14, 45.81 | 257,483–257,488 |

The 19 GiB runs use a 20 GiB logical volume, 512 MiB staging,
131,072 metadata pages and 131,072 fixed-seed random 4 KiB overwrites
with a sync every 4,096 calls. Adaptive pacing can change the resulting
extent count slightly. The host also ran other workloads. All 104
walks verified the number of nodes visited with zero index device
reads. These measurements cover warm metadata traversal only. They
cannot establish a bound on write or sync latency.

Build with benchmarks enabled and run from the repository root.

```sh
xmake build shora_fs_tree_walk
build/linux/x86_64/release/shora_fs_tree_walk
build/linux/x86_64/release/shora_fs_tree_walk --large
```
