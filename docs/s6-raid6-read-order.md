# S6 · Joining reordered RAID6 read streams

[中文](s6-raid6-read-order.zh-CN.md) · [Probe](../benchmarks/shorafs-read-sequence.cpp) ·
[80 measurements](../benchmarks/results/s6-raid6-read-order.csv) ·
[RAID10 comparison](shorafs-read-sequence.md)

The first [HC620 RAID6 T1 trial](evidence/s6-hc620/jobs.csv) read a
32 GiB file at 390 MiB/s. The P99 was 80.22 ms and the maximum was
83.94 seconds. Total member bytes equaled the file size. The trial
did not record individual request addresses. This separate simulation
measures sensitivity to request order. It cannot explain the long wait.

## When joining helps

Use `shorafs mount` with `--join-raid6-reads` for this experiment.
The flag requires Format 3 on native v9 RAID6 with the stripe cache
enabled. Both read-only and writable mounts report `join_raid6_reads=1`
when selected. `--parallel-reads` controls the independent 4 KiB hint
path and does not select this policy.

The native library option `array_options::join_raid6_reads` defaults
to false. With the option enabled, v9 RAID6 can join recent fragments
of a stream when a later demand fills the gap between them. Each
fragment must consist of complete sealed stripes. The existing
[RAID10 tracker](shorafs-read-sequence.md) provides the table,
generation checks and limits. RAID6 continues to use its ordinary data
and parity placement. Prepending alone cannot train a forward stream.

The reader holds off on a refill when it sees an unresolved fragment
ahead. At the half-window boundary it can refill in aligned units. If a
newly closed gap would trigger a separate speculative read smaller than
the demand, it skips the refill. The next read still verifies its data.
The [native tests](../tests/array/read_test.cpp) include bad shards,
two missing drives, a tight in-flight budget and reverse-order reads.

| Request and order | Member calls, off → on | Member bytes per requested byte, off → on |
|---|---:|---:|
| 1 MiB in order | 108 → 74 | 1 → 1 |
| 1 MiB swapped neighbors | 256 → 86 | 1 → 1 |
| 1 MiB shuffled within four | 253.4 → 99.4 | 1.0867 → 1 |
| 1 MiB shuffled within sixteen | 255.2 → 249 | 1.0557 → 1 |
| 1 MiB shuffled across file | 256 → 256 | 1.0027 → 1.0006 |
| 1 MiB reverse | 256 → 256 | 1 → 1 |
| 128 KiB shuffled within four | 1,308 → 102 | 1.2383 → 1 |
| 4 KiB random with hints | 4,096 → 4,096 | 16 → 16 |

On the 1 MiB four-request shuffle the heaviest call per trial read an
average of 3 MiB on its busiest member, up from 1 MiB. One fully
shuffled trace (seed 47013) read an extra 256 KiB. For the in-order
trace 36 requests needed member I/O, up from 31. A larger refill can
keep the filesystem lock busy longer. Measure callback waits before
selecting this policy on hardware.

The 4 KiB case issued a hint before each request. The subsequent cache
hit still cost a 64 KiB member read to verify a cold shard. The
[Linux profile](s6-stripe-reads.md) also records these counters separately.

## Replay

One synchronous caller reads a marked 128 MiB Format 3 file from four
simulated drives with 64 KiB stripe units. Each run starts cold, verifies
the entire returned range of each request, and reconciles member
commands with the native counters. Data reads stay on two members for
this first band. The three 1 MiB shuffle cases use arithmetic means of
ten seeds (47011 through 47020). Other rows use seed 47011. This probe
does not model spindle latency, FUSE dispatch or true queue depth.

Use the same standard library for the random permutations. The archive
used Clang 18 and libstdc++. Omit `--raid6` for the RAID10 probe.

```sh
xmake f -m release --benchmarks=y
xmake build shora_fs_read_sequence
build/linux/x86_64/release/shora_fs_read_sequence --raid6 > build/read-order.csv
cmp build/read-order.csv benchmarks/results/s6-raid6-read-order.csv
python3 -m unittest discover -s benchmarks -p test_shorafs_read_order.py
```
