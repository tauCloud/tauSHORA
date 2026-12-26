# S6 · RAID10 through a continuous FUSE workload

[中文](s6-sequence-results.zh-CN.md) · [Protocol and modes](s6-sequence.md) ·
[Archive](../benchmarks/results/s6-sequence.jsonl.gz) ·
[Per repetition](../benchmarks/results/s6-sequence.csv) ·
[Summary](../benchmarks/results/s6-sequence-summary.csv)

All 54 trials completed nine live measurement windows, reconciled their
counters and verified the final 32 MiB file after removing all cache
files and reopening the members in reverse order. A matching digest
establishes consistency across this transition. It cannot detect a
mistake already present in the reference file.

## Where the wait occurred

Two of 439,608 timed callbacks lasted at least one second. Both were
T1 sequential reads. Each row uses one callback for all three internal
times. The fio maximum belongs to the same phase and can come from a
different request. All values are milliseconds.

| Mode | Round | Callback | Lock wait | Hold | fio maximum |
|---|---:|---:|---:|---:|---:|
| parallel | 2 | 1260.10 | 1224.08 | 36.01 | 1581.77 |
| base | 3 | 1216.85 | 1179.37 | 37.48 | 1426.43 |

The seven FIFO modes had no one-second callbacks in 320,240 observations.
Their longest callback was 615.62 ms. Yet 22 of their 294 fio jobs
including the warm pass had application maxima of a second or more.
The longest was 2099.29 ms during an HDD sequential read. The other
two modes had three such maxima in 84 jobs. These samples include
different modes and different numbers of requests. FIFO orders
callbacks after worker entry. It cannot bound time spent waiting for
a worker, kernel completion or guest scheduling. There is no request
identifier shared between the two clocks.

## Three-run medians

Sequential write and read rates use MiB/s. Random columns use 4 KiB
IOPS at the indicated depth. P99 columns use fio total latency at QD32.
Sync is the separate fdatasync after the QD32 writes. All three latency
columns use milliseconds. Each cell is a median over three independent
observations, so a row may combine different runs.

| Stack | Mode | Seq W | Seq R | R1 | W1 | R32 | W32 | R P99 | W P99 | Sync |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| HDD | base | 43.5 | 33.6 | 375.8 | 407.3 | 1041.3 | 521.2 | 127.4 | 179.3 | 5.6 |
| HDD | fair | 36.2 | 31.7 | 335.0 | 318.7 | 366.0 | 215.6 | 139.5 | 221.2 | 4.0 |
| HDD | parallel | 35.7 | 33.5 | 280.4 | 403.4 | 1024.3 | 372.0 | 64.7 | 198.2 | 10.8 |
| HDD | paired | 41.6 | 33.8 | 341.3 | 317.0 | 680.6 | 352.9 | 95.9 | 121.1 | 9.8 |
| HDD | nearby | 33.4 | 26.9 | 217.3 | 343.7 | 490.4 | 187.9 | 166.7 | 256.9 | 17.2 |
| HDD | balanced | 46.2 | 31.9 | 312.2 | 364.3 | 570.6 | 291.5 | 86.5 | 152.0 | 19.1 |
| HDD | window4 | 38.0 | 21.5 | 200.3 | 237.1 | 400.0 | 288.3 | 106.4 | 166.7 | 6.3 |
| HDD | window6 | 35.4 | 17.2 | 184.5 | 247.9 | 753.6 | 403.1 | 59.5 | 107.5 | 3.1 |
| HDD | window8 | 40.0 | 19.0 | 314.7 | 398.6 | 1016.4 | 417.9 | 45.4 | 105.4 | 3.0 |
| T1 | base | 46.6 | 35.8 | 370.9 | 1266.9 | 1579.2 | 1557.6 | 79.2 | 267.4 | 57.7 |
| T1 | fair | 33.1 | 27.0 | 307.5 | 1311.3 | 533.0 | 1243.8 | 99.1 | 168.8 | 71.6 |
| T1 | parallel | 26.9 | 22.1 | 112.4 | 430.7 | 518.0 | 1177.4 | 131.6 | 341.8 | 100.4 |
| T1 | paired | 32.0 | 25.9 | 270.2 | 1278.8 | 1510.7 | 1609.8 | 38.5 | 149.9 | 92.5 |
| T1 | nearby | 20.5 | 19.3 | 203.9 | 961.5 | 632.3 | 1307.6 | 128.5 | 179.3 | 81.9 |
| T1 | balanced | 42.0 | 29.3 | 194.7 | 397.4 | 642.2 | 971.8 | 81.3 | 202.4 | 41.4 |
| T1 | window4 | 39.0 | 26.2 | 190.7 | 701.3 | 750.2 | 788.1 | 87.6 | 139.5 | 52.8 |
| T1 | window6 | 37.9 | 26.9 | 243.4 | 828.1 | 1040.2 | 1182.9 | 54.3 | 72.9 | 200.4 |
| T1 | window8 | 50.3 | 32.4 | 290.7 | 685.5 | 508.0 | 595.2 | 162.5 | 187.7 | 50.5 |

Each 4, 6 and 8 MiB window produced exactly 16, 12 and 8 append
batches respectively across the two sequential write passes. Each
pass had its own sync. The four T1 modes retaining recent writes
reported 1,615 eligible clean hits over 36,846 QD32 random read
callbacks, including ramp. The other five T1 modes reported zero
over 46,467. QD1 random reads preceded random writes and had zero
hits throughout. Retention also changes fill traffic. Mode order,
the number of earlier writes and their placement affect later reads.

## Bounds and replay

These are file-backed simulations in three separate QEMU TCG boots
with four vCPUs, 3 GiB RAM, Linux 7.0.0-44-generic and fio 3.36.
The binaries were pinned at `7aa353d` with the `7c01adb` driver.
Host builds and other simulations ran concurrently. The second boot
completed all 18 records and reported guest exit zero and power down.
Its host wrapper received SIGTERM before extraction. The retained
serial output was checked against the other boots and parsed in full.
No phase was spliced or retried inside a sequence.

Do not use these rates as HC620 targets. For hardware diagnosis keep
both the fio timings and the internal lock and I/O counters. The
[automated replay](../benchmarks/hc620/test_s6sequence.py) checks both
tables against the original compressed records.

```sh
cd benchmarks/results
python3 ../hc620/s6sequence_report.py s6-sequence.jsonl.gz | cmp - s6-sequence.csv
python3 ../hc620/s6sequence_report.py s6-sequence.jsonl.gz --summary | cmp - s6-sequence-summary.csv
```
