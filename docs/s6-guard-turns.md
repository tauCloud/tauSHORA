# S6 · Waiting across worker handoffs

[Ten original traces and recovery logs](../benchmarks/results/s6-guard-turns.zip) ·
[Run summaries](../benchmarks/results/s6-guard-turns.csv) ·
[Timing counts](../benchmarks/results/s6-guard-turns-timing.csv) ·
[Worker and joined-request tables](../benchmarks/results/s6-guard-turns-detail.zip) ·
[Experiment patches and replay scripts](../benchmarks/results/s6-guard-turns-replay.zip)

## Decision

Keep the broad yield experimental. A writer waiting for an offered
maintenance turn can lose the mutex to a later writer, which can offer
another turn. The experiment let the worker yield once for up to 2 ms
before **any** following turn if a signalled caller had yet to return.
That reduced repeated holds. With the adaptive queue, throughput fell
9.4% and the longest sync rose. Neither 19 GiB pair encountered a
one-second request, a one-second sync or a blocking collection.

| 19 GiB, control → yield | MiB/s | Peak batch P99 ms | Max wait ms | Max sync ms |
|---|---:|---:|---:|---:|
| Plain with probe | 8.56 → 8.75 | 122.79 → 106.13 | 907.25 → 437.93 | 534.37 → 721.66 |
| Adaptive without probe | 11.07 → 10.02 | 94.40 → 82.56 | 603.07 → 494.17 | 346.55 → 519.68 |

In the plain control, batch 88, write 2288 spent 21 ns acquiring the
mutex initially. The handoff wait then covered worker holds of 562.204,
331.973 and 11.753 ms. The first included a 392.078 ms checkpoint, the
second a 314.374 ms final audit. Across the run, 1,386 of 17,146 joins
covered multiple worker turns. With the yield, 15 of 19,235 did.
The shortest measured gap before a second hold was 2.268 ms with the
yield. A descheduled waiter may still lose a turn after that deadline.
The slowest adaptive sync with the yield waited just 679 ns before
holding the mutex. Its drain lasted 507.416 ms.

## 中文摘要

本次保留实验补丁，暂不推荐默认启用。原先等待后台回写的线程可能在唤醒后
连续错过多轮锁。让后台在下一轮前最多等 2 ms 后，普通锁下跨多轮等待从
1,386 次降至 15 次。自适应队列的吞吐却下降了 9.4%，两组的最慢同步都变长。
小卷普通锁与严格 FIFO 的阻塞回收同步批次都从 1 增至 2。每种配置仅做一对模拟，
不能据此判断长期表现、真机速度或秒级停顿是否已解决。

## Scope and replay

All runs used GCC 13.3 at -O2 on shared CPUs 22 and 23, four writers,
uniform 4 KiB overwrites, no edit cache, simulated four-member v9 RAID10
and Format 3 at 95% occupancy. Both stages were 512 MiB. Each batch
had 4,096 updates and one sync. Each run verified every byte after
losing both caches. Compare each control only with its matching yield.

| Control / yield trace names | Live data | Batches | Lock | Probe |
|---|---:|---:|---|---|
| minimal / small | 2.375 GiB | 8 | Plain | Yes |
| observed / guarded | 19 GiB | 96 | Plain | Yes |
| plain0 / plain1 | 2.375 GiB | 8 | Plain | No |
| fair0 / fair1 | 2.375 GiB | 8 | FIFO | No |
| adaptive0 / adaptive1 | 19 GiB | 96 | Adaptive | No |

The probe times actual mutex holds on the worker thread and records
completed worker indices at handoff entry and return. The compact tables
keep all worker turns, all joined requests and each batch's longest wait.
One worker interval may overlap several requests. Extra timing calls
can alter scheduling. Each pair ran once. Small uninstrumented plain
and FIFO runs both went from one to two sync batches with blocking GC.

From the project root, set `work` to a fresh empty scratch directory.
The raw ZIP retains the standard CSV and PASS log format. The last
command rebuilds and reruns the experiments from `a505c8d` plus the
archived fragment patch. Omit `FULL=1` for the small reproducer and tests.
The archive includes the broad yield patch only for reproduction.

```sh
set -eu
mkdir -p "$PWD/local"
work=$(mktemp -d "$PWD/local/guard-replay.XXXXXX")
(
    cd benchmarks/results
    python3 ../shorafs_maintenance.py --csv s6-guard-turns.zip | cmp - s6-guard-turns.csv
    unzip -q s6-guard-turns-detail.zip -d "$work/detail"
    unzip -q s6-guard-turns-replay.zip -d "$work/tools"
    (cd "$work/detail" && python3 ../tools/check.py) | tr -d '\r' | cmp - s6-guard-turns-timing.csv
)
git archive a505c8d > "$work/base.tar"
mkdir "$work/run"
cd "$work/run"
FULL=1 taskset -c 22,23 bash ../tools/play.sh ../base.tar
```
