# S6 · Foreground tail latency at 95% with the maintenance thread

The final eight runs had **zero writes over one second** and two syncs
over one second. Both slow syncs were in the four-writer FIFO run. The
second occurred in a batch without any GC. Moving collection to the
worker reduced the most severe stalls and made some shorter waits more
frequent. The worst batch P99 still reached 65.40 ms.

[All 24 verified traces](../benchmarks/results/s6-worker/summary.csv)
use the [real maintenance thread](shorafs-maintenance.md) over four
simulated RAID10 members. Each file occupied 19 GiB of a 20 GiB logical
volume. The two independent staging areas held 512 MiB each. Each run
made 393,216 writes of 4 KiB in 96 batches with a sync after every
16 MiB. After dropping both staging areas and volatile caches it compared
all 20,401,094,656 live bytes against the acknowledged image.

These are host elapsed times with in-memory media. No disk latency was
injected. The process ran on three logical CPUs per trial. Different
trials used different CPU sets and overlapped compilation and other
traces. Each workload has one observation per build. Use the measurements
to locate work, without inferring a hardware throughput gain.

## Progression

Each row aggregates four runs of 393,216 writes. Uniform writes select
pages from the whole file. Hot writes target the first GiB. The builds
used ordinary single-writer admission, then ordinary, FIFO and adaptive
four-writer admission. The table counts requests and syncs lasting **at
least** one second. A sync includes guard acquisition and service.

| Build | Set | Blocking GC | Worker / writer / sync resets | Writes ≥ 1 s | Syncs ≥ 1 s |
|---|---|---:|---:|---:|---:|
| `eb4aa4a` control | Uniform | 175 | 0 / 53 / 122 | 129 | 126 |
| `20418f1` worker handoff | Uniform | 0 | 180 / 0 / 0 | 23 | 0 |
| `b9b5da4` checked decoder | Uniform | 0 | 180 / 0 / 0 | 0 | 2 |
| Control | Hot | 11 | 6 / 9 / 5 | 0 | 1 |
| Worker handoff | Hot | 0 | 18 / 2 / 0 | 0 | 0 |
| Checked decoder | Hot | 0 | 17 / 3 / 0 | 0 | 0 |

With the [worker handoff](shorafs-writeback-gc.md), all 23 remaining
slow writes spent at least one second acquiring the guard or waiting in
the admission queue. In the ordinary four-writer uniform run, a single
batch (`handoff/u4d.csv`, 84) spent 1,068 ms on the independent
pre-reset audit. It recorded one reset and four slow waits.

The [decoder change](shorafs-tree.md#reducing-work-per-visited-node)
preserves the final independent walk. In the corresponding four-writer
run, cumulative planning fell from 35.22 to 14.95 seconds and audit
from 21.09 to 9.23 seconds. Both runs moved 21.50 GiB in response to
1.50 GiB of uniform updates. The newer hot run moved 1.41 GiB.
Relocation remains expensive when almost all bytes of each victim
are live.

## Final build

The P99 column is the highest per-batch request P99. A pooled P99
cannot be reconstructed from these traces. All latency columns use ms.
The four-writer policies use the same sequenced update stream.

| Set | Writers and admission | MiB/s | Worst batch P99 | Max write | Max sync |
|---|---|---:|---:|---:|---:|
| Uniform | 1 ordinary | 13.59 | 29.83 | 469.66 | 378.84 |
| Uniform | 4 ordinary | 13.06 | 65.40 | 782.65 | 393.47 |
| Uniform | 4 FIFO | 10.61 | 64.70 | 868.97 | 1,094.97 |
| Uniform | 4 adaptive | 13.70 | 49.42 | 516.96 | 393.32 |
| Hot | 1 ordinary | 43.31 | 15.04 | 174.96 | 253.63 |
| Hot | 4 ordinary | 43.35 | 48.17 | 230.63 | 278.26 |
| Hot | 4 FIFO | 29.70 | 45.63 | 203.55 | 376.23 |
| Hot | 4 adaptive | 38.28 | 51.93 | 257.91 | 286.28 |

In the ordinary four-writer uniform case the control had a 20.39 ms
worst batch P99 and a 2,416.64 ms maximum. Handoff gives the worker
more opportunities to run between writes. A batch of 4,096 writes
reaches its nearest-rank P99 at the 41st slowest request. Dozens of
short waits can move that statistic substantially.

The two remaining slow syncs in
[`decoder/u4f.csv`](../benchmarks/results/s6-worker/decoder/u4f.csv)
were batches 74 and 75. Each drained 8,380,416 bytes without a sync-side
GC slice or blocking collection. Batch 75 recorded no GC work by any
actor, 1,077 ms of drain time and 732 ms of checkpoint time.
These batch-wide clocks can overlap. The newer
[sync measurements](shorafs-maintenance.md) isolate work during sync.

## Replay the report

Under `benchmarks/results/s6-worker`, use Bash to verify all logs and
rebuild the summary from the original rows.

```bash
python3 ../../shorafs_maintenance.py --csv --batches 96 \
  {control,handoff,decoder}/{u1d,u4d,u4f,u4a,h1d,h4d,h4f,h4a}.csv | cmp - summary.csv
```

The first letter selects uniform or hot, the number gives the writer
count and the last letter selects default, FIFO or adaptive. To repeat
the experiment use the named builds with the corresponding
`--writers`, `--hot`, `--fair` or `--adaptive` options. Omit
`--stage-tree-cache`. The clean tier and file read cache are disabled.

[32 further runs](s6-sync-pairs.md) separate foreground lock waits from sync drains and checkpoints.
