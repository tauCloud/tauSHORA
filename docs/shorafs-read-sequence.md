# S6 · RAID10 read-ahead when adjacent requests arrive out of order

[中文与硬盘基线](shorafs-read-sequence.zh-CN.md) ·
[74 paired trace rows](../benchmarks/results/s6-read-sequence.csv) ·
[Probe](../benchmarks/shorafs-read-sequence.cpp) ·
[RAID6 experiment](s6-raid6-read-order.md)

A sequential QD16 job can reach the storage layer in a different order.
For example, the ordered pairs 1, 0, 3, 2, 5, 4 never look like a long
forward stream if the reader only checks the end of the last request.
Independent short windows can read the same shards twice.

The paired results below describe the contiguous-run detector. See
[queued scans](shorafs-stage-io.md#queued-scans) for the subsequent
large-request policy.

For whole sealed stripes of a RAID10 stream, this detector remembers
the start of a contiguous run and the last actual demand end. Filling
a gap can join a recent right-hand fragment. A prepend alone cannot
train a forward stream. An unresolved nearby fragment defers refill.
The joined range stays within the checksum snapshot window and the
sealed bound. An I/O retry uses the actual demand end to rewind.
The change adds two 64-bit fields per stream. It preserves the in-flight
budget, checksum validation and reconstruction rules. The separate
[nearby copy policy](native-read-choice.md) was disabled.

## Member service

The probe reads and checks a 256 MiB file on four simulated members,
one queue thread per member. Each trace starts from a cold mount.
The table gives arithmetic means over ten seeds for each shuffled
case, with the previous and new policy in each cell. All requests are
1 MiB. A gap is a discontinuity between adjacent commands on the same
device. The byte ratio includes speculative reads.

| Request order | Commands | Gaps | Requests using all four members | Member bytes / demand bytes |
|---|---:|---:|---:|---:|
| Ordered | 142 / 142 | 28 / 28 | 31 / 31 | 1.000 / 1.000 |
| Shuffled within four | 502 / 195.4 | 394.8 / 50.6 | 1.8 / 31.6 | 1.086 / 1.000 |
| Shuffled within sixteen | 510.6 / 520.8 | 475.2 / 480.2 | 0.9 / 1.2 | 1.064 / 1.0004 |
| Reverse | 512 / 512 | 508 / 508 | 0 / 0 | 1.000 / 1.000 |

Ordered and reverse traces used a single fixed order each. A wider
shuffle reduced byte traffic with a 2% increase in commands. The
[hardware traces](s6-hardware.md) only give aggregate counts for each
job. They do not establish individual request order or explain the
multi-second latencies. The probe excludes FUSE and drive timing.

The [queued scan policy](shorafs-stage-io.md#queued-scans) on the
same 1 MiB traces averaged 138.2 commands within four and 206.6
within sixteen. Each trace read 256 MiB. Reverse and all ten random
permutations issued 512 commands each with no prefetches.

## Replay

Build `shora_fs_read_sequence` with benchmarks enabled. The
[original setup](shorafs-read-sequence.zh-CN.md) used GCC 13.
The integrated Clang 18 builds using libstdc++ reproduced all 37 rows
for each variant on the same host. The previous run used the same
probe and fixture instrumentation linked to the `7aa353d` library.
Other standard library implementations can generate a different
permutation from the same seed.

```sh
xmake -P . -j 4 shora_fs_read_sequence
"$bin/shora_fs_read_sequence"
```
