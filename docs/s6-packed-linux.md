# S6 · Packed writes on Linux zoned devices

[中文](s6-packed-linux.zh-CN.md) · [Close policy](shorafs-band-close.md) · [First measurements](s6-zoned-results.md)

[Before](../benchmarks/results/s6-packed-old.jsonl.gz) · [After](../benchmarks/results/s6-packed-new.jsonl.gz) ·
[Before traffic](../benchmarks/results/s6-packed-old-traffic.csv) · [After traffic](../benchmarks/results/s6-packed-new-traffic.csv) ·
[Before medians](../benchmarks/results/s6-packed-old-summary.csv) · [After medians](../benchmarks/results/s6-packed-new-summary.csv)

**Allowing packed publications to keep the active band open cut QD32
CLOSE traffic by 84% in the defer-only test.** Changes in device write
counts were much smaller. This addresses the [earlier random-write
result](s6-zoned-results.md#which-commands-disappeared), where only
sequential writes benefited.

## Member commands

The unit is commands per 1,000 observed FUSE write callbacks.
Divide sums across four layouts and three runs, including ramp traffic.
Each interval includes the final sync. Device activity can include
background work. The number of completed callbacks varies with load.

| Mode | QD | Callbacks before → after | CLOSE | REPORT | Data writes |
|---|---:|---:|---:|---:|---:|
| base | 1 | 41,157 → 38,218 | 64.05 → 63.53 | 129.84 → 129.15 | 64.34 → 63.95 |
| defer | 1 | 38,671 → 41,903 | 64.34 → 18.90 | 130.33 → 39.81 | 64.54 → 62.81 |
| group | 1 | 30,520 → 35,362 | 68.28 → 21.04 | 138.14 → 44.34 | 68.28 → 63.34 |
| base | 32 | 65,553 → 62,961 | 58.09 → 58.32 | 118.26 → 118.80 | 59.13 → 59.40 |
| defer | 32 | 63,441 → 64,747 | 57.57 → 9.08 | 117.53 → 20.57 | 58.76 → 59.99 |
| group | 32 | 42,843 → 45,024 | 57.79 → 9.77 | 118.20 → 21.68 | 59.10 → 58.46 |

All 16 combinations of layout, random write depth and enabled mode
reduced the normalized CLOSE and REPORT counts. Base keeps deferred
closes disabled. Sequential write CLOSE, REPORT and data write counts
were unchanged for each layout and mode. No data FUA was recorded
in these measured windows.

## Rates and tails

Each cell is the median of three individual QD32 random write runs.
The [defer](s6-zoned.md#trial-design) mode enables only deferred
close over base. Group also changes admission, reads, append sizes and
caching. Keep comparisons within a mode.

| Layout | Defer IOPS | Defer P99 ms | Group IOPS | Group P99 ms |
|---|---:|---:|---:|---:|
| RAID0 | 1,539.4 → 1,618.4 | 246.4 → 229.6 | 1,098.8 → 1,088.1 | 225.4 → 283.1 |
| RAID10 | 1,549.1 → 1,977.5 | 238.0 → 158.3 | 999.5 → 1,263.5 | 168.8 → 252.7 |
| RAID5 | 1,672.2 → 1,786.7 | 204.5 → 185.6 | 1,219.0 → 1,270.9 | 219.2 → 235.9 |
| RAID6 | 1,431.8 → 1,779.8 | 341.8 → 212.9 | 1,071.8 → 1,077.2 | 278.9 → 278.9 |

The defer-only measurements improved on both metrics in all four
layouts. Group P99 increased on three layouts. The effect of reducing
CLOSE commands on physical drives remains unmeasured.

Across all phases the number of callbacks taking at least one second
went from 7 of 442,982 to 2 of 454,147. All nine were sequential reads.
There were 18 and 10 fio intervals respectively with a maximum of at
least a second. In the new group mode no callback reached a second,
yet fio saw 1,556.44 ms during RAID0 preconditioning and 1,019.22 ms
during a RAID6 sequential read. The two clocks measure different
intervals. Callback time alone cannot explain the fio tail.

## Reproduce the comparison

The [same guest procedure](s6-zoned.md) ran T1 only, with Clang
release builds from `0026ae81e` and `648f76201`. Pair the rounds
old/new, new/old, old/new. Each used the same guest scripts, kernel
7.0.0-44-generic and fio 3.36 on four QEMU TCG vCPUs. Every trial
started with new null_blk devices, a 32 MiB working set and isolated
temporary cache files. All 72 trials verified the full file after
removing those files and reversing the array member order.
Host scheduling and memory-backed members limit the timing comparison.

```sh
for version in old new; do
    f=benchmarks/results/s6-packed-$version
    python3 benchmarks/hc620/s6zoned_report.py "$f.jsonl.gz" --stack shorafs-t1 | cmp - "$f.csv"
    python3 benchmarks/hc620/s6zoned_report.py "$f.jsonl.gz" --stack shorafs-t1 --summary | cmp - "$f-summary.csv"
    python3 benchmarks/hc620/zoned_traffic.py "$f.jsonl.gz" --stack shorafs-t1 | cmp - "$f-traffic.csv"
done
(cd benchmarks/hc620 && python3 -m unittest test_zoned_traffic)
```
