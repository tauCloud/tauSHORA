# S6 · Close traffic and FUSE waits on four Linux zoned devices

The [packed write follow-up](s6-packed-linux.md) tests deferral on
random staged publications with matched before and after builds.

[中文](s6-zoned-results.zh-CN.md) · [Protocol](s6-zoned.md) ·
[Archive](../benchmarks/results/s6-zoned.jsonl.gz) ·
[Per interval](../benchmarks/results/s6-zoned.csv) ·
[Three-run summary](../benchmarks/results/s6-zoned-summary.csv) ·
[Commands](../benchmarks/results/s6-zoned-traffic.csv)

All 72 trials passed the full-file digest after deleting the external
cache files where present and opening the array in reverse order.
The [guest sequence](../benchmarks/hc620/s6zoned.py) used the member
instrumentation from `582b2ea`, Linux 7.0.0-44-generic, fio 3.36,
four TCG vCPUs and 3 GiB of memory. Each trial ran on fresh null_blk
members. These runs measure a 32 MiB sequence under emulation.
Mechanical seeks, Optane persistence and steady-state capacity need
separate tests.

## Which commands disappeared?

Each of the two stacks produced the same sequential counts below.
Each row sums four layouts and three rounds per stack, or 384 sequential
write callbacks. The last two columns instead count T1 closes per
1,000 random write callbacks, including the ramp. Divide the total
commands by total callbacks before rounding.

| Mode | Sequential data writes | CLOSE | REPORT | Flush | T1 QD1 | T1 QD32 |
|---|---:|---:|---:|---:|---:|---:|
| base | 1,536 | 1,464 | 3,120 | 48 | 62.5 | 58.2 |
| defer | 1,536 | 48 | 288 | 48 | 61.5 | 58.6 |
| group | 240 | 96 | 384 | 72 | 62.2 | 58.4 |

Deferring close alone removed 96.7% of sequential closes. It left the
number of writes unchanged. Grouping reduced data writes by 84.4% at
the same 607.5 MiB written to members. Group had more closes and flushes
than defer. For T1 random writes all three policies stayed within
one close per 1,000 callbacks of each other at each depth. This motivated
a separate test of close handling in the staged packing path.

## Where did requests take a second?

Counts include warm-up, maintenance, sync and final digest windows on
both stacks. The fio columns count jobs with at least one long completion
and show the largest reported completion. A job and a callback have
different boundaries. Their maxima need not correspond to the same I/O.

| Mode | Callbacks | ≥1 s | Max ms | fio jobs ≥1 s | fio max ms |
|---|---:|---:|---:|---:|---:|
| base | 247,087 | 2 | 1,132.67 | 7 | 1,231.41 |
| defer | 248,919 | 3 | 1,125.16 | 4 | 1,182.63 |
| group | 210,564 | 0 | 410.39 | 0 | 911.84 |

All five slow callbacks were sequential reads. The worst was RAID5
without T1 in round three. Of 1,133 ms, 1,096 ms went to the lock and
36 ms to work under it. The group option changes admission, reads and
writes together. It cannot identify a single cause of the improvement.

## The throughput trade-off

T1 base → group. Each number is the median of three fio results.
P99 is the median of the individual percentiles. The random write
measurements exclude the final fdatasync, which has its own column in
the results. Sequential write throughput rose on every layout and QD32
random write throughput fell on all four. Keep the bundle opt-in.

| Layout | Sequential write MiB/s | Sequential read P99 ms | Random write QD32 IOPS | Random write QD32 P99 ms |
|---|---:|---:|---:|---:|
| RAID0 | 43.9 → 55.5 | 943.7 → 759.2 | 2,109.8 → 1,264.9 | 160.4 → 235.9 |
| RAID10 | 37.9 → 44.0 | 876.6 → 767.6 | 1,918.7 → 1,147.8 | 168.8 → 204.5 |
| RAID5 | 33.6 → 40.2 | 910.2 → 809.5 | 1,731.7 → 1,245.7 | 215.0 → 254.8 |
| RAID6 | 21.2 → 32.7 | 1,002.4 → 826.3 | 1,418.1 → 1,037.7 | 283.1 → 75.0 |

## Replay

The audit checks the schedule, matching builds, device failures, every
window, cold order and digest. It regenerates 936 application rows and
31,104 member intervals. Intervals include background work. Concurrent
device times overlap. They cannot be added to obtain a callback latency.

```sh
a=benchmarks/results/s6-zoned.jsonl.gz
python3 benchmarks/hc620/s6zoned_report.py "$a" --devices > local/members.csv
python3 benchmarks/hc620/zoned_traffic.py "$a" | cmp - benchmarks/results/s6-zoned-traffic.csv
(cd benchmarks/hc620 && python3 -m unittest test_zoned_traffic)
```
