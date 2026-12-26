# S6 fixed-address point reads

[中文方法与结果](s6-seeded-read.zh-CN.md) · [Control](../benchmarks/results/shorafs-seeded-read.csv) ·
[Hint accounting](../benchmarks/results/s6-hint-read.csv) · [Source](../benchmarks/shorafs-seeded-read.cpp)

The control replays 8,192 seeded 4 KiB overwrites of a fully mapped 2 GiB file, syncing
every 1,024 writes. It compares the addresses and contents of 128 packed writes across
runs, then verifies the file on a separate cold copy after dropping external caches and
volatile writes. Demand reads use the original mount. Four in-memory members implement
native v9 RAID10 with 64 KiB units and 256 MiB zones. Format 3 has 512 MiB each for file
and stripe staging, 16 MiB of file RAM in the hint trials, a 64 MiB split cache, a 64 MiB
stripe cache and an optional 384 MiB external clean tier. The [control](s6-seeded-read.zh-CN.md)
also includes no stripe cache, second-touch admission and a 32 MiB RAM case.

## Which requests actually avoid member reads?

With `--hints`, one caller runs a production point hint immediately before each demand,
checking the returned bytes and accounting for both phases. `written` replays the write
addresses and `independent` uses a different seed with 118 overlapping calls. `pairs`
takes 4,096 independent pages and follows each with its neighbour (page XOR 1).
Each of four `mixed` segments reads 512 packed pages at stride 16, then 1,536 independent
pages. `stripe` has no clean tier, `first` uses random first-touch admission, `recent_only`
uses recent writes and `recent` enables both. A second-touch filter collision can vary
by mount, so check `probe_misses` for that case.

| First pass of 8,192 demands | RAID hits | Warmed by same hint | Member reads | Demands with no member reads |
|---|---:|---:|---:|---:|
| stripe written | 8,193 | 511 | 512 | 7,680 |
| stripe independent | 8,192 | 8,039 | 8,039 | 153 |
| recent independent | 8,088 | 7,939 | 7,939 | 253 |

Multiple shards may contribute hits to a single demand. Only 153 independent stripe
demands avoided all member I/O despite 8,192 hits. Adding both clean-tier options
gave 104 tier hits and saved 100 member reads. In 393,216 requests across three passes,
no demand repeated a member read after a successful hint and no tier hit incurred
member I/O. This serial probe measures calls only. The hardware and concurrent FUSE
trials have different timing and eviction behaviour.

```sh
xmake f -m release --benchmarks=y
xmake build shora_fs_seeded_read
build/linux/x86_64/release/shora_fs_seeded_read > build/seeded-read.csv
build/linux/x86_64/release/shora_fs_seeded_read --hints > build/hints.csv
SHORA_SEEDED_CSV=build/seeded-read.csv SHORA_HINT_CSV=build/hints.csv python3 benchmarks/test_shorafs_seeded_read.py
```

## Reusing a full proof interval

[Paired run](../benchmarks/results/s6-hint-retained.csv) · [Mount option](shorafs-parallel-reads.md)

A 4 KiB demand can consume a full 64 KiB checksum interval. By default the
speculative entry is discarded at its end. `--retain-read-hints` keeps a
verified point hint at the eviction end, so another page can use it until
a newer fill displaces it. Promoting every one-off hint would also evict
useful hot entries. The flag is opt-in, requires `--parallel-reads` on the
mount, and is absent from both the baseline and the T1 comparison profile.

| First pass, both clean-tier options | Default member reads | Retained | Change |
|---|---:|---:|---:|
| written | 451 | 451 | 0.00% |
| independent | 7,939 | 7,887 | −0.65% |
| pairs | 7,220 | 4,003 | −44.56% |
| mixed | 6,150 | 6,109 | −0.67% |

In these two captures, 20 of 48 passes issued fewer member reads, and
28 issued the same number. RAM hits, clean-tier eligibility, hits, fills
and filesystem payload bytes agreed in every pair. The greatest savings
required adjacent addresses. Queueing and device latency still need a
separate measurement. The mounted Linux test checks ordinary and FIFO
admission, racing overwrites and cold reassembly with and without reuse.

```sh
build/linux/x86_64/release/shora_fs_seeded_read --hints --retain-read-hints > build/retained.csv
SHORA_HINT_CSV=build/hints.csv SHORA_RETAINED_CSV=build/retained.csv python3 benchmarks/test_shorafs_seeded_read.py
```

In a [repeat on another mount](../benchmarks/results/s6-hint-collision.csv),
`recent_only` had one extra probe miss in each of the second and third
paired passes. Tier hits fell from 124 to 123 and member reads rose from
2,990 to 2,991 and 2,988 to 2,989. The other 46 rows matched exactly.
A collision changes placement even when the input addresses are fixed.
