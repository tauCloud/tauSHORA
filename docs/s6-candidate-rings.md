# S6 · Paired FUSE transport trials

[中文](s6-candidate-rings.zh-CN.md) · [Workload](s6-candidate.md#optional-paired-transport-run) ·
[Transport settings](shorafs-fuse-uring.md)

Both runs delivered every measured read, write and sync on the requested
ring mounts through FUSE over io_uring. Each run counted **27,510 ring
callbacks**, consisting of 26,112 reads, 1,344 writes and 54 syncs.
The classic mounts had the same operation counts. All 192 trials
passed full file verification after scratch removal and read-only remount
in the original member order.

The most consistent gain in cold-read rate came from allowing concurrent
verified reads. Ring delivery alone did not consistently improve rate
or eliminate long application latencies. Keep these settings independent.

| Run | JSONL | By operation | Per-mode medians |
|---|---|---|---|
| A | [96 mounts](../benchmarks/results/s6-candidate-rings-a.jsonl.gz) | [204 rows](../benchmarks/results/s6-candidate-rings-a.csv) | [68 rows](../benchmarks/results/s6-candidate-rings-a-summary.csv) |
| B | [96 mounts](../benchmarks/results/s6-candidate-rings-b.jsonl.gz) | [204 rows](../benchmarks/results/s6-candidate-rings-b.csv) | [68 rows](../benchmarks/results/s6-candidate-rings-b-summary.csv) |

## Cold 4 KiB random reads

Each mount performed 1,024 reads at QD32. Each cell gives the median
IOPS and median fio P99 in milliseconds over three repetitions.
The two runs used identical binaries under varying load on a shared host.

| Stack | Admission and reads | A classic | A ring | B classic | B ring |
|---|---|---:|---:|---:|---:|
| HDD | default | 239 / 300 | 161 / 338 | 455 / 246 | 317 / 152 |
| HDD | FIFO | 328 / 116 | 251 / 177 | 421 / 92 | 319 / 131 |
| HDD | parallel | 741 / 55 | 452 / 181 | 863 / 53 | 709 / 62 |
| HDD | both | 414 / 137 | 456 / 106 | 648 / 57 | 659 / 65 |
| T1 | default | 250 / 396 | 238 / 209 | 373 / 317 | 456 / 98 |
| T1 | FIFO | 277 / 150 | 340 / 150 | 366 / 105 | 452 / 95 |
| T1 | parallel | 574 / 76 | 608 / 78 | 775 / 59 | 727 / 66 |
| T1 | both | 551 / 77 | 518 / 101 | 647 / 58 | 580 / 77 |

## Tail latency across suites

The fio columns cover 42 jobs per row. The callback columns include
the separate recent-write probes. The scopes and clocks differ.
Counts of slow jobs and counts of slow individual callbacks cannot be
subtracted to infer how many requests stalled outside the daemon.

| Run | Transport | fio jobs with max ≥ 1 s | fio max ms | Callbacks ≥ 1 s | Callback max ms |
|---|---|---:|---:|---:|---:|
| A | classic | 7 | 2276.92 | 0 | 970.56 |
| A | ring | 6 | 2953.30 | 0 | 759.75 |
| B | classic | 3 | 1345.57 | 3 | 1322.41 |
| B | ring | 0 | 510.97 | 0 | 379.71 |

In B all three slow callbacks were cold reads with default admission
and serial reads. The longest waited 1319.71 ms for the lock and held
it for 2.70 ms. In A the longest ring callback held the lock for
759.70 ms on a grouped write. These examples support collecting
[per-workload windows](shorafs-request-stats.md) alongside fio.

For the T1 sequential 1 MiB write at QD16, median classic / ring MiB/s
was 39.4 / 35.6 in A and 39.0 / 34.4 in B with default options. With
deferred close and a 4 MiB window it was 41.7 / 35.3 and 40.9 / 34.4.
In A the strict eight-batch check failed for three of the twelve
windowed trials. In round three, HDD classic used ten batches, HDD ring
nine and T1 classic nine. Each trial still appended exactly 32 MiB
in 32 calls without overwrites. A partially filled window can be
published during a pause between writes. The archive cannot identify
the cause of each split. All twelve in B had eight batches and passed
the strict check. The reports include all pairs and mark split windows.

## Environment and replay

QEMU TCG, four vCPUs, 3 GiB guest RAM, Linux 7.0.0-44-generic,
libfuse 3.18.3 and fio 3.36. The four simulated file members and
scratch storage used guest tmpfs. The `fc345dc` daemon SHA-256 was
`a39e43bf0b3aff52be63e3f8743dd0b29ff4692a45245d4c8941312e9f058e61`.
The [driver](../benchmarks/hc620/s6candidate.py) took
`--compare-transport 4` with all suites. Four classic workers stayed
available on both mounts. The ring mount additionally requested four
entries per CPU. Transport order alternated by repetition, stack and
mode on fresh matched copies. Trial A overlapped the host's regression
builds and tests. B also shared the host with other measurements.
Neither trial measures HC620 or Optane device times.

From `benchmarks/results` verify both offline reports with Python 3.12.

```sh
set -eo pipefail
for tag in a b; do
    stem="s6-candidate-rings-$tag"
    python3 ../hc620/s6candidate_report.py "$stem.jsonl.gz" --compare-transport 4 --report-split-windows | cmp - "$stem.csv"
    python3 ../hc620/s6candidate_report.py "$stem.jsonl.gz" --compare-transport 4 --report-split-windows --summary | cmp - "$stem-summary.csv"
done
python3 ../hc620/s6candidate_report.py s6-candidate-rings-b.jsonl.gz --compare-transport 4 >/dev/null
```
