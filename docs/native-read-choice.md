# Nearby RAID10 mirror reads

[中文及硬盘基线](native-read-choice.zh-CN.md) · [Probe](../benchmarks/native-read-choice.cpp) ·
[33 simulations](../benchmarks/results/s6-native-read-choice.csv)

Use `--nearby-mirror-reads` on a Format 3 RAID10 mount to try the copy
whose previous read ended closer to an isolated request. The policy
defaults to off. The daemon reports `nearby_mirror_reads=1` when
enabled. It works with a read-only mount and with
[parallel reads](shorafs-parallel-reads.md) on writable mounts. The
native API is `array_options::nearby_mirror_reads`.

## Selection

For a single sealed shard without an additional read-ahead span or
a single-shard hint, first exclude missing members and replacement
targets. Prefer the less loaded copy. If both copies are idle, prefer
an exact continuation. After 32 successive short reads on one member
try the other one at a discontinuity. Otherwise, if both positions
are known, compare absolute distances from the next request to their
last issued ends. Equal distances and unknown positions retain the
existing tie-break. The full-stream split, batch preparation and
multi-shard paths are unchanged.

The member positions estimate where work was issued. Reordering,
failed I/O, replacement and concurrent reads can make those hints stale.
Counters are advisory and volatile. Checksums, degraded reconstruction,
cache keys and the on-disk layout are unchanged.

## What the simulation establishes

Each 32 GiB RAID10 trial sends 8,192 reads to four sparse simulated
members with 64 KiB units. The first request on each member has no
preceding gap. The table gives the median over three seeds of the mean,
P99 and largest absolute offset gaps in MiB, rounded to whole MiB. The
two figures in each cell give default and nearby selection respectively.

| Pattern | Mean | P99 | Largest |
|---|---:|---:|---:|
| Uniform 64 KiB | 5476 / 2670 | 14744 / 8605 | 16340 / 14174 |
| Uniform first page of a shard | 5477 / 2668 | 14744 / 8558 | 16340 / 14174 |
| Alternating first and last GiB | 9139 / 171 | 16294 / 462 | 16381 / 16034 |
| Moving 2 GiB hot set | 345 / 175 | 929 / 583 | 5897 / 5948 |

The two policies had identical read counts. The largest gap grew
slightly in the moving hot set. The probe also includes RAID5 and RAID6
placement controls, which have no second intact copy of a healthy data
shard. These address distances do not predict seek times or P99 latency.
Test the workload on the target drives before enabling the option.
The archived [HC620 results](s6-hardware.md) predate this switch.

With benchmarks enabled, rebuild `shora_native_read_choice`, run it
without arguments and compare stdout with the CSV. The
[regressions](../tests/array/read_test.cpp) cover both policies under
streaming, concurrent reads, corruption and member loss. The
[FUSE test](../tests/integration/shorafs.py) checks the mount option
and the clean unmount report.
