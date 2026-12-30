# Four HC620 members at full RAID10 geometry

This run started on December 26, 2026 UTC. Its [16 diagnostic jobs](s6-hc620-paths.md)
passed the cache-free readback. The 95% fill started at 22:04:32 UTC.
A completed interval means the file sync returned and its live-byte
count matched. The high-occupancy overwrite and cold checks are separate
milestones. The [32 GiB comparison](s6-hardware.md) remains a separate
three-round experiment.

## Filling 95% of the volume

The four drives reached **23.94854 TiB of live data** at 19:15:31 UTC on
December 27, about 21 hours and 11 minutes after the first write.
The [recorded workload](evidence/s6-full-v9/intervals.jsonl.gz) covers
3,138,983 application writes of 8 MiB. All [767 syncs](evidence/s6-full-v9/intervals.csv)
returned with the expected live-byte count. Throughput including sync
averaged **329.37 MiB/s** across 76,241.33 seconds of measured intervals.
The last interval comprised 1,447 writes. Written and live space matched
at every sync. The reset and relocation counters stayed at their initial
values throughout the fill.

| Starting occupancy | Intervals | MiB/s | Writes ≥ 1 s | Longest write, ms | Sync P99, ms |
|---|---:|---:|---:|---:|---:|
| 0–5% | 41 | 420.96 | 15 | 1,105.72 | 96.63 |
| 45–50% | 40 | 347.98 | 16 | 1,115.76 | 98.16 |
| 80–85% | 40 | 260.43 | 15 | 1,117.49 | 102.87 |
| 85–90% | 41 | 244.44 | 14 | 1,089.73 | 120.95 |
| 90–95% | 40 | 229.01 | 10 | 1,039.54 | 130.87 |
| Entire fill | 767 | 329.37 | 251 | 1,173.70 | 110.77 |

The [last occupancy range](evidence/s6-full-v9/occupancy.csv) started
at 23,264 GiB, or 90.12% of capacity. It averaged 45.6% less throughput
than the first. File position and occupancy changed together. Across the
fill, individual intervals reported write P99s of 47.25–98.95 ms. The
longest sync took 139.30 ms. The highest sampled mount RSS was 2,536.6 MiB.
After the first sync the four HDDs recorded 2.0031 host bytes written
per input byte, including the second copy. The Optane recorded zero
written sectors in that period.

The [97 fill windows](evidence/s6-full-v9/windows.csv) accounted for
25,111,864 callbacks of 1 MiB each. Of these, 241 took at least a second.
In the 95 full windows of 256 GiB, the slowest write callback in each
spent 95.5–98.6% of its time in checkpoint publication and less than
17 µs waiting for the guard. The slowest took 1,169.83 ms, including
1,141.96 ms in checkpoint publication. The [optional page target](s6-overlay-limit.md)
was added after launch. The fill alone does not establish recovery.

```sh
evidence=docs/evidence/s6-full-v9
(cd "$evidence" && sha256sum -c SHA256SUMS)
python3 benchmarks/hc620/s6full_report.py --partial "$evidence/intervals.jsonl.gz"
```

## Overwrites at 95%

With the file length fixed, a single writer cycled over the first
8 GiB four times, then wrote random pages to the first GiB. All
160 additional syncs preserved the live-byte count. Throughput and
IOPS in the [phase summary](evidence/s6-full-v9/summary.csv) include
those syncs. The application write sizes and sync intervals differ.

| Workload | Calls | Syncs | Throughput | Interval write P99, ms | Longest write, ms | Sync P99 / max, ms |
|---|---:|---:|---:|---:|---:|---:|
| 32 GiB rotating, 8 MiB | 4,096 | 32 | 158.37 MiB/s | 81.61–110.72 | 317.65 | 59.05 / 59.05 |
| 2 GiB random, 4 KiB | 524,288 | 128 | 2,254.14 IOPS | 5.68–8.16 | 1,069.27 | 544.19 / 553.21 |

Only one application write took at least a second, in the fifth
random batch. The [combined overwrite window](evidence/s6-full-v9/windows.csv)
had one such callback. Of its 1,069.16 ms, 1,069.04 ms went to acquiring
the maintenance guard. Queue time was 284 ns and service took 119 µs.
No other measured callback acquired the guard during the wait. These
counters cannot identify the owner. The longest sync callback took
553.13 ms, including 367.00 ms in checkpoint publication.

### Write traffic and staging

During the rotating overwrite, the four HDDs recorded 2.0005 bytes
per input byte and the Optane recorded no sector writes. During the
random overwrite the ratios were **10.47 on HDD and 1.25 on Optane**.
Throughput fell across four successive blocks of 512 MiB each.

| Random batches, one-based | IOPS with sync | Sync P50, ms | HDD bytes / input byte | Optane bytes / input byte |
|---|---:|---:|---:|---:|
| 1–32 | 3,101.71 | 168.93 | 5.23 | 1.26 |
| 33–64 | 2,241.82 | 487.92 | 11.12 | 1.23 |
| 65–96 | 2,021.98 | 503.54 | 12.58 | 1.25 |
| 97–128 | 1,955.10 | 499.11 | 12.95 | 1.24 |

Each row divides 131,072 writes by the sum of 32 [interval durations](evidence/s6-full-v9/intervals.csv).
Sector differences start at the sync immediately before each group.
They include metadata and other device traffic. The observation does
not isolate the cause of the slowdown.

The [unmount counters](evidence/s6-full-v9/intervals.jsonl.gz) provide
a separate accounting of payload bytes. The file stage accepted all
524,288 random pages. It replaced 1,833 dirty pages before drain. The
remaining 2,139,975,680 bytes, plus 26,366,057,644,032 bypass bytes,
match the sum of 529,489,920 bytes staged at the RAID layer and
26,367,668,129,792 RAID bypass bytes. File dirty bytes and RAID stage
use both ended at zero. The clean tier reported zero hits, misses and
writes during this mount. The native [`pipelined` counter](../src/array/stripe_io.cpp)
recorded 4,096 writes admitted behind an outstanding write to the same
zone. Its value counts overlap events and can be zero with the feature
enabled.

The RAID layer received 26,368,197,619,712 bytes. Dividing by the
128 KiB logical stripe size gives 201,173,382 complete stripes and
92 KiB left over. Each member recorded 13,184,098,762,752 data bytes,
exactly one 64 KiB unit per complete stripe. Partial tails can persist
in the [protected member metadata](rfcs/0040-raid-stripe-staging.md#ordering-and-recovery).
The byte counts alone cannot establish the contents of the tail.

At the final sync, written space exceeded live space by 33.993 GiB.
About 1.23 TiB remained unwritten. No additional reset, relocation or
reclaim was observed after the first fill sync. The GC audit never
needed to yield. [Separate simulations](shorafs-maintenance.md#resumable-reference-checks)
exercise audit resumption. The largest sampled mount RSS across both
phases was 2,625.2 MiB. This workload cannot establish steady-state GC
or cache saturation.

## Configuration

* Four physical HC620 members on the same Linux NAS, the same WCE
  setting and a private mount namespace. The Optane cache mapping
  spans GiB 1 through 9, with the upper endpoint excluded.
* Native v9 RAID10, 4 KiB sectors, 64 KiB stripe units, four spare
  bands. Each member has 51,632 sequential zones. The volume owns
  51,628 logical zones of 512 MiB and exposes 27,717,571,444,736 bytes.
  The logical open and active limits were 125 and 128 respectively.
* The checksum index can hold 12,288 dirty pages. The Format 3 arena
  has 2,359,296 pages (9 GiB). Total native metadata spans
  24,837,849,088 bytes per member. The checkpoint and map budgets
  passed inspection at this geometry. No implicit format conversion
  is involved.
* An aligned 8 MiB extent uses one mapping slot and eleven continuation
  slots for 127 internal 64 KiB CRC boundaries. At 95%, ideal packing
  therefore uses 37,667,796 slots before namespace metadata. A 6 GiB
  arena provides 37,748,736 slots and would leave only 80,940. The
  larger arena allows 56,623,104 slots. Splits and fragmented writes
  can still exhaust metadata before the data volume fills.
* Four FUSE workers, FIFO admission, path and member statistics,
  pipelined writes, deferred CLOSE, aligned 8 MiB append window,
  reset pacing, 65,536 decoded index pages, 16 MiB file cache,
  64 MiB split cache and the staging edit cache. The clean tier has
  786,431 slots with direct random admission. The file and RAID stages
  are 512 MiB each. The optional background audit budget is 8,192 nodes.
  The service used the same frozen binaries as the
  [path experiment](s6-hc620-paths.md#reproduction-and-limits). They
  predate the allocation-free FIFO implementation, the optional
  checkpoint page target and the new in-memory name index.

## Workload and proof

The [workload](../benchmarks/hc620/s6full.py) takes an already mounted
disposable directory. It has no device selection, reset or formatting
code. After checking the previous four diagnostic files and removing
them, the site runner reclaims the old zones and checks zero live and
written bytes. Reset and reclaim counters can therefore start above zero.

1. Create an exclusive regular file. Write 3,138,983 aligned 8 MiB
   groups with direct I/O, for **26,331,697,905,664 bytes** (23.94854
   TiB). This is the first whole group reaching 95% of usable capacity.
   The payload repeats a fixed pattern and identifies offset and
   generation at both ends of every MiB. Record each group latency.
2. Issue `fdatasync` every 32 GiB and once for the final short interval.
   Each of the 767 intervals reports elapsed time including sync,
   separate sync latency, nearest-rank P99, maximum, calls at or above
   one second, high-water RSS, disk sector counters and filesystem
   space. A separate request snapshot covers the first interval, then
   blocks of eight intervals and a final remainder.
3. Maintain the file length while cycling over the first 8 GiB four
   times in 1 GiB spans. Sync each span. Then issue 128 batches of
   4,096 deterministic 4 KiB page updates to the first GiB, with one
   sync per batch. Physical slack after filling is about 1.26 TiB.
   This hot workload does not guarantee GC pressure across all zones.
   See the [20 GiB occupancy runs](s6-staged-pairs.md) for forced GC.
4. Cleanly unmount, check both stages, remove the three cache files,
   reverse member order and reassemble without external caches.
   The frozen build used a writable mount to avoid a second full data
   pass. Current Format 3 read-only mounts also verify data on access.
   The verifier opens the file read-only.
   Read and compare all modified bytes plus 256 evenly spaced 8 MiB
   groups, counting overlaps once. An exact size check, expected page
   generations and a digest over the selected bytes accompany the
   comparison. Sampling cannot validate every byte of the cold volume.

## Full readback in disposable guests

The [reduced FUSE test](../tests/integration/shorafs-full.py) ran in
disposable QEMU guests with temporary file members. Each member used 44 zones
of 4 MiB and 64 MiB for metadata. At 32 MiB, RAID0 rejected the Format 3
arena and CoW reserve. All four layouts used the larger reservation,
40 logical zones, 4 KiB sectors, 64 KiB stripe units and 1,024 Format 3
pages. The runtime page target was 16 and the GC audit budget was 256.

Each guest filled 95%, synced every 64 MiB and at the end, overwrote two
8 MiB spans and issued two batches of 64 random 4 KiB writes. The test
checked the callback counts, timing and live bytes. Each layout had
two independent runs.

* The clean run unmounted, then checked the configured limits, full
  checkpoints, stage drains and cache error counters.
* The interruption run sent SIGKILL to its writable FUSE child
  after the last sync, file close and accounting checks, before
  unmount. It required the child's signal exit. There is no shutdown
  statistics report for a killed process. The guest kernel and
  simulated device files remained available throughout.

Both runs discarded the clean tier and both staging files and read
the entire file on a reversed, **read-only** mount. The table shows
MiB per run. Both sets of four comparisons covered 1,672 MiB each.
An [independent replay](../benchmarks/hc620/test_s6full.py) regenerates
the [recorded digests](evidence/s6-full-v9-rehearsal.csv).

| Layout | Usable MiB | Verified MiB | Distinct updated 4 KiB pages |
|---|---:|---:|---:|
| RAID0 | 640 | 608 | 125 |
| RAID10 | 320 | 304 | 125 |
| RAID5 | 480 | 456 | 125 |
| RAID6 | 320 | 304 | 125 |

In a disposable FUSE-enabled guest with the release binaries in
`$bin`, run the following once per layout. Omit `--layout` to run the
four cases sequentially in the same guest.

```sh
python3 tests/integration/shorafs-full.py --bin "$bin" --layout raid10
python3 tests/integration/shorafs-full.py --bin "$bin" --layout raid10 --crash
```

A separate QEMU run with four Linux null_blk devices exercised all
four diagnostic configurations, 552 MiB of a 576 MiB volume and a
288 MiB cold comparison. VM checks cannot establish real power-loss
recovery, physical transfer or the full-drive result.

## Sync reply and callback end

The application stops timing when `fdatasync` returns. The
[daemon](../apps/shorafs/main.cpp) waits for the filesystem sync,
sends the reply and then stops its [callback timer](../apps/shorafs/request_stats.hpp)
before unlocking. The client can already be running when the worker
takes that final timestamp. In particular, time spent inside and
returning from the reply is part of the measured hold.

Two additional RAID10 runs in one disposable guest used the same
304 MiB test above with `--timings`. The second used a local test build
that saved the result of `fuse_reply_err(req, 0)` in `ops.fsync`,
waited 75 ms with `usleep` and returned the saved result. The delay
was confined to the guest test binary. Each run had 448 write callbacks
and nine sync callbacks. Both cold comparisons matched the same digest.

| After each sync reply | Application sync total, ms | Callback wait + hold, ms | Difference, ms |
|---|---:|---:|---:|
| Ordinary return | 396.349 | 389.967 | −6.382 |
| 75 ms delay | 404.449 | 1,078.142 | +673.693 |

The [recorded pair](evidence/s6-full-v9-replies.jsonl.gz) includes
the interval summaries, full callback windows and readback digests.
The [tests](../benchmarks/hc620/test_s6full.py) run both windows
through the same timing checks as the hardware experiment. The delay
demonstrates how the sign can change. It cannot identify what delayed
an individual callback on the NAS.

In hardware window 43, eight `fdatasync` calls took 690,683,274 ns.
The callback wait and hold times summed to 690,833,295 ns, or 150,021 ns
more than the caller total. Wait and measured pre-reply work accounted
for 688,441,276 ns. The archive retains all three observations.

## Reading the evidence

The [offline verifier](../benchmarks/hc620/s6full_report.py) accepts
only a normalized JSONL stream. It checks interval order, sizes and
generations, including the short tail. It also checks latency bounds,
accounting, monotonically increasing counters, measured callbacks and
quiescent window boundaries. The first sync defines the origin for
elapsed wall time and sector deltas. Its workload time is included in
the rate. Its disk traffic cannot be derived from those deltas.
Interval P99 values describe their respective intervals. Their average
would not give a run-wide P99.

The [phase summary](evidence/s6-full-v9/summary.csv) divides the total
bytes and write calls by the sum of interval durations, including sync
and excluding time between intervals. It gives the range of interval
write P99s and the nearest-rank P50 and P99 of all syncs in each phase.

The [callback windows](evidence/s6-full-v9/windows.csv) keep the sum
of caller sync times in `fdatasync_ns`. The signed
`sync_callback_delta_ns` is the sum of callback wait and hold times
minus that caller total. The verifier checks that admission and
instrumented work before the sync replies fit within the corresponding
caller times. A single application write can issue multiple callbacks
with overlapping waits. The guarded path times must fit within the
write phase, and the admission and measured paths of the slowest
callback must fit within one caller operation. Across all operations,
holds cannot sum to more than the quiescent window, and waits plus
holds cannot exceed the time available to four workers.

The raw `rss_kib` column preserves each `VmHWM` observation from the
mount process. Linux [reports RSS asynchronously](https://docs.kernel.org/filesystems/proc.html)
and [documents VmHWM as inaccurate](https://man7.org/linux/man-pages/man5/proc_pid_status.5.html).
Intervals 119 and 120 reported 1,292,944 and 1,291,900 KiB. The
summary tracks the largest observation so far in `rss_hwm_kib`, the
latest in `rss_last_kib` and the number of adjacent decreases in each
group in `rss_decreases`. Time, sector and cumulative filesystem
counters are checked separately.

The `last_nonlive_bytes` and `max_nonlive_bytes` columns give the last
and largest observed differences between written and live space at sync
boundaries. They exclude short peaks between observations. The deltas
in zones reset, bytes relocated and bytes reclaimed cover the same
intervals as the sector deltas. In particular, the 36 resets already
observed at the first sync do not count toward the fill. The site had
just reclaimed the diagnostic files.

Sector deltas count writes across all four HDDs and separately on the Optane in
512-byte units. Compare them with `traffic_input_bytes`, which excludes
the unobserved first interval. They include any other device traffic
between the observations and do not measure internal media writes.

The [occupancy table](evidence/s6-full-v9/occupancy.csv) uses the same
accounting for the fill alone. Each interval belongs to the five
percentage point range containing its starting live-byte count.
`from_bytes` and `to_bytes` are the actual boundaries. An interval
crossing 90% stays in the lower range, so the next range starts less
than 32 GiB above 90%. Each sector delta is counted once, including
the first interval in every range after the first. These rates include
sync and describe a growing file. They cannot establish sustained
overwrite performance at a fixed occupancy.

The reference digest was computed before the physical readback by a
second implementation that regenerates data one MiB at a time. The
first original sample overlaps the rewritten prefix, leaving 1,279
distinct groups and 10,729,029,632 bytes. The random phase touches
226,642 distinct pages. The verifier requires this selection, digest,
both unmount reports, balanced staging, matching callback totals,
unchanged drive error counts and a successful service exit for a
completed run. The reference can be computed on any host.

```sh
python3 benchmarks/hc620/s6full_report.py --reference
```

For an in-progress capture, `--partial` permits a consistent prefix,
including work after the last closed callback window. The verifier
prints its status on stderr. `--csv` lists synchronized intervals.
`--summary` lists the phase totals. `--occupancy` groups fill intervals
by initial occupancy.
`--windows` lists closed windows with the phases belonging to the
same slowest write and sync. A partial run does not establish
recovery of the filled array.
