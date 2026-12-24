# S4 · shoraFS on four HC620 drives with Optane

[Call times](../benchmarks/results/s4-hc620-tiers.jsonl) · [Pooled results](../benchmarks/results/s4-hc620-tiers.csv)
· [T1 policy](rfcs/0034-shorafs-t1.md) · [Recovery tests](evidence/s4-tiers.log)

For the later append and writeback policy, see the
[optimized retest](shorafs-optimized.md). This page records the baseline.

The clean read tier improved hot 4 KiB read IOPS by **16.2×**
over HDD alone. Adding write staging improved 4 KiB overwrite IOPS by
**1.96×** over HDD alone, including sync time. The same
policy reduced 64 KiB overwrite throughput by **18.4%**.
Keep staging opt-in. This short test deliberately used a small staging
area and a hot working set.

## Measurements

Each row pools both runs. Throughput includes explicit sync time and
client work inside the phase. Latencies are milliseconds. Percentiles
are nearest ranks across individual read or write system calls. Syncs
are shown separately. Each overwrite row includes 16 syncs, and each
sequential row includes two. The warm-up phase is in the CSV only.

| Workload | Mode | MiB/s | IOPS | p50 | p99 | Max | Sync max |
|---|---|---:|---:|---:|---:|---:|---:|
| 128 KiB sequential write | HDD | 11.821 | 94.57 | 10.043 | 16.813 | 147.707 | 5.636 |
| 128 KiB sequential write | Read | 12.311 | 98.49 | 8.594 | 16.813 | 148.698 | 5.176 |
| 128 KiB sequential write | Read + stage | 11.962 | 95.7 | 9.806 | 16.774 | 150.461 | 5.286 |
| 4 KiB hot read | HDD | 2.929 | 749.7 | 1.477 | 1.753 | 1.890 | – |
| 4 KiB hot read | Read | 47.385 | 12130.6 | 0.081 | 0.125 | 0.142 | – |
| 4 KiB hot read | Read + stage | 49.103 | 12570.4 | 0.079 | 0.119 | 0.151 | – |
| 4 KiB overwrite | HDD | 3.751 | 960.13 | 0.118 | 37.827 | 54.781 | 12.734 |
| 4 KiB overwrite | Read | 3.818 | 977.44 | 0.115 | 37.751 | 57.386 | 5.678 |
| 4 KiB overwrite | Read + stage | 7.368 | 1886.22 | 0.087 | 0.169 | 56.283 | 138.845 |
| 64 KiB overwrite | HDD | 6.33 | 101.27 | 11.491 | 50.185 | 53.820 | 6.248 |
| 64 KiB overwrite | Read | 5.961 | 95.38 | 5.433 | 48.474 | 55.456 | 6.212 |
| 64 KiB overwrite | Read + stage | 5.164 | 82.62 | 3.187 | 49.804 | 57.686 | 137.066 |

No timed read, write or explicit sync exceeded one second. This was a
short workload with no GC. It cannot settle the earlier high-occupancy
stall question. All six HDD-only reopens matched the expected file digest.

### Where the time and traffic went

- **Reads.** Both Optane modes served 448 of 512 measured hot reads
  from the external tier in each run. With the same RAM budget, trial
  one saw 448 MiB fewer HDD reads with the clean tier.
  A miss can read and verify an entire 1 MiB extent for a 4 KiB request.
  Investigate finer-grained verification before extrapolating this gain.
- **4 KiB writes.** Syncs accounted for 73.0% of the staged phase
  time. A low write p99 can coexist with a long flush. The longest
  sync took 138.84 ms. The next measurement should
  separate time waiting for dirty runs from the final HDD barrier.
- **64 KiB writes.** The 512 KiB queue filled in both runs.
  Across both overwrite sizes the worker issued 813 proactive
  runs, while admission needed 80 synchronous pressure drains.
  Of 80 MiB staged, 10.53 MiB replaced pending pages and
  69.47 MiB reached the normal extent path. These counters cover
  both sizes together. Each aligned 64 KiB update can require 16 scratch
  writes and later 16 reads. Measure a larger budget, batched slot I/O
  and direct bypass at 64 KiB before picking a new threshold.
- **Sequential writes.** Each staged run bypassed all 64 MiB. This
  measures the serialized FUSE path with 128 KiB requests. Profile the
  frontend and extent publication before comparing to deep-queue raw
  array throughput.

Device-wide traffic during the workload, in MiB, summed over the four
HDD members. The read/write mode is labelled `rw`.

| Trial | Mode | HDD read | HDD written | Optane read | Optane written |
|---|---|---:|---:|---:|---:|
| 1 | hdd | 1008.26 | 212.88 | 0.00 | 0.00 |
| 1 | read | 560.26 | 212.88 | 3.50 | 1.56 |
| 1 | rw | 556.01 | 200.91 | 38.24 | 41.57 |
| 2 | rw | 567.32 | 200.73 | 38.23 | 41.59 |
| 2 | read | 560.26 | 212.88 | 3.50 | 1.57 |
| 2 | hdd | 1008.26 | 212.88 | 0.00 | 0.00 |

## Workload and limits

The test host was tauNAS001 running Debian Linux 7.3.4+deb13-amd64.
The [FUSE application](../apps/shorafs/main.cpp) used the native
Linux zoned backend on the existing four-HC620 RAID10 test array
(4 KiB sectors, 64 KiB stripe unit, 256 MiB physical zones).
Six new volumes each had six logical zones of 512 MiB and 512 filesystem
metadata pages. The prior block test volume was retained. No WCE change
or power interruption was performed. After an initial device lock
conflict, the harness waited for udev and repeated exclusive checks
before continuing on the first empty volume. No timed run was discarded.

All mounts bypassed the kernel FUSE data cache and disabled the RAID
stripe cache. Each had the same 64 KiB RAM file cache. HDD alone used no
Optane files. Read caching used 65,536 clean slots (256 MiB payload)
with direct I/O. Read/write caching added a separate 512 KiB direct
staging file. That budget deliberately puts the queue under pressure.
It holds only eight aligned 64 KiB overwrites and does not estimate
performance with gigabytes of dirty capacity. Each run started with
fresh files. The tiers lived on ext4 on the Intel SSDPEL1K375GA, within
a length-limited 8 GiB loop starting at 1 GiB. The loop and private
mount were released at the end.

The [workload](../benchmarks/shorafs-tiers.py) has one synchronous
client, seed 51017. Trial one ran HDD, read, then read/write. Trial two
reversed this order. Within each run the phases were identical.

1. Create a 64 MiB file in 512 writes of 128 KiB. Sync once.
2. Touch each of 128 random 4 KiB pages twice to train admission.
   Time four more passes over that same set in the same shuffled order.
   Verify every read. The hot working set is eight times the RAM budget.
3. Issue 2,048 random 4 KiB overwrites in the first 512 KiB. Sync every 256.
4. Issue 512 random 64 KiB overwrites in a 16 MiB region starting at
   2 MiB. Sync every 64. The two random profiles differ in locality
   and sync spacing as well as request size.
5. Compare all bytes. Unmount and run the read-only filesystem checker.
   Remount without either cache file and verify the complete file digest.
   The same content generator supplies an independent expected digest.

The timed phases exclude array assembly, warm-up, full comparison,
unmount and recovery. Device counter deltas cover the entire workload,
including warm-up and final comparison on the initial mount. Each
`io` row in the trace contains reads, sectors read, writes and sectors
written in Linux block-stat order (four HDDs then Optane, 512-byte
accounting sectors). The counters are device-wide. Per-call samples,
syncs and phase durations are nanoseconds. The two runs per mode show
repeatability on this workload only. The data file occupies 2.08% of a
3 GiB test volume. No filesystem GC was needed. Larger working sets,
high physical occupancy and steady-state GC require separate tests.

## Verification and reproduction

The [regression evidence](evidence/s4-tiers.log) includes finite-zone
95% occupancy simulations, four Linux null_blk layouts and separate
file-backed FUSE tests. The [fault matrix](../tests/fs/staging_test.cpp)
uses 20 persistence sites, four fault types and four volatile outcomes,
then checks both HDDs and each single survivor on a mirror. The resulting
960 checks include lost T1 and an interrupted checkpoint. Staging I/O
errors, corruption and a failed second scratch write are injected
separately. The NAS remounts test clean shutdown and cache omission.
All physical members remained powered.

Use [a fresh experimental mount](shorafs.md#linux-hm-smr-and-optane)
with `--no-stripe-cache --cache-bytes 65536`. Supply a distinct new
file and trace for every run. Verify after mounting with no T1 options.

```sh
python3 benchmarks/shorafs-tiers.py "$mnt/payload" "$results/run.json"
# After unmount, read-only check and HDD-only remount
python3 benchmarks/shorafs-tiers.py "$mnt/payload" "$results/run.json" --verify
python3 benchmarks/shorafs-tier-report.py benchmarks/results/s4-hc620-tiers.jsonl --verify benchmarks/results/s4-hc620-tiers.csv
python3 benchmarks/test_shorafs_tiers.py
```
