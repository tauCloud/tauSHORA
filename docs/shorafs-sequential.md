# S4 sequential I/O on a native volume and shoraFS

This experiment compares the same application stream on the native zoned
ublk export and a directly mounted shoraFS file. It also measures the cost
of enabling the FUSE worker pool and the bounded forward read window
independently. It uses one application thread at depth one. It cannot
measure scaling with concurrent clients.

## December 25 results

The 10 recorded cases wrote 8,320 MiB, then read and verified 16,800 MiB.
None of the 200,960 data calls or 130 fsyncs took a second. No shoraFS
mount reported a GC slice, staging, a read-ahead fallback or dirty data
at shutdown. The 1 MiB window served 16,237 hits per enabled RAID10
case and 7,277 per RAID6 case, about 87% of read bytes in each.

The clearest trade-off is visible with one FUSE worker. Adding the window
raised first-pass throughput by 10.7% on RAID10 and 8.4% on RAID6.
First-pass p99 rose from 87.8 to 94.6 ms and from 47.1 to 66.1 ms
respectively. With four workers on RAID6, turning on the window improved
the first pass by 5.3% and reduced repeat throughput by 3.5%. This is
weak evidence for increasing the worker count on a single stream. Keep
the window optional and measure demand-read tails before widening it.

The native comparison also exposes a write-latency issue. On RAID6 the
single-worker file stream reached 23.85 MiB/s against 21.66 MiB/s raw,
yet p99 was 248.6 ms against 26.3 ms. The file writer batches appends,
so most calls return quickly while a few wait for a batch. The file read
with the window reached 27.19 MiB/s against 37.41 MiB/s raw. These
are observations from one shared TCG host. They cannot predict HC620
device throughput, Optane benefits, or behavior at 95% occupancy.

The four workload columns show **MiB/s / syscall p99 in ms**. The final
two columns are maxima in ms. `fuse` uses one worker, `prefetch` adds a
1 MiB read window, `workers` uses four workers without the window and
`ahead` combines both. Exclude the two rows marked **yes** when comparing
configurations.

| Layout | Profile | Host overlap | Write | Cold | Warm | Tail | Max I/O | Max sync |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| RAID10 | raw | no | 22.15 / 26.1 | 36.31 / 99.0 | 35.92 / 99.3 | 39.01 / 46.5 | 233.7 | 6.4 |
| RAID10 | fuse | no | 22.57 / 244.2 | 24.59 / 87.8 | 25.26 / 86.6 | 24.08 / 46.6 | 494.6 | 14.7 |
| RAID10 | prefetch | no | 24.30 / 244.8 | 27.22 / 94.6 | 27.42 / 93.9 | 26.68 / 71.2 | 303.9 | 9.1 |
| RAID10 | workers | yes | 23.04 / 251.4 | 12.57 / 87.8 | 14.14 / 85.3 | 21.37 / 48.9 | 580.3 | 10.2 |
| RAID10 | ahead | yes | 17.37 / 259.5 | 17.43 / 102.8 | 26.08 / 97.3 | 25.25 / 71.7 | 621.1 | 247.8 |
| RAID6 | ahead | no | 21.95 / 257.4 | 26.68 / 68.0 | 24.65 / 74.5 | 26.38 / 66.0 | 330.8 | 13.0 |
| RAID6 | workers | no | 24.18 / 246.3 | 25.33 / 54.0 | 25.54 / 54.0 | 24.55 / 44.0 | 313.7 | 14.1 |
| RAID6 | prefetch | no | 23.98 / 247.1 | 27.19 / 66.1 | 27.04 / 66.2 | 26.33 / 62.6 | 470.9 | 10.4 |
| RAID6 | fuse | no | 23.85 / 248.6 | 25.07 / 47.1 | 24.47 / 47.8 | 23.46 / 48.6 | 324.1 | 10.2 |
| RAID6 | raw | no | 21.66 / 26.3 | 37.41 / 51.9 | 36.81 / 52.0 | 36.30 / 52.2 | 113.6 | 8.2 |

### Shared host and retries

The 24-CPU host ran other builds, tests and several TCG guests. A host
overlap denotes a run crossing a burst with at least two consecutive
10-second samples of 24 or more runnable tasks. This is a coarse
post-run classification. The guest driver has no host visibility, so
new traces default to `host_overlap=unknown`. We added this field to
the archived records after reviewing the logs.

When an overlap was observed we reran the affected configuration on
fresh members. The table retains the last complete December 25 case for each profile,
even when it was slower. Earlier complete cases with per-request timings
are in the [overlap archive](../benchmarks/results/s4-sequential-overlap.jsonl.gz).
Two RAID10 cases still overlap host bursts. They are useful for checking
integrity and unsuitable for estimating the effect of four workers.

The [run log](evidence/s4-sequential.log) includes the binary hashes,
host samples, exclusions and unfinished attempts. In an earlier pilot,
a repeated RAID10 raw read took 197.33 seconds with four stalls while
the host was overloaded. The repeat without an observed overload took
32.07 seconds and the longest call lasted 219 ms. This variation
precludes attributing the pilot stalls to the storage implementation.

## December 26 RAID10 retries

We repeated the two four-worker profiles sequentially in separate guests,
first with the 1 MiB window and then without it. Both runs used the same
binary, kernel and driver hashes as the original matrix. They wrote
2,304 MiB in total, then read and verified 4,640 MiB. All 55,552 data
calls and 36 fsyncs completed in less than one second. The longest data
call took 551.7 ms and the longest fsync took 10.04 ms.

The table uses the December 25 units. The original matrix is unchanged.

| Profile | Host overlap | Write | Cold | Warm | Tail | Max I/O | Max sync |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| ahead | yes | 23.18 / 244.5 | 28.49 / 92.2 | 28.09 / 93.5 | 28.75 / 63.8 | 474.3 | 9.3 |
| workers | yes | 24.60 / 240.5 | 22.11 / 84.5 | 19.13 / 89.6 | 19.33 / 60.6 | 551.7 | 10.0 |

Both retries still meet the host-overlap criterion. For `ahead`, the first
two samples contained 29 and 27 runnable tasks. Later samples peaked at
five. For `workers`, the samples at 00:30:41 and 00:30:51 UTC both
showed 26 runnable tasks. The host load occurred at different points
in the two runs, so their throughput difference cannot isolate the effect
of read-ahead. The counters confirm 16,237 window hits, exactly 1 MiB
peak allocation and zero fallbacks with the window enabled. Neither run
needed a GC slice.

[Supplementary CSV](../benchmarks/results/s4-sequential-retry.csv)
· [Per-call records](../benchmarks/results/s4-sequential-retry.jsonl.gz)
· [Host samples](evidence/s4-sequential.log)

## Workload and accounting

Each case starts with four fresh sparse file members on guest tmpfs.
The stripe unit is 64 KiB. Both four-member layouts have two data lanes,
so the aligned 128 KiB application request spans one full stripe. Member
zones are 32 MiB, logical zones 64 MiB. Each member also reserves 128 MiB
for metadata. These capacities describe simulated geometry.

| Layout | Physical data zones per member | Four-member data capacity | Volume | Payload per full pass | fsync calls |
| --- | ---: | ---: | ---: | ---: | ---: |
| RAID10 | 26 | 3,328 MiB | 1,408 MiB | 1,152 MiB | 18 |
| RAID6 | 16 | 2,048 MiB | 768 MiB | 512 MiB | 8 |

The [guest driver](../benchmarks/shorafs-sequential.py) uses aligned
`pwritev` and `preadv` with a single buffer. The raw file descriptor uses
`O_DIRECT`. shoraFS sets FUSE `direct_io`, enables `--pipeline-writes` and
uses `--manual-only` without external caches or manual pins. The direct
opens bypass kernel caching at the application interface. The backing
files remain in RAM. The native lab uses inline member queues for the
files, while writable shoraFS uses its threaded engine.

1. Write the entire payload in ascending order, with `fsync` every 64 MiB
   and at EOF if needed. The byte pattern encodes the block number and
   sector position within each block. Short transfers and sync errors
   abort the run.
2. Close, tear down the export or unmount, then assemble again. Check the
   file length and compare every byte on every traversal. **Cold** means
   the first application pass after assembly. Format 2 validation already
   reads extents on mount, so this pass can include internal cache hits.
3. **Warm** repeats the entire stream on the same open file. Each dataset
   exceeds the applicable stripe cache. **Tail** rereads the last 16 MiB
   immediately to measure a range small enough to remain resident.
4. Tear down again, check shoraFS offline, and inspect redundancy and zone
   capacity. Only complete cases produce result records.

All bandwidth uses elapsed monotonic time in the client loop, including
pattern generation, verification and write barriers. Setup, close, teardown
and offline checks are outside that interval. I/O and fsync latencies are
separate syscall times, with nearest-rank p50, p99, maximum and a count
of calls taking at least one second. For these small sync counts p99 is
the maximum. Byte counts are logical application traffic. They do not
measure device write amplification.

Raw RAID10 defaults to a 1 GiB stripe cache and 256 MiB of in-flight
read buffers. shoraFS uses the array defaults of 64 MiB each. The RAID6
comparison matches both settings at 64 MiB. The optional 1 MiB FUSE
window is additional to these budgets. It fetches more data on a demand
read and can move work into fewer, slower requests.

## Reproduction

Use the [isolated QEMU lab](../scripts/vm/README.md) with the disposable
guest marker, guest root, Python 3, FUSE, libfuse 3.12 or newer, ublk,
free lab ID 28 and at least 4 GiB of tmpfs in `/tmp`. No disk passthrough
or networking is needed. The recorded guest used QEMU 8.2.2 TCG, CPU
`max`, 4 vCPUs, 8 GiB RAM, Linux 7.0.0-44-generic, Python 3.12 and
libfuse 3.14.0. The binaries used the December 25 development snapshot
of the Format 2 engine with the worker and read-ahead changes.

Build from a clean checkout with liburing and libfuse3 development headers.

```sh
xmake f -m release --ublk_lab=y --uring=y --shorafs=y
xmake build shora
xmake build shora_ublk_lab
xmake build shorafs
```

In the disposable guest run the following with `bin` set to the
absolute path containing `shora`, `shora_ublk_lab` and `shorafs`.

```sh
driver=benchmarks/shorafs-sequential.py
helper=tests/integration/native-four-drive.py
python3 "$driver" "$bin" "$helper" --layout raid10 --mib 1152 > raid10.log
python3 "$driver" "$bin" "$helper" --layout raid6 --mib 512 \
    --profiles ahead workers prefetch fuse raw > raid6.log
```

The recorded runs used separate boots and captured standard output via
the serial console. A single profile can be run with `--profiles NAME`.
For one boot per profile, concatenate complete runs in the same order as
the commands above. Extract only successful runs. The
[report](../benchmarks/shorafs-sequential-report.py) checks geometry,
matching kernel and payload, phase sequence, verified bytes, barrier
counts, timing bounds and daemon counters before it emits CSV.

```sh
sed -n 's/^S4SEQ //p' raid10.log raid6.log | tr -d '\r' | gzip -n > seq.jsonl.gz
python3 benchmarks/shorafs-sequential-report.py seq.jsonl.gz > seq.csv
python3 benchmarks/test_shorafs_sequential.py
```

[Recorded call times and daemon counters](../benchmarks/results/s4-sequential.jsonl.gz)
· [Latency and bandwidth CSV](../benchmarks/results/s4-sequential.csv)
