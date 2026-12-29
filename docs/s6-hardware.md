# S6-D · Four-drive HC620 test protocol

The hardware campaign started on December 26, 2026 UTC with the binaries
from `66b758c`. The [matrix](s6-method.md) defines 60 independently
prepared and verified groups. A complete archive needs 336 timed jobs.
Completion, historical performance targets and media qualification have
separate acceptance criteria.

## Archived results

The campaign finished on December 26 at 21:18 UTC. All 60 groups
passed reverse assembly and readback. All 336 timed jobs count toward
112 three-run cells. Against S1.5, T1 met both performance criteria
in 5 of 24 cells. T1 was faster than HDD-only shoraFS in 16 cells and
improved both rate and P99 in 9. The two native filesystem controls
each passed all eight sequential rate comparisons.

The [RAID10 diagnostic](s6-hc620-paths.md) measured member CLOSE
inside write callbacks and counted guard acquisitions during each
wait. It also checked a sample of each file after cache removal.
This was one 4 GiB pass per configuration, with path timers enabled.

The 32 GiB protocol here and the [full-drive run](s6-full-v9.md)
use different geometries, conditioning and sample sizes. Do not pool
their observations.

The [progress table](evidence/s6-hc620/report.md) identifies the current
coverage. See [measured jobs](evidence/s6-hc620/jobs.csv) for each
repetition, [reverse assembly](evidence/s6-hc620/cold.csv) for cold
readback and [excluded tails](evidence/s6-hc620/progress.csv) for
incomplete attempts. The [historical comparison](evidence/s6-hc620/comparison.zh-CN.md)
requires three verified repetitions per cell. The [traffic analysis](evidence/s6-hc620/traffic.zh-CN.md)
and [latency phases](evidence/s6-hc620/tails.zh-CN.md) also report
single verified runs. [SHA256SUMS](evidence/s6-hc620/SHA256SUMS)
covers the public data and generated reports. In the [RAID10
random-read case study](s6-read-profile.zh-CN.md), the common fio seed
can put previously packed pages near each other on disk. Queue depth
and locality change together. Compare repeat-read cache hits separately.

## Hardware and software

| Component | Configuration |
|---|---|
| Test environment | QEMU guest on the NAS with access to the four physical host-managed drives and one Optane device. Linux 7.3.4+deb13-amd64, 16 logical CPUs, Xeon E5-2683 v4 reported at 2.10 GHz, 32,864,284 KiB visible memory |
| Members | Four SAS HSH721414AL42M0, A10B, 4 KiB sectors, mq-deadline, WCE on throughout |
| Per drive | 52,156 zones of 256 MiB each, 524 conventional then 51,632 sequential, 128 open and no separate hardware active-zone cap |
| External storage | Intel SSDPEL1K375GA, 8 GiB length-limited scratch mapping at a 1 GiB offset, 4 KiB sectors, direct loop I/O, temporary ext4 filesystem |
| Tools | fio 3.39, xfsprogs 7.2.0 with zoned realtime support, btrfs-progs 6.14 |
| Native | v9, 64 KiB stripe units, four spare bands, certified limit of 51,628 logical zones, 130 logical zones assigned to data |

The guest uses real drive service times. Keep the earlier file-backed
QEMU rehearsals and sparse full-geometry simulations in separate tables.
The 130 data zones reserve 32.5 GiB of sequential capacity per drive.
XFS reserves another 22 zones per drive for the conventional metadata
volume. Historical dm-zoned controls had a 40 GiB budget per member.
The test volumes do not exercise the full-drive capacity limit.

| Layout | Address span per logical zone | Usable per zone | Data volume capacity | Zones touched by the raw 32 GiB pass |
|---|---:|---:|---:|---:|
| RAID0 | 1 GiB | 1 GiB | 130 GiB | 32 |
| RAID10 | 512 MiB | 512 MiB | 65 GiB | 64 |
| RAID5 | 1 GiB | 768 MiB | 97.5 GiB | 43 |
| RAID6 | 512 MiB | 512 MiB | 65 GiB | 64 |

## Preparation and ordering

Before each group the lab checks the member identities, protected
labels, previous array identity and sequence, write counters, error
and timeout counts, WCE, holders and geometry. All four exclusive
opens and full zone reports must succeed before any reset. The site
runner preserves the two 4 KiB member labels, clears the rest of the
first 16 GiB of conventional space and resets used sequential zones.
It creates fresh volumes, then inspects layout, metadata fit, spares,
volume capacities, outstanding work and redundancy. A namespace isolates
the lab mounts. The service uses a pinned manifest. The site-specific
identifiers and privileged launcher stay private.

| Repetition | Layout order | Stack order for each layout |
|---|---|---|
| 1 | 10, 5, 6, 0 | raw, XFS, Btrfs, T1, HDD |
| 2 | 6, 0, 10, 5 | HDD, T1, Btrfs, XFS, raw |
| 3 | 5, 10, 0, 6 | XFS, T1, raw, HDD, Btrfs |

Each group starts with a separate 32 GiB sequential pass with final
sync. Reset the dedicated logical raw range or truncate and sync the
regular file. On shoraFS collect dead zones until both live and written
bytes reach zero. On the other filesystems sync the mount. Check free
space and wait for an idle sample of member and SSD traffic before
starting measurement. Keep the export open throughout. One pass and
an idle sample do not demonstrate stable writeback, full caches or
sustained reclamation at 95% occupancy.

The measured [job order](s6-method.md#job-order) is fixed. Both random
write jobs receive an additional timed `fdatasync` after the fio process
exits, before the next job or verification. Include its physical traffic
in the interval counters. This differs from the historical comparisons
and can change the following random read's cache state.

## Stack configuration

* Raw, zoned XFS and zoned Btrfs use the lab ublk transport. Check
  reported capacities and write pointers for raw. XFS uses a paired
  512 MiB metadata device backed by the same HDD array. Check the
  realtime flag on the payload. Btrfs requires DUP metadata and system
  profiles. Both filesystems mount with `noatime,nodev,nosuid,noexec`.
  Neither uses an external cache.
* The [lab backend](../apps/lab/native_backend.hpp) gives RAID10 a
  1 GiB verified stripe cache and a 256 MiB read-ahead in-flight
  allowance. Other lab layouts and both shoraFS variants use 64 MiB
  for each of those limits. The RAID read-ahead window is capped at
  8 MiB. A cache budget is a ceiling. Compare measured high-water RSS
  for the serving process separately from kernel memory.
* The campaign uses the lab's original limit of **64 decoded checksum
  pages**. The later [native index cache experiment](native-random.md)
  explains the additional conventional-region reads on a 32 GiB
  working set. The lab now allows an explicit page budget. A run with
  a different setting requires a separate comparison.
* Both shoraFS groups mount Format 3 directly with four FUSE workers,
  pipelined writes, paced resets, a 16 MiB file cache and a 64 MiB
  [split-checksum cache](s6-split-cache.md). Allocate 393,216 metadata
  pages. Set [index cache limits](shorafs-v9-index-cache.md) of 65,536
  pages per tree. fio queue depth does not measure parallel execution
  under the filesystem lock. The separate [verified read
  experiment](s6-shorafs-v9-read.md) measures service and queue delays
  with simulated devices, including changes made after this campaign began.
* T1 adds a direct clean tier with [random admission](shorafs-tier-random.md),
  786,431 slots of 4 KiB payload and 512 MiB each for file and RAID
  staging. The clean tier has 6 GiB of record media, approximately
  3 GiB of payload and a file length of 6,442,459,136 bytes. That
  length includes two extra 4 KiB device headers. Each staging file
  is 536,879,104 bytes. HDD-only uses no external tier.
  Check tier activity, bypass counters, error counts, drain accounting
  and zero outstanding dirty data at shutdown. Record phase-specific
  eligible read hits separately from whole-mount query hits.

The first RAID10 T1 attempt stopped before mounting because the
operator's size check omitted the 8 KiB device header area. No fio
job ran for that attempt. Subsequent attempts use the corrected file
length with the same slot count and binaries. On newer builds,
`shora cache-file-plan 786431` reports all three clean cache sizes.

## Recovery and evidence

After measurement take 256 evenly spaced 4 KiB samples across the 32 GiB
payload, including the first and last pages. Raw samples skip RAID5
padding. Reassemble members in reverse order. Compare the sample digest
on the new raw export or remounted filesystem. For shoraFS close the
mount, remove all external cache files and use the [read-only
verifier](shorafs-verify.md) on the HDDs. It reads and checks every live
extent, computes a full tree digest and reproduces the earlier sample
digest. Only the **sample** has an independently retained pre-close
value. The whole-file digest is a cold-read result.

Inspect the final array and check device error counters before accepting
a group. Retain incomplete jobs for diagnostics only. Check each
historical rate and p99 target independently after three verified
repetitions. An orderly stop and reversed assembly cannot certify
power-loss behavior, physical transfer between hosts or hot removal.

### Import an operator log

Use the [offline capture tool](../benchmarks/hc620/s6capture.py) on
the data disk. Preserve each source log privately. Supply separate
attempts in chronological order. A text or gzip file can end with one
incomplete group. A later attempt may repeat that group. The importer
rejects a second attempt at an already verified group, missing interior
stages, changed geometry or options, mismatched samples and inconsistent
counters. Before redaction it also rejects request and member timing
fields, including zero counts, and nonzero scheduling options such as
`gc_audit_nodes` or `checkpoint_page_target`. Keep instrumented runs in
their own [path reports](s6-hc620-paths.md). The last incomplete line
of a live file is ignored.

```sh
python3 benchmarks/hc620/s6capture.py "$first" "$retry" --output preview
python3 benchmarks/hc620/s6report.py preview --layout raid10
python3 benchmarks/hc620/s6capture.py "$first" "$retry" --output final --final
python3 benchmarks/hc620/s6report.py final --final --output report.zh-CN.md
```

Omit the retry argument for a single run. Each output directory must be
new. The importer checks the original four-worker policy before
discarding private FUSE fields. Enabling read hints, stream joining,
alternative admission, deferred closes, tree editing or a larger append
window requires a separate experiment. The [archive outputs](s6-method.md#publish-and-replay) contain
verified groups only. When the raw job has phase statistics, preserve
`tails.csv` with the six original outputs. The additional `cold.csv` lists the conditioning
pass, sample and recovery evidence per accepted group. Only shoraFS has
a full tree digest, ordered-read plan and separate metadata and payload
timings. The `progress.csv` file records excluded tails and whether a
later successful retry superseded them. It carries no private run IDs.

### Check device traffic and recovery costs

The [supplementary report](../benchmarks/hc620/s6effects.py) reads the
public captures. It replays the ordinary report checks and requires
exactly one matching `cold.csv` row per verified group. Check sample
coverage, digest equality, elapsed times, index limits and staging
balance. The allocated index page count can exceed the resident cache
limit. The paper trail for the cold tree digest is the captured value.
Recomputing it requires the corresponding HDD data.

```sh
python3 benchmarks/hc620/s6effects.py preview
python3 benchmarks/hc620/s6effects.py final --final --output traffic.zh-CN.md
python3 benchmarks/hc620/s6effects.py final --final --check traffic.zh-CN.md
```

Before the third run the table shows each verified repetition separately.
Afterward it shows per-group medians and the highest serving-process
RSS. For each direction sum the requested QD1 and QD32 random jobs
within a group. The traffic ratio divides the directional HDD sector
delta in bytes by the measured fio bytes, including ramp and sync
traffic only in the numerator. Report each member's share of total
sectors across repetitions. This cannot measure device busy time.
Count jobs with a total latency maximum of at least one second and
separate post-sync calls meeting that threshold. The fio maximum does
not give the number of slow requests within a job. GC counters include
the initial reclamation after preconditioning.

### Attribute long requests

The [latency table](../benchmarks/hc620/s6tails.py) verifies per-job
samples and shows the largest maxima with fio submission, completion and
total latency. Sample counts may differ across the warmup boundary.
Means, P99s and maxima belong to their own populations. Adding the two
maxima cannot identify the slowest request. Completion includes time
spent waiting for the final event. It cannot locate a filesystem lock
or a drive queue without another trace. An I/O started during the 10 s
random ramp can outlast the 60 s measured interval. Check the maximum
against the whole fio process, including ramp. With one job the sum
of the sampled total latencies (mean times sample count) must cover
the maximum and cannot exceed queue depth times process duration.
The archive allows 1 ms of timing slack. The ≥2,000 ms percentage is
the bucket from fio, rounded by fio. Keep post-write `fdatasync` separate.

```sh
python3 benchmarks/hc620/s6tails.py preview
python3 benchmarks/hc620/s6tails.py final --final --output tails.zh-CN.md
python3 benchmarks/hc620/s6tails.py final --final --check tails.zh-CN.md
```

For shoraFS, also compare the post-job live and written bytes and high
and low IOPS samples. The random-read tier fills, eligible requests and
hits include ramp time. Filling a clean cache record does not count as
a cache hit. Older archives lacking phase data replay unchanged and the
table reports that the information is unavailable.

### Did all work stop during the slowest completion?

```sh
python3 benchmarks/hc620/s6tails.py docs/evidence/s6-hc620 --overlap-csv
```

The optional CSV covers verified jobs with phase counters. The submission
time of the operation with the longest completion interval is at most the
difference between the total and completion maxima. This bound works even
if they belong to different operations. A submission during ramp can be
missing from the measured submission histogram.

For one fio job, let `D` denote the queue depth, `N` the number of
observed total latencies, `W` the process duration plus 1 ms, and `C` the
longest completion interval. Assume at least `floor(N/2)` requests took
at least `T = total_p50 / 2`. This deliberately allows for histogram
rounding. Outside that interval the slots have at most `D × (W − C)`
milliseconds available in aggregate. At most `D` lifetimes can straddle
each endpoint. A conservative lower bound on other requests started and
completed inside the interval is therefore
`max(0, floor(N/2) − 2D − ceil(D × (W − C) / T))`. Zero is inconclusive.
The bound assumes the single-job queue limit and the stated median-bin
condition. It does not recover individual timestamps or prove that the
device made continuous progress throughout the interval.

In repetition one, six of eight shoraFS sequential reads had a maximum
total latency within 2.1 ms of the workload runtime. Their lower bounds
were 15,795–16,043 other completions. For example, RAID6 with T1 recorded
83,935.833 ms in the longest completion and at most 13.472 µs in that
operation's submission. The bound is 16,002 other completions. A stall
lasting that entire time across all requests is inconsistent with this
model. Shorter device pauses, starvation of one callback and delayed
completion delivery remain possible. The [timing windows](shorafs-request-stats.md)
can help separate these effects in a dedicated run.

Over all three repetitions, 103 of 336 jobs had a maximum total
latency of at least one second. Among the shoraFS jobs this happened
on **every** sequential read, QD32 random read and QD32 random write
(24 each), and on none of the sequential writes or QD1 jobs. The bound
above was positive for 22, 12 and 5 of the 24 jobs respectively. The
longest total delay was 116,476.079 ms on the second RAID6 HDD-only
sequential read. At least 16,133 other requests could be established
as starting and completing within its completion interval under those
assumptions. The original jobs did not capture individual FUSE waits.
