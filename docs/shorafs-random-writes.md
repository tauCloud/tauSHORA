# Logged random overwrites

## Hardware cross-check

Supplied 300 s run before [grouping](rfcs/0052-shorafs-grouped-installation.md).
Four HM-SMR drives, RAID10, 64 KiB units, 4 GiB file log on Optane,
32 GiB dense file, direct 4 KiB random overwrites at depth 32.

| Mount | Client writes/s | Writes, reads/s per HDD | Write, read MB/s per HDD |
|---|---:|---:|---:|
| Logged | 3,150 | 63, 66 | 33, 33 |
| Staged | 1,630 | 66, 32 | 28, 24 |
| Zoned XFS with external metadata | 5,530 | 47, 0 | 12, 0 |

2,220 installed pages every 780 ms gives 2,846/s. Clients finish
2,457 per turn. Without supersession or faster turns this difference
would add 356 MiB of backlog. Diskstats gives 49 writes and 51 reads
per HDD per turn, 25.74 MB each way. This is 2.83 pages per installed
page or 2.56 per admission, including 0.5 payload. At 200 MiB/s
transfer takes 245 ms, leaving 535 ms.

Compare 11 full 2,220-page turns ending between 60,000 and 85,000
in the trace below. This matches approximate amplification. Hardware
cuts and tree shape are unknown. The model writes 24.89 and reads
24.95 MB per member in 393 ms. Its 26.7 writes and 28.6 reads give
68 and 73 calls/s and 63 MB/s each way. Two corrections matter.

* The virtual clock overlaps ascending member calls. The original
  worker waited for four seeks back to preparation and, on ten turns,
  four to the tail after pack verification. Add three extra services
  each, 30.4 and 28.3 ms on average.
* Linux splits and merges requests. At the observed 524 and 500 kB
  per completion expect 47.5 writes and 49.9 reads. Charge another
  4.2 ms for those commands. Reducing 250 to 200 MiB/s adds
  47.5 ms. Both adjustments are sensitivities.

That gives **504 ms of old member work**. Transfers take 238 ms,
positioning 146 ms, flushes 42 ms, CLOSE 8 ms and command overhead
10 ms. Waiting for peers including their seeks adds 59 ms.
The **276 ms residual** includes
host work, log waits and model error. That is 124 µs/page against
119 µs/page of worker CPU in the smaller dispatch case. Diskstats
cannot isolate actual seek latency, cache hits or idle time.

## Admission

Above 50% pressure, WRITE callbacks reserve successive times on one
clock. Spacing is worker time per retired frame (10 µs–20 ms) times
`(min(pressure - 50, 35) / 35)^3`, capped at 10 ms. A turn of 512+
frames resets the estimate. Smaller turns have weight ¼. Waiting
releases the guard. Reads and barriers bypass pacing. At 85% the
example gives 351 µs spacing, 11.2 ms per 32 admissions. At 3,150/s
full depth implies 10.2 ms **mean** latency. This is consistent
with the reported median. A credit refusal can cost whole turns.

Pressure takes the maximum of ring bytes, frames including copies,
append pages after reserves and file slots. 1.2 GiB of distinct
pages costs 1.35 GiB of frames, 34% of the ring before slack. Even
an empty trace arena funds only floor(393,216 × 24 / 25) = 377,487
rewrites. 85% is at most 320,864 pages (1.22 GiB). Slot pressure
alone could explain throttling. The supplied run lacked credit counters.
Depth one absorption (10,700/s) and O_DSYNC (1,930/s against 245/s
on XFS) do not measure sustained retirement.

## Member service

Use the [fragmented trace](shorafs-logged.md#fragmented-overwrites).
The producer refills to 32,768 distinct pages and syncs before each
step. No pacing, replacements or intervening attribute records.
The clock excludes CPU and log I/O. CSV counts member zero and step
log reads. Whole-run leg totals go to stderr.

```sh
bin=bld/linux/x86_64/release
"$bin/shora_fs_log_stalls" trace 2220 110592 > short.csv
"$bin/shora_fs_log_stalls" trace 2560 655360 > ordinary.csv
"$bin/shora_fs_log_stalls" trace 16384 655360 > grouped.csv
python3 benchmarks/shorafs-random-writes.py short.csv 2220 60000 85000
python3 benchmarks/shorafs-random-writes.py ordinary.csv 2560 393216 589824
python3 benchmarks/shorafs-random-writes.py grouped.csv 16384 393216 589824
```

Full turns with 393,216 < through ≤ 589,824. Per HDD, 250 MiB/s,
10 ms per discontinuity, 100 µs per adapter call, 14 ms per flush,
8.33 ms per CLOSE. Decimal MB. Each phase waits for the last member.

| Work per drive | 2,560 pages | 16,384 pages |
|---|---:|---:|
| Turns | 76 | 12 |
| Payload MB written | 5.24 | 33.55 |
| Extent / proof / inode leaves | 7,875 / 247 / 1 | 28,550 / 339 / 1 |
| File inner / moved | 620 / 3.5 | 628 / 1.6 |
| Native checksum / map | 6 / 2 | 12 / 2 |
| Index pages per page | 3.419 | 1.802 |
| MB written / read | 41.11 / 41.11 | 154.54 / 154.53 |
| Writes / reads | 40.7 / 41.7 | 122.9 / 135.9 |

Attribute mixed leaves once by first changed kind in inode, extent,
proof order. Proof counts are lower bounds. AVL links share extent
slots. Native map and checksum cost 0.00313 and 0.00085 page/page.

| Sequential phases, ms per turn | 2,560 | 16,384 | Head moves |
|---|---:|---:|---:|
| Zone reports before append | <0.01 | 0.02 | 0 |
| Append mirrored data, close band | 28.83 | 136.32 | 0 |
| Invalidate bank, flush, prepare, write indexes, flush | 208.90 | 541.69 | 4 |
| Compare every index and preparation | 180.58 | 513.38 | 4 |
| Write, flush and compare certificate | 34.43 | 34.43 | 2 |
| Check pointers and read sealed pack | 30.30 | 139.60 | 1 |
| Total after parallel reads | 483.04 | 1,365.44 | 11 |

One or two data writes, three or sixteen pack reads up to 2 MiB.
Invalidate 4 KiB, prepare 8 KiB, certify 4 KiB. Read back the last
two records. Sorted auxiliary runs up to 1 MiB take 36.7 and 117.9
calls each way. The 4.0 and 5.1 zone reports include one redundant
report per write run (0.1 and 0.2 ms). Linux tracks submitted
pointers. Payload and metadata share a flush domain. All selected
turns end on full stripes. Pack reads leave heads at the next append
unless the zone changes. RAID5/6 encode parity and check all shards.

## Dispatch and log

32 libfuse dispatch workers, four file members, 131,072 metadata
pages, one 4 GiB log and a dense 512 MiB base. Hold the first member
flush, scatter 40,960 pages at depth 32 and sync, release, scatter
another 40,960 and sync. Cap the ordinary run at 2,560. Temporary
steady and thread CPU clocks plus dispatch cost and leg traces.
Means in ms before changes, last 14 full ordinary and all four full
grouped turns. CPU excludes helpers. Wall includes shared storage
and scheduling. The smaller file shares more paths. Do not add
these times to the HDD table.

| Installer | 2,560 wall / CPU | 16,384 wall / CPU |
|---|---:|---:|
| Select prefix under guard | 1.5 / 1.1 | 6.6 / 3.7 |
| Commit pending end if needed | 0 / 0 | 519 / 0.4 |
| Freeze cut, switch reader, reset, choose pages | 6 / 3 | 30 / 18 |
| Scan log, replay and filter | 159 / 25 | 225 / 96 |
| Pack images and plan placement | 13 / 7 | 107 / 64 |
| Edit extent tree and proofs | 201 / 102 | 246 / 179 |
| Check fit, seal ticket and prepare edit | 16 / 4 | 1,143 / 21 |
| Publish edit including append | 65 / 26 | 383 / 139 |
| Capture, encode, write, flush, compare and certify | 2,223 / 37 | 9,484 / 73 |
| Account and check changed pairs | 18 / 7 | 102 / 22 |
| Check published paths and point mappings | 113 / 50 | 186 / 117 |
| Verify pack and tail | 33 / 16 | 149 / 95 |
| Refresh credits, reacquire guard | 4 / 2 | 650 / 20 |
| Rebase live state, retire prefix in slices | 124 / 22 | 742 / 110 |
| Commit racing writes | 0 / 0 | 1,146 / 9 |
| Release floor on log | 2,314 / 2 | 1,677 / 3 |
| Total to release | 5,291 / 306 | 16,797 / 969 |

Next selection followed release by 1.21 and 1.06 ms on average.
Capture / encode took 12 / 8 and 15 / 18 ms inside publication with
inline roots. Fit includes waiting for the guard. The root switch
took 0.02 and 0.63 ms. Replay, edits and member I/O run off-lock
with a pinned reader. Retirement yields every 128 entries. Pending
commits and both floor writes can block requests under the guard.
File body flush medians were 652 and 446 ms.

WRITE queues fairly, takes the mutex, passes pacing and credit gates,
reserves space, encodes a frame and updates the overlay. Reply can
precede commit. Sync admits a queued cohort and commits through its cut.

| Foreground during installation | 2,560 | 16,384 |
|---|---:|---:|
| WRITE reply median / p99 ms | 1.48 / 2,066 | 1.37 / 72 |
| Packet CPU median µs, held / running | 19 / 23 | 19 / 27 |
| Queue and mutex median µs / p99 ms | 0.94 / 1,949 | 14.5 / 70 |
| Subsequent gate median / p99 µs | 0.57 / 555 | 0.74 / 17 |

Normalize whole 196,608-page traces to one turn. Single leg,
512-byte alignment, 4,608-byte frames, 128 KiB body writes at most,
8 MiB segments and 16 MiB groups. Charge 2 GiB/s, 5 µs per call,
50 µs per barrier including FUA, no seek.

| Log work | 2,560 | 16,384 |
|---|---:|---:|
| Commit body writes / flushes / head writes | 95.1 / 0.98 / 1.95 | 607.8 / 5 / 10 |
| Commit MB written / read, read calls | 11.81 / 11.82, 99 | 75.56 / 75.64, 628 |
| Producer service ms | 12.13 | 77.41 |
| Installer scan MB / calls, full turns | 11.81 / 7.6 | 75.56 / 38.1 |
| Scan service ms | 5.54 | 35.38 |
| Floor service ms | 0.14 | 0.14 |

Compare both old heads, flush and compare any new body, then write
two durable 512-byte sectors in order, comparing each 4 KiB slot.
Floor alone takes four reads and two writes. Replay checks each leg
and applies the first. File cache can hide reads from diskstats.
3,150 frames/s need 14.5 MB/s in about 113 full body calls/s,
consistent with 15 MB/s and 130 physical writes/s.

## Changes in order

Grouping already cuts member service for 16,384 pages from 3,091
to 1,365 ms. About 828 ms saved in index transfer, 864 in seeks,
flushes and closes, the rest commands. Two changes retain that cut.

1. Compare preparations concurrently across independent members.
   Do the same for the final tail check. Join each phase. Shared
   adapters stay serial. An 8 KiB preparation costs 40.53 → 10.13 ms.
   Aligned turns cost 513.44 → 483.04 and 1,395.83 → 1,365.44 ms
   (4,986 → 5,300 and 11,738 → 11,999 pages/s). Tail overlap saves
   another 28.3 ms averaged over calibration. These are corrected
   model deltas. The virtual clock already assumed parallelism.
2. Reuse authenticated leaves within a walk. Private edits take
   precedence. Start fresh at the published root. Weak references
   expire on eviction. The shortcut disables beyond the cache budget.
   Keep all slot, path and placement checks. Verification probes
   (hits plus page reads) fell from 496,131 to 195,798 and from
   2,155,341 to 707,206. Identical member counts and bytes.

32 GiB traces with both variants sharing one core, both scan limits
zero in the control. Thread CPU ms including sparse media emulation,
38 and six full turns ending after 98,304 through 196,608.

| Stage | 2,560 before → after | 16,384 before → after |
|---|---:|---:|
| Tree build | 303 → 280 | 723 → 715 |
| Published checks | 224 → 174 | 460 → 403 |
| Entire simulated turn | 951 → 867 | 2,225 → 2,200 |

Grouped total CPU changed too little to distinguish from variation.
Dispatch published checks took 57 → 49 and 138 → 98 ms of worker CPU.
Whole worker CPU was 306 → 321 and 969 → 791 ms. Ordinary runs had
different turn counts. Grouped member publication varied from 9.48
to 2.38 s and client p99 rose from 72 to 913 ms. No mounted speedup
can be inferred.

## Limits and overlap

Savings below are individual upper bounds in ms per full turn.
Member times use the late trace, log times the single leg, CPU the
dispatch run. Ranked by grouped savings. Bounds overlap.

| Change or ideal overlap | 2,560 | 16,384 | Constraint |
|---|---:|---:|---|
| Remove file index transfers both ways | 273 | 923 | Requires a different representation |
| Remove pre-certificate comparisons | 181 | 513 | Required |
| Halve index replica traffic | 137 | 462 | Requires a different recovery protocol |
| Remove all head moves and flushes | 152 | 152 | Three ordering barriers remain |
| Remove sealed data pass | 30 | 140 | Required for inline images |
| Hide published-path CPU under pack reads | 30 | 138 | Both must finish before release |
| Prefetch next replay, parse and filter | 31 | 132 | Pin committed input and recheck selection |
| Hide rebase and retirement CPU | 22 | 110 | Live overlay must switch under guard |
| Overlap CRC and decode with later reads | 16 | 95 | Needs a second buffer, first read still serial |
| Overlap producer with installation | 12 | 77 | Already possible except at cut and release |
| Prepare next selection and pack in RAM | 8 | 67 | Current cut may change credits and placement |
| Inline the root and use FUA | ≈40 | ≈40 | Full map does not fit the certificate |
| Overlap index capture with data submission | 12 | 15 | Freeze checksums and pointers first |
| Leave band open until the next turn | 8.3 | 7.6 | Costs an open zone and changes close policy |
| Remove delay before next selection | 1.2 | 1.1 | Includes destruction and scheduling |
| Combine pending commit and floor heads | 0.14 | 0.14 | Only if pending, needs recovery proof |
| Disable pacing at steady state | 0 | 0 | Fills remaining credits sooner |
| Place next pack during verification | 0 | 0 | Recovery checks exact end pointer |

Inlining saves two seeks, the invalidation flush and the difference
between durable write and FUA. The [contract](durability.md#bound-log-verification)
requires every new auxiliary copy compared before certification and
all preparations and certificates checked. A complete mirror pair
could survive the RAID10 loss envelope. Two copies on different
pairs can both be lost. Assembly, audit, repair and detach currently
expect the index on all members.

Both mirrors already stream forward together. Check shard CRCs,
decode stripes and verify the pack CRC including padding. Compare
all tail copies before certification and check again after sealed
data. New inline writes and unrelated log syncs can proceed with
the old floor. The next pack cannot append. Recovery with a lagging
floor checks a single certified range ending at the write pointer.
Even reserved direct appends wait in RAM for both floor updates.
Deferring across checkpoints would lose that check. A larger
single cut shares seeks, flushes and ancestors without deferral.

At 250 MiB/s the present byte counts alone cap service at 8,162
and 13,896 pages/s. Data alone allows 64,000 with read-back or
128,000 write-only. Including positioning and commands gives 5,300
and 11,999, close to RFC 0052's 5,339 and 12,033. With the slower
stream and request splitting above, 569 and 1,695 ms give 4,497 and
9,668 before host work.

## Measuring a mount

Use the matching v3 control client. On a logged mount take
`shorafs cache stats FILE` snapshots before and after the interval.
The daemon prints the same log fields at unmount. Subtract cumulative
counters. Divide stage deltas by completed turns for a time budget.

* `log_turns`, `log_turn_ns`, `log_worker_cpu_ns` cover completed
  background steps from budgeting through guard reacquisition.
  CPU is the worker thread alone. `log_turn_sizes` counts steps by
  inclusive upper bound in appended pages. Zero includes commit-only
  and maintenance steps. Interrupted trials without a completed step
  and exclusive drains do not enter these totals.
* `log_stages` gives count and wall ns per span. A step can select
  twice, visit several trees or try a shorter ticket. Its spans sum
  to wall time. `log_gaps` and `log_gap_ns` count end to next start,
  including idle time. No leading or trailing idle interval.
* `log_pacing_ns` and `log_refused_ns` sum callback waits through
  guard reacquisition, including retries for direct appends. Counts
  end in `_waits`. Waiters overlap each other and the worker.
* `log_min_free_*` and `log_peak_*_percent` are lifetime extrema for
  `ring_bytes`, `frames`, `append_pages` and `slots`. They use pacing's
  reserves and denominators at open, admission and credit refresh.
  Compare the percentages. The underlying capacities can change.

`freeze` includes reader setup and choosing images. `seal` includes
the guard wait. `append` includes native edit submission. Split the
checkpoint using its existing wall samples. `index_build` retains
capture, encoding, dispatch overhead and finalization. `flush` covers
the data barrier including band close and the shared index barrier.
Invalidation and certificate include their own durable writes.
Certificate also covers checking the preparation and certificate.
For short synchronous commits, members can flush while peers write.
Attribute write, flush and compare along the longest member lane.
Queued commits have distinct wall intervals. `paths` includes pair
checks and reading back [slot deltas](rfcs/0053-shorafs-slot-deltas.md).
`fold` covers one slice of an index fold. `refresh` includes returning to the guard. `commit_after`
covers racing requests before `floor`. `cleanup` includes reader release.

`shora_fs_log_stalls counters`, seven release runs, median thread CPU.
Two million admissions with four credit updates and both pairs of
wait clocks cost 65.8 ns each. A paced write actually reuses the
start clock. 100,000 turns with both CPU samples, 22 wall spans and
aggregation cost 745 ns each. At 2,560 pages that is **0.35%** of
the 19 µs foreground CPU sample even charging both waits every time.
This isolates counter operations. It excludes reporting, cache
contention and copying the existing native statistics once per edit.

## File arena for a log

`shora fs log-bind` reports the current `metadata_pages`, `live_slots`,
`log_overwrites` and `recommended_metadata_pages`. A short arena gets
a hint. Bind still succeeds. A log size alone cannot determine a
volume default. For Format 3 distinct aligned overwrites use

```
F = min(1,048,576, (segments - 1) × floor((segment_bytes - 4096) / (4096 + log_block)))
arena pages = ceil((live slots + 25 × F + growth slots) / 24) + extra arena pages
```

The hint uses the audited live base and zero for the two future
terms. Add fragmentation and namespace growth separately. A second
tree for folding would add its own arena term. Discount one partial
floor, skip each segment header and use the smaller leg. Pressure
crosses 50 at 51% of capacity. Funding only 51% of F in slots
would move the slot trigger to about 26% of F.

* With 8 MiB segments, allow about 242,534 pages per GiB of log at
  512-byte alignment or 136,400 at 4 KiB, up to the frame limit.
  A 4 GiB leg has 511 segments after the heads. F is 927,690 or
  521,730 respectively. The exact log terms are 966,344 or 543,469
  pages rounded up.
* A dense aligned 8 MiB extent uses one mapping plus eleven slots
  for the 127 intermediate 64 KiB checksums, twelve per slot. Allow
  65,536 arena pages per TiB plus inodes and names. All singleton
  mappings take 11,184,811 pages per TiB. The arena limit is
  16,777,216 pages.
* The 32 GiB base had 49,154 live slots. Minimum **968,392 pages**
  at 512 bytes or 545,517 at 4 KiB. The **1,048,576** test arena
  funds the 512-byte ring up to 1,973,574 live slots. Allow 1,315,870
  pages for a fully fragmented 32 GiB file with the same inode cost.
  Append space and individual edit fit still limit installation.

```sh
bin=bld/linux/x86_64/release
for pages in 393216 1048576
do
    "$bin/shora_fs_log_stalls" credits "$pages" 655360 > "$pages.csv"
    python3 benchmarks/shorafs-random-writes.py "$pages.csv" 16384 393216 589824
    python3 benchmarks/shorafs-random-writes.py "$pages.csv" 16384 0 655360
    "$bin/shora_fs_log_stalls" queue "$pages" 65536
    "$bin/shora_fs_log_stalls" queue "$pages" 131072
done
```

Same distinct prefix as the member trace. Stop installation, record
the first pressure above 50%, fill to 85% and reopen. Refill to 85%
before each of 40 full turns. Host open times are single sparse
session opens. Heap is glibc allocated bytes released at destruction,
excluding simulated media. Member clocks exclude CPU and the log.

| Measure | 393,216 pages | 1,048,576 pages |
|---|---:|---:|
| Arena GiB per member | 1.5 | 4 |
| First paced backlog, pages | 191,516 | 473,122 |
| Seconds at 10,000/s, no retirement | 19.15 | 47.31 |
| Pages at 85% | 319,194 | 788,537 |
| Clean / dirty heap MiB | 134.0 / 281.6 | 134.1 / 498.6 |
| Clean / dirty open ms | 93 / 2,591 | 96 / 7,593 |
| Dirty log read MiB | 1,403.8 | 3,468.0 |
| Late 12 turns, pages/s | 11,999 | 12,000 |
| Longest of 40 turns, ms | 1,483.084 | 1,482.866 |
| Max 32 pacing intervals at 85%, ms | 2.897 | 2.896 |

The HC620 model has 131 GiB conventional per member. Including
the native 14.10 GiB, metadata ends at 15.60 or 18.10 GiB.
Both opens read 37.48 MiB across four HDDs. Clean and dirty member
time was 379 and 389 ms for either arena. The longer suffix costs
memory and replay time. A deeper queue also takes longer to drain.

With steady retirement R below 10,000/s, divide the trigger by
10,000 − R for a fixed base and no replacements. At 3,150/s that
gives 28.0 and 69.1 s. The late member model alone can keep up at
10,000/s. Its slower stream sensitivity gives 9,668/s for both.
Pacing intervals use the last full turn per frame. They exclude
startup, wake latency, guard and log waits. No turn required a
shorter ticket.

The `queue` test reopens at 85% with real pacing, 32 writers,
random replacements, timed members and a timed log. Each run
includes startup and ends without draining. First pair sequential,
second pair concurrent on a shared host. Smaller → larger arena.

| Writes | Installs | Writes/s | Max write ms | Worker CPU s | Retirement wall s |
|---:|---:|---:|---:|---:|---:|
| 65,536 | 5 | 6,207 → 5,319 | 165 → 250 | 4.30 → 5.04 | 0.53 → 1.04 |
| 131,072 | 12 | 2,105 → 2,218 | 300 → 441 | 19.44 → 20.10 | 9.88 → 11.16 |

In the first pair the smaller arena peaked at 86% slots and 34%
frames. The larger reached 78% slots and 85% frames. No credit
retries in any run. Stage sums matched turn wall exactly in all
four reports. Retirement erases individual dirty pages from larger
trees and yields the guard every 128 entries. The clocks include
contention. They cannot attribute a particular slow write.

**Both threaded maxima got worse.** Member service was flat.
These short runs give no reliable throughput gain or tail bound.
Use the larger arena for burst capacity and check retirement on
hardware before changing defaults.

## Checks

Run `shora_tests "write log shared turns"` for live slot sizing,
refused appends and a single mixed turn with a 2% stage sum tolerance.
Run `python3 tests/integration/shorafs-log-dispatch.py BINDIR --case segment`
for live waits at both log alignments. Each saw two refused waits.
With `--case pressure` the 2,560-page fill hit zero free append pages
and 100% append pressure. The scatter test below checks live and
shutdown counters including the size distribution and stage sum.

Run `shora_tests "write log large turns"` for path costs, concurrent
preparation and tail reads and failed reads before and after
certification. Both failures must fence the writer without a log
head write. Run `shora_tests "write log large cuts RAID10"` and the
RAID5 and RAID6 filters separately. All 10,624 simulated recovery
images passed. The dispatch group, overlap and six daemon-kill
checks passed on disposable file members.

```sh
bin=bld/linux/x86_64/release
python3 tests/integration/shorafs-random-writes.py "$bin"
python3 tests/integration/shorafs-random-writes.py "$bin" --mounted
```

Both scatter 65,536 distinct pages at depth 32 on disposable file
members, sync, drain, check all 512 MiB after reopen and detach.
Dispatch with counters passed in 10 and 13 batches. On shared
storage sync took 77.13 and 92.31 s from start, drain 85.41 and
104.26 s. Allow 300 s for this fixture's offline checks. No mounted,
physical power-cut or new HDD results here.
