# Logged session write-back

[Simulator](../benchmarks/shorafs-logged.cpp) for
[RFC 0047](rfcs/0047-durable-write-back-log.md#budgeted-drain-stage-4-subset).
Enable `--benchmarks=y` in release mode and run `shora_fs_logged`.
The [CSV](evidence/shorafs-logged.csv) includes a baseline using the
same driver and write counters with the merged library at `d542c02`.
Budget 0 drains fully. Both builds also ran 12 and 64-page steps.

## Mounted worker latency

Build with `--benchmarks=y`. The [worker](../benchmarks/shorafs-log-stalls.cpp),
[stream](#timed-streams) and [read](shorafs-parallel-reads.md#timed-logged-reads)
drivers share [one model](../benchmarks/log-timing.hpp). Four RAID10
members have 256 MiB zones and 64 KiB stripe units. Each serializes
commands at 250 MiB/s with 10 ms seeks, 0.1 ms commands, 8.33 ms
rotations and zone management, and 14 ms flushes. A single log leg
uses 2 GiB/s, no seek, 5 µs commands and 50 µs barriers. The worker
runs on real threads without FUSE. Wall time includes host scheduling.

```
shora_fs_log_stalls first 4096 0 stop 4096 0
shora_fs_log_stalls random 32 4800 mixed 32 4800
shora_fs_log_stalls full 4096 4800 full-mixed 4096 4800
shora_fs_log_stalls random 4096 525000
```

Each workload starts with a private copy of the dense 32 GiB file.
`first` and `stop` reopen 1,331 MiB of distinct 4 KiB overwrites.
Start the requests or unmount at the first installation. A placed
page [keeps the old checksum interval](rfcs/0051-shorafs-proof-slices.md)
of its neighbours, so installation reads no old data. These runs
used up to 8,192 authenticated checksum pages and 65,536 file index
pages. Writable open replays while validating the last log leg.
All legs and anchors must pass before head repair. Mount took 116
member commands and read 2,794,049,536 log bytes.

Random jobs use 32 writers. Mixed jobs add a 1 MiB append 10 ms
after each previous append completes. The full cases reserve two
frames and four file slots for the two creates. With 512-byte log
alignment file slots run out first at 4 GiB. The older runs below
filled the ring. Unmount includes the worker join, final
sync and close. One run on a shared host. Times in ms are maxima
for requests, elapsed for shutdown.

| Workload | Random | Stream | Unmount | Random IOPS |
|---|---:|---:|---:|---:|
| 1,331 MiB dirty, first append | — | 2.5 | 40 | — |
| Stop during the installation | — | — | 41 | — |
| 32 MiB log, 4,800 writes | 85 | — | 391 | 1,978 |
| Same with 10 MiB appended | 148 | 735 | 595 | 1,107 |
| Full 4 GiB log, 4,800 writes | 531 | — | 164 | 1,569 |
| Same with 7 MiB appended | 680 | 755 | 553 | 993 |
| Empty 4 GiB log, 525,000 writes | 110 | — | 109 | 6,959 |

The first concurrent 4 MiB buffered write and fsync took 28.2 ms.
With a 64-page budget for backlogs with references, the full mixed
case reached 109 random IOPS and took 1,036 ms for one append. A turn
costs about the same seeks and flushes for 64 pages as for 1,024.

A stream behind such a backlog suffers most. Let 4 GiB of 1 MiB
appends at depth 16 follow random 4 KiB overwrites of a 1 GiB file:
`shora_fs_log_stream 4096 --realtime PAGES`.

| Random writes before | MiB/s | Longest append, ms | Installs |
|---|---:|---:|---:|
| 64 | 266 | 1,421 | 6 |
| 8,192 | 205 | 1,898 | 15 |
| 32,768 | 122 | 2,137 | 40 |

With 64-page turns the last case had not finished after 110 s
including setup. Each number is from one run.

The long run took 75.4 s and ended 82% occupied. It placed 95,172
pages in 99 installs with 1,200 member flushes and no data reads. The
log absorbed writes faster than the worker placed pages, so this rate
is not sustained. Before FIFO admission, 289 requests exceeded one
second with zero credit retries. The worst spent 3,792.49 of
3,792.62 ms in admission.

Before [proof slices](rfcs/0051-shorafs-proof-slices.md) a random
4 KiB replacement could split a different 64 KiB checksum interval on
every page. The full random run admitted 98.8 writes/s
with pacing and placed 170.5 pages/s. In 66 installs, 8,384 pages
cost 8,371 data read seeks and 804 member flushes including recovery.
Of 139.55 drive-seconds, 86.64 went to data reads and 11.34 to
flushes. These reads limited a turn to 128 pages.

Proof slices keep the old interval and need no data read. Two runs of
the full random case on the same shared host gave 1,845 and 1,874
writes/s, against 100 without slices. The worker placed about 2,030
pages/s instead of 192 with zero data reads instead of 23,000. The
slowest request took 526 ms instead of 718. The model charges the same
seek cost to both. This is not a measurement of real drives.

Run `python3 tests/integration/shorafs-log-dispatch.py BINDIR --case first`
to hold cold reads across first writes and sync. Use `--case dirty` for
a 1,331 MiB backlog, concurrent 1 MiB direct writes with fsync every
64 MiB and 4 KiB writes with fdatasync. The test requires stream
progress in every full second, kills the daemon and checks both synced
prefixes and the entire backlog on reopen. Add `--mounted` for kernel
writers. SIGKILL leaves the host page cache intact.

## Fragmented overwrites

Run `shora_fs_log_stalls trace 4096 1200128` for a dense 32 GiB
Format 3 file with 393,216 metadata pages, a single 4 GiB log and
512-byte log blocks. One producer keeps up to 32,768 overwrites
queued, commits the log, then forces a turn with the mounted budget.
MT19937 seed 12345 selects offsets without replacement. Zero payloads
keep simulated zones sparse. The model counts every transfer. It
excludes setup, CPU, the log, admission and foreground contention.

Each CSV row covers one retirement. Times in ns split member I/O at
the first data write, metadata write, comparison, certification and
pack read. Host ms measure the step separately. Bytes and reads are
for member zero, including lookup and verification. Attribute a mixed
file leaf once by changed slot in inode, extent, proof order. Count
unchanged copies separately. Native stripe checksums, zone maps,
tails and root writes have their own columns.

At `859df69` the first refusal came after 269,824 pages. The
62,844 keys fit the 65,536-key cap. Their radix paths exceeded
12,288 pages. The record cap fell from 2,560 to 2,304 and then
2,048. At that floor a failed trial halved the current budget only.
The last 600,064 pages took 586 turns of 1,024, with 578 refusals.
Those turns wrote 4.27 extent leaves, 0.07 proof leaves, 0.97 inner
pages and 0.005 native checksum pages per user page. Releases reuse
logical slots. There is no second tree of released mappings.

Keep a surviving piece in the old slot. Omit unchanged ancestors
from the edit, still walking them during verification. Copy occasional
resident leaves with their changing parents to clear free runs ahead
of the allocation cursor. These moves cost 0.022 pages per overwrite.
The [bounds](rfcs/0047-durable-write-back-log.md#edit-bounds) still
apply. The largest file capture used 10,086 pages. All 478 selections
fit, including 466 turns of 2,560.

Index counts include file and checksum pages. Bytes include data
and all metadata per retired 4 KiB page on member zero.

| Range | Edit | Pages/s | Index pages/page | Bytes written | Bytes read |
|---|---|---:|---:|---:|---:|
| All 1,200,128 | `859df69` | 605 | 4.55 | 20,687 | 20,912 |
| All 1,200,128 | Revised | 5,339 | 3.32 | 15,645 | 15,643 |
| 393,216 to 786,432 | `859df69` | 2,409 | 5.03 | 22,666 | 22,662 |
| 393,216 to 786,432 | Revised | 5,137 | 3.51 | 16,443 | 16,441 |
| Last 151,552 | `859df69` | 127 | 5.48 | 24,513 | 25,876 |
| Last 151,552 | Revised | 4,875 | 3.84 | 17,789 | 17,788 |

The middle range fits both clean caches. Near 907,000 writes the
old 65,536-page cache began missing paths. The file ended with
80,649 leaves, within the new 131,072-page limit including ancestors.
The longest revised turn took 723 ms of model time. These rates
depend on placement and cache residency. They exclude daemon shutdown.

The baseline recorded every turn before its final read classification
check failed. A fragmented checkpoint can displace the pack from the
model's last 64 writes. The CSV counts all commands regardless of
classification. The revised driver checks the order of data reads
directly on each member.

The trace also unions file radix addresses across adjacent turns in
the second half. This estimates sharing, excluding native indexes,
without simulating a larger transaction. The old turns give 5.31,
4.34, 3.47, 1.75 and 0.99 distinct pages per overwrite at 1,024,
3,072, 8,192, 32,768 and 65,536 pages. The 2,560 target rounds to
three old turns. Even 8,192 would average 28,457 file pages,
over twice the dirty budget and about 111 MiB per replica before
verification. Revised turns give 3.70, 2.99, 1.61 and 0.98 at mean
group sizes of 2,571, 7,713, 33,400 and 65,422. At `c6397cc` the
mounted pack held 16 MiB and the native ticket at most 32 MiB.
One checkpoint recorded one pack ending at the zone write pointer.

Keep the FIFO cut. Replay already sorts by inode and offset. Skipping
an older live image pins the floor or needs a durable forward copy.
An exact trial allows no copies. A conservative turn allows 16. The
installer builds and checks the edit off the request mutex. Retirement
still yields in slices of 128. Keep the full comparison before
certification. The log contains writes, but no independent copy of
the untouched siblings or the old proofs carried by a new leaf.

Moving all metadata off the members would save about 15.2 GiB of
writes per member here and nearly as much read-back. Counting only
append, pack verification and one 14 ms flush per turn gives about
35,000 pages/s before metadata service, log traffic or CPU. A single
log device would lose the independent copies needed for recovery.

The 3 GiB [rewrite model](#placement-behind-random-writes) improved
from 61.0 to 63.2 MiB/s behind 196,608 writes and from 30.0 to
32.8 behind 393,216. The longest writes fell from 1.08 to 1.02 s
and from 1.82 to 1.58 s. Independent sync took 217 µs in all four
runs. In four threaded `first` trials per build the median buffered
4 MiB write and sync rose from 33 to 44 ms. The maximum fell from
52 to 49 ms. Six `first` and `stop` shutdowns per build took at most
85 and 93 ms respectively. These trials start at the first pack.

Run `python3 tests/integration/shorafs-log-stream.py BINDIR --mib 32768 --rewrite 32768 --fragmented`
for 32 writers, concurrent O_DSYNC samples,
a full rewrite at depth 16, shutdown timing and a read-only remount.

### Grouped installation

[RFC 0052](rfcs/0052-shorafs-grouped-installation.md) keeps the
images through one larger checkpoint. Run the trace above at
`c6397cc` and `shora_fs_log_stalls trace 16384 1200128` at `ecd6fd1`.
The input, refill and member model are identical. Bytes include
data and metadata per user page on member zero.

| Budget | Turns | Pages/s | Index pages/page | Bytes written | Bytes read | Max ms |
|---:|---:|---:|---:|---:|---:|---:|
| 4,096 | 478 | 5,339 | 3.32 | 15,645 | 15,643 | 723 |
| 16,384 | 76 | 12,033 | 1.78 | 9,343 | 9,342 | 1,782 |

All 73 full groups fit. The largest edit had 209,800 keys.
Peak file plus checksum output was 41,795 pages. Writes per
member fell from 17.49 to 10.44 GiB. Modeled retirement rose
2.25× overall and from 4,974 to 9,976 pages/s over the last
593,920 pages. In the final 151,552 pages it rose from 4,875 to
9,062 pages/s with 3.84 and 2.53 index pages per overwrite.
The model excludes CPU, log service and contention. It does
not predict five-minute mounted IOPS.

After this trace we capped the extra pages by free overwrite credits.
The trace had at most 80,592 file leaves and 32,768 pending writes,
well below the slot limit. The cap needs 12,288 spare credits for
the full group.

For `shora_fs_log_stalls full 4096 32768` stop seeding at the same
slot limit on both builds. A 655,360-page arena left 11 slots and
300,511 frame credits after 627,179 writes. On a shared host the
32 writers completed 1,068 and 2,170 writes/s. Placement including
join rose from 1,171 to 2,653 pages/s. Shutdown took 588 and 268 ms.
Both missed the one-second request limit at 1,438 and 1,128 ms.
One run each. These short runs include host delays and start on a
dense base.

Each trace kept up to 128 MiB dirty. A 4 GiB leg has 511 segments
of 8 MiB. With 1,819 frames of 4,608 bytes per segment, the
1,200,128 images span 5,534,580,224 bytes including headers and
padding, excluding heads. Peak occupied space including the held
floor prefix was 152.11 MiB before (from the CSV cuts) and 148.17
MiB after. No redirect storage. Peak RSS from `time -v` was 7.05
and 8.05 GiB including the simulated media and trace tables.

For a RAM budget count objects separately from allocator overhead.
The same log allows 927,690 outstanding records, one 4 KiB buffer
per live image, a 16 MiB pending log group and a 16 MiB direct
queue. At 25 slots per distinct rewrite the 393,216-page arena
can fund at most 377,487 such images even before base allocations.
Keep the default 131,072 file and 8,192 checksum clean cache limits.
The [reference window](rfcs/0047-durable-write-back-log.md#large-writes)
charges up to 524,288 units including hidden versions. A one-span
MiB costs 12 units, including eight for its page CRC states.

One installer holds up to 64 MiB each of replay images and packed
data, up from 16 MiB. The native writeback budget stays at 256 MiB.
On four RAID10 members the 64 MiB ticket charges 128 MiB plus a
stripe. Bound the file overlay, staging copy, capture and serial
transfer copy each by 49,152 pages (192 MiB of page payload each,
previously 48 MiB). Allow up to 393,216 original extents per file
edit and 393,216 published keys, previously 65,536 each. Before
the exact fit check the [AVL bound](rfcs/0047-durable-write-back-log.md#edit-bounds)
allows 265 slot pairs per image plus two per frame and the root.
A trial spans at most 16,384 pages and 32,768 frames including attributes. Rejected edits are discarded
before retry. Namespace, allocation tables and normal cache costs
still depend on the configured volume.

`shora_fs_log_stalls group-stop 4096 0` stops at file metadata I/O
after the short startup turn. One run with 1,331 MiB initially dirty
took 37 ms to join and close. After dropping volatile media a cold
read-only open on the sparse simulator took 3.64 s for 1,327 MiB
still dirty. This excludes FUSE, process teardown and device delay
on reopen. A writable restart can also need pack verification and
a remap. Device stalls and queued dependencies can extend both times.

For `shora_fs_log_stream 3072 --model N --rewrite` the maximum
waits stayed at 1,018 and 1,582 ms behind 196,608 and 393,216
writes. Independent sync took 217 µs. Throughput stayed at
63.24 MiB/s on the smaller backlog. On the larger one it went
from 32.81 to 32.72 MiB/s with 169 installs against 168 at
`c6397cc`. The model starts the stream before selecting the next
group.

The file-backed `--case dirty` appends to another file. On a shared
host both builds missed the one-write-per-second check. The longest
write took 2.02 s at `c6397cc` and 1.80 and 3.06 s with grouping.
After SIGKILL read-only startup through INIT took 4.94, 5.80 and
6.00 s respectively. Both synced prefixes and the entire 1,331 MiB
backlog verified in each run.

Run `python3 tests/integration/shorafs-log-stream.py BINDIR --mib 4096 --rewrite 4096 --group-stop`
for a mounted close with more than 16 MiB still dirty. Check grouping,
exit under one second and every page on read-only remount. Also run
bound repair, overwrite across a page boundary, drain, detach and
compare the whole file again through an ordinary mount.

### Sequential slot deltas

[RFC 0053](rfcs/0053-shorafs-slot-deltas.md) appends slot changes
to the replicated file index. Every edit uses the suffix once active.
An ordinary drain leaves it in place. A worker fold writes at most
16 MiB per slice and accepts direct writes behind each slice.

Run `shora_fs_log_mixes all` with benchmarks enabled. Compare the
same input at `ecd6fd1`, the first delta implementation (groups only)
and the writer before mixed groups. Start each mix on a dense 32 GiB
file with a second empty file, a 393,216-page arena and a 4 GiB log. Use
131,072 written pages including side writes, distinct random starts,
seed 12345 and a 32,768-page refill. Force placement and finish with
a drain. The last row creates 100,000 files with one page each.

| Workload | Grouped pages/s | Groups only | Before mixed groups | Grouped metadata | Groups only | Before mixed groups |
|---|---:|---:|---:|---:|---:|---:|
| 4 KiB | 24,883 | 27,675 | 31,045 | 0.452 | 0.297 | 0.203 |
| + 16 KiB create per 1,000 | 1,981 | 1,981 | 2,374 | 2.953 | 2.953 | 0.344 |
| + 64 KiB append per 1,000 | 6,389 | 6,389 | 9,428 | 1.853 | 1.853 | 0.278 |
| 8 KiB | 12,321 | 12,321 | 33,829 | 0.805 | 0.805 | 0.121 |
| 16 KiB | 14,176 | 14,176 | 35,583 | 0.473 | 0.473 | 0.075 |
| 4 KiB, one read per write | 94.2 | 94.2 | 162.1 | 5.847 | 5.847 | 0.203 |
| Small files | 774 | 774 | 774 | 0.220 | 0.220 | 0.220 |

Count written user pages/s and metadata pages written per user
page per member. Include foreground HDD reads and verification.
The read mix checks one new relatime record after every write.
Its 2,775 turns fell to eight. Creates interrupted group selection
and took 261 turns. The model excludes CPU, log service, contention
and GC. These short runs can finish before any capacity fold.

With mixed groups, rerun `shora_fs_log_mixes all 32768` against
`d5d9cd5`. The create mix went from 65 to two turns, 2,356 to
31,059 pages/s and 0.419 to 0.189 metadata pages per user page.
The append mix went from 14 to two turns, 8,907 to 31,102 pages/s
and 0.333 to 0.188. Plain 4, 8 and 16 KiB stayed at 31,049, 33,062
and 34,655 pages/s.

For `shora_fs_log_mixes files`, both the create count and the distinct
content inode list stopped at 128. Allowing 8,192 new links and charging
only pre-existing files against the latter bound gave 26 turns instead
of 782. Grouping create/write pairs within the ordinary frame cap cut
the final 1,696 pages from 14 turns to four. The result was 16 turns
in all, the largest carrying 8,192 pages. Throughput went from 774 to
22,133 pages/s and metadata from 0.220 to 0.104 pages per user page
per member. The namespace switch under the guard can now insert up
to 8,192 names. Retirement still yields every 128 records.

At `shora_fs_log_stalls trace 16384 1500000`, the writer folded
once, after 1,425,408 pages. The 23 slices took 3.67 modeled
seconds. Count them with the following pack in row 88 (4.19 s).
The 92 installations including the final drain took 51.84 s,
or 28,937 pages/s. Per member per user page count 0.265 metadata
pages, 3,132 bytes written, 3,131 read and 0.00438 commands.
The groups-only writer reached 27,505 pages/s at 0.330 metadata
pages per page including a second fold on drain.

Run `shora_fs_log_mixes profile 73` on the groups-only and current
writers. Seed 1,196,032 overwrites and reopen the writable session
with no dirty frames. Time the whole installation in process CPU
milliseconds on a shared host. Alternate full and short turns.
The full column averages three samples. Each other column has one.

| Writer | 1 page | 64 | 2,560 | 16,384 |
|---|---:|---:|---:|---:|
| Groups only | 3,432 | 2,852 | 4,454 | 3,861 |
| Current | 189 | 193 | 853 | 3,783 |

In a side-by-side run, open took 7.276 and 7.782 wall seconds
on simulated media. Both charged 11.495 modeled seconds. Neither
constructor folded. The first synchronous 4 KiB write took 148
and 135 µs after open and was the longest of 64 in each run.
Collection and large zero ranges used to request a fold on entry.

For overlap run `shora_fs_log_mixes fold 73`. Reopen after 73 groups
with a reduced suffix limit. Start three clients under the worker's
request mutex. Issue 4 KiB writes with sync, a sequential stream of
128 KiB direct references and 4 KiB reads. Use real-time members
and log timing. Count requests starting during the fold. Compare
with the file-backed threaded dispatch in `shorafs-log-fuzz.py --grouped`,
seeds 1 to 12. Dispatch uses a 16-page file cache, a reduced suffix
limit and 2 ms extra delay per device barrier in the pressure pass.

| Shared host | Slices | Fold seconds | Max sync ms | Max direct ms | Max read ms |
|---|---:|---:|---:|---:|---:|
| Real-time model | 20 | 27.80 | 6,520 | 4,901 | 80 |
| Dispatch | 5–12 | 5.55–26.95 | 4,097 | 3,617 | 3,617 |

The model served 20 synchronous writes, 977 direct writes and 2,048
reads during the fold. These wall times include competing requests
and host delays. Direct writes progressed between slices. A sync
covering a queued reference still waits for its native barrier.

## Placement behind random writes

`shora_fs_log_stalls model 1024 65536 model 4096 65536` places the
same 65,536 distinct 4 KiB overwrites of a dense 32 GiB file at each
page budget. The clock counts member commands through retirement,
excluding setup, the recovery fold, log I/O and CPU time.

| Record cap | Verification order | Installs | Metadata MiB/member | Seeks | Pages/s |
|---:|---|---:|---:|---:|---:|
| 1,024 at `382a5b2` | Reverse serial runs | 64 | 655.3 | 4,732 | 3,037 |
| 1,024 | Media order | 64 | 655.3 | 2,820 | 3,902 |
| 4,096 | Reverse serial runs | 33 | 448.7 | 1,984 | 5,749 |
| 4,096 | Media order | 33 | 448.7 | 1,456 | 6,502 |
| 2,560 | Media order | 27 | 385.8 | 1,192 | 7,628 |

Replay already groups images by file and offset. A wider prefix
shares more index paths, but an edit exceeding the index budget
can require another replay. At 2,560 records all 27 selections fit.
The longest modeled turn took 376 ms. With 196,608 distinct writes,
placement rose from 3,204 to 6,247 pages/s. All four members still
flush and compare every new metadata page before certification.

In `shora_fs_log_stalls full 4096 32768` the 32 writers completed
1,303 writes/s at `382a5b2` and 2,644 writes/s with these changes.
Placement rose from 1,351 to 3,020 pages/s. The longest write took
716 and 600 ms respectively. Shutdown took 104 and 566 ms.

Run `shora_fs_log_stream 3072 --model 196608 --rewrite` for a FIFO
of 16 clients rewriting the first 3 GiB of the same 32 GiB file
after 196,608 random writes with replacement. At `382a5b2` the
head waited 22.95 s across 72 turns with a full reference window.
Retiring inline frames could not release a reference. With admission
paced against the remaining prefix and the wider turns, the maximum
fell to 1.09 s and throughput rose from 36.9 to 60.6 MiB/s.
With 393,216 random writes (1,500 MiB dirty), the maximum was
1.83 s. Both modes check a 2 s maximum. The threaded run
(`--realtime 196608 --rewrite`) missed it on a shared host. The
slowest write took 2.83 s with one retry. A turn replays up to
128 MiB of direct overwrites, including superseded versions.

For a mounted test on disposable files, run
`python3 tests/integration/shorafs-log-stream.py BINDIR --mib 32768 --rewrite 16384`.
Each of 32 writers issues 16,384 random overwrites twice. The test
reports placement during both rounds, rewrites the full file at
depth 16, syncs and checks all bytes after remount.

## Recovery remap

A direct write to a marked destination retries before spending credits.
The maintenance worker advances the remap even with an empty log. Other
funded requests can run during member I/O. Synchronous drains, including
large zero ranges, truncation and native preparation, can still wait.

`shora_tests 'native recovery remap faults'` counts commands across four
simulated RAID10 members with 4 KiB units and 16 MiB physical zones.
Recovery has one uncommitted stripe beyond 4,095 sealed stripes. Explicit
repair moves all 4,096. Totals include zone management and exclude reports,
metadata and barriers internal to reset.

| Move | Writes | Reads | Data flushes | Zone commands | Total |
|---|---:|---:|---:|---:|---:|
| Recovery, one stripe per command | 16,380 | 65,520 | 16,380 | 68 | 98,348 |
| Recovery, batched | 64 | 192 | 4 | 68 | 328 |
| Full repair, one stripe per command | 16,384 | 65,536 | 16,384 | 8 | 98,312 |
| Full repair, batched | 64 | 192 | 4 | 8 | 268 |

Run `SHORAFS_TEST_DELAY=300 python3 tests/integration/shorafs-log-dispatch.py BINDIR --case remap --bench`.
Kill the daemon during sync after a 2 MiB committed prefix. Restart with
four workers and a mirrored log. With a 1 MiB append outstanding, release
the first member write as the first 4 KiB write to another file arrives.
The longest of 16 such writes took 35,704.380 ms before. Two runs after
gave 0.188 and 0.201 ms. A 16 MiB prefix hit the 60 s timeout before
batching. These libfuse packet runs used shared file storage with 300 µs
added per barrier. They give no mounted latency bound.

Omit `--bench` to hold the copy through writes, reads and sync after
16 and 158 MiB of a usable 160 MiB. Add `--mounted` to exercise the
restarted daemon through the kernel.

## Combined RAID10 loads

Run `shora_fs_log_load MODE 32768 4096` for each mode below.
The [driver](../benchmarks/shorafs-log-load.cpp) uses four sparse RAID10
members, 64 KiB units and one 4 GiB log (4,286,578,688 ring bytes).
[Counts and times](evidence/shorafs-log-load.csv) compare `0b406e5`
with both changes. The table uses the first run of each, including
final drain. The stream
has 16 clients appending 1 MiB apiece. The earlier session splits
each request into 64 KiB frames. The fsync case uses one client and
syncs every MiB. Random writes replace 4 KiB pages in a 4 MiB file.

| Mode | Host rate before / combined | Member model rate before / combined | Commands/GiB before / combined | Flushes/GiB before / combined |
|---|---:|---:|---:|---:|
| stream, MiB/s | 78.3 / 889.8 | 3.36 / 122.09 | 219,757 / 8,345 | 16,390 / 126 |
| random, pages/s | 26,624 / 119,087 | 1,738 / 142,539 | 81,988 / 899 | 16,385 / 128 |
| mixed, MiB/s | 76.5 / 661.5 | 2.95 / 42.97 | 238,102 / 14,918 | 16,424 / 651 |
| fsync, MiB/s | 87.1 / 696.4 | 3.34 / 9.74 | 220,620 / 57,785 | 16,390 / 4,160 |

Host rates and waits use elapsed time on a shared simulator host.
The [member model](../include/tau/shora/device/timed_device.hpp)
excludes CPU and log latency. Commands include flush and FUA.
The stream added 126 FUA commands/GiB. Neither rate predicts mounted
performance. The session test uses zero-filled buffers and bypasses FUSE,
mount pacing and log group gathering.

Mixed adds eight random overwrites and one 4 KiB write followed by
session sync per MiB of stream, on two separate files. Both writers
can lead the stream by 16 MiB. Counts use stream GiB. Random throughput
was 612 / 5,292 pages/s. Synced write p50, p99 and maximum were
0.138 / 47.82 / 647.80 ms before and 0.010 / 31.37 / 72.18 ms combined.
The longest standalone random request took 99.74 / 26.04 ms.

The stream wrote 135 MiB to the log in 505 turns with no packed data.
Its longest turn took 60.64 ms and its longest append took 72.69 ms.
The mixed run still saw a 205.39 ms append. A retry waits for one
turn and can recur. A covering sync can also wait for queued data.

A second combined run gave 904.4 MiB/s streaming, 128,018 random
pages/s (21.07 ms maximum), 674.3 MiB/s mixed and 705.1 MiB/s with
fsync. Mixed synced writes took 0.010 / 30.99 / 74.63 ms. The longest
mixed append took 229.52 ms.

In a separate file-backed packet run (`--case latency --rounds 1`),
100 O_DSYNC samples gave a 702 ms median and 2,361 ms maximum.

The installation and direct-append measurements below come from
the two separate changes.

## Scattered installation

Run `shora_fs_log_scale install 16384` and `shora_fs_log_scale install 1000000`.
Four simulated RAID10 members, 64 KiB units, 256 MiB physical zones,
one 4 GiB log leg. Start with one file of single-page extents separated
by one-page holes. Overwrite 32 pages and drain. Shuffle the offsets
(seed 4701) before each successive burst of distinct 4 KiB overwrites.
Measure after sync through release of the last frame. Force placement
with the mounted budget of 128 pages at `279b25d` and the larger
library budget after. A burst can take several checkpoints.

[Counts by member](evidence/shorafs-log-install.csv) include total reads,
writes and bytes. Below are commands per member, averaged over four
members. Writes are data / tail / checksums / native map / filesystem
radix / certificate. FUA is included in the certificate count. These
roots fit inline. There were no invalidations, preparations, journal
writes, separate proof writes or checksum lookup reads.

Tree reads are radix leaves / branches for replay and editing. Check
reads are the same paths for changed pairs and reachability after
certification. Readback is CoW comparisons / certificates / tail copies
/ sealed data. Each old certificate was read twice. CoW comparisons
include changed tails. All member reads reconcile with the device
counters. The last column is elapsed time on the four-disk model.

| Extents | Pages | Build | Edits | Writes | Flush/FUA | Tree | Check | Readback | Model ms |
|---|---:|---|---:|---|---|---|---|---|---:|
| 16k | 64 | before | 1 | 1/0/2/1/1/1 | 2/0 | 426/8.5 | 190/7.25 | 4/2/0/2 | 12,580.1 |
| 16k | 64 | after | 1 | 1/0/1/1/1/1 | 1/1 | 0/0 | 0/0 | 3/1/0/1 | 85.4 |
| 16k | 128 | before | 1 | 1/0/1/1/1/1 | 2/0 | 786.5/16.5 | 293/8.25 | 3/2/0/4 | 20,571.3 |
| 16k | 128 | after | 1 | 1/0/1/1/1/1 | 1/1 | 0/0 | 0/0 | 3/1/0/1 | 88.2 |
| 16k | 512 | before | 4 | 4/0/6/4/4/4 | 8/0 | 3271/59 | 1177/35.5 | 14/8/0/16 | 85,504.3 |
| 16k | 512 | after | 1 | 1/0/1/1/2/1 | 1/1 | 0/0 | 0/0 | 4/1/0/1 | 109.6 |
| 16k | 2048 | before | 16 | 16/0/24/16/16/16 | 32/0 | 13407.5/254 | 4920.5/146.5 | 56/32/0/64 | 359,227.4 |
| 16k | 2048 | after | 1 | 2/0/1/1/3/1 | 1/1 | 0/0 | 0/0 | 5/1/0/2 | 148.8 |
| 16k | 8192 | before | 64 | 64/0/70/64/81/64 | 128/0 | 63335.75/1049.25 | 24076/590.75 | 215/128/0/256 | 1,672,867.4 |
| 16k | 8192 | after | 1 | 8/0/1/1/3/1 | 1/1 | 0/0 | 0/0 | 5/1/0/8 | 250.4 |
| 1M | 64 | before | 5 | 2/4/4/5/78/5 | 10/0 | 1285/649.5 | 691.5/342 | 91/10/4/2 | 74,648.6 |
| 1M | 64 | after | 1 | 1/0/1/1/1/1 | 1/1 | 0/0 | 0/0 | 3/1/0/1 | 87.4 |
| 1M | 128 | before | 10 | 4/9/8/10/10/10 | 20/0 | 2654/1396.25 | 1427.75/726.25 | 37/20/9/4 | 154,168.7 |
| 1M | 128 | after | 1 | 1/0/1/1/1/1 | 1/1 | 0/0 | 0/0 | 3/1/0/1 | 92.4 |
| 1M | 512 | before | 40 | 16/38/24/40/40/40 | 80/0 | 10386.25/5358 | 5599.25/2810 | 142/80/38/16 | 597,577.3 |
| 1M | 512 | after | 1 | 1/0/1/1/4/1 | 1/1 | 0/0 | 0/0 | 6/1/0/1 | 142.2 |
| 1M | 2048 | before | 158 | 64/153/96/158/158/158 | 316/0 | 41847.5/21786.75 | 22539/11406 | 565/316/153/64 | 2,408,092.7 |
| 1M | 2048 | after | 1 | 2/0/1/1/10/1 | 1/1 | 0/0 | 0/0 | 12/1/0/2 | 270.0 |
| 1M | 8192 | before | 631 | 256/611/300/631/631/631 | 1262/0 | 167702.75/87359 | 90279/45911.75 | 2173/1262/611/256 | 9,646,751.0 |
| 1M | 8192 | after | 1 | 8/0/1/1/31/1 | 1/1 | 0/0 | 0/0 | 33/1/0/8 | 475.9 |

For 8,192 pages the model gives 4.90 to 32,718 pages/s at 16,384
extents and 0.85 to 17,214 at one million. The old 64-page file index
cache repeatedly evicted paths. At one million extents the old edit
bound also stopped most turns at 13 pages. The new cache holds both
working sets. Each complete singleton rewrite changes its own logical
slot without rotating the tree. A 32 MiB turn still writes 30.4 MiB of
replicated metadata **per member** at one million extents.

Here the old ticket stopped at 1,024 translated pages or 64 checksum
keys, before the worker and index limits. The library can use
8,192 pages and 8,208 predecessors. The native ticket charges the
actual checksum paths, queue slots and member buffers. The file
index can exceed 4,096 dirty nodes within the shared 16,384-node
budget. The 65,536-key limit, free CoW space, zone end, 16 copies
and exact segment funding still apply. An 8,192-page burst of mapped
rewrites alone needs 204,800 reserved filesystem slots. The fixtures
allow 12,288 metadata pages plus one per 12 starting extents.

The [model](../include/tau/shora/device/timed_device.hpp) charges
240 MiB/s, 8 ms per seek, 4.2 ms per dirty flush or FUA and 0.1 ms per
command. It excludes CPU, log I/O, admission, open, drive caches and
foreground contention. The ratios depend strongly on cache misses.
The longest observed worker mutex hold was 6.51 ms (5.38 ms on the
million-extent run), measured separately in wall time with a synced
backlog. Pending log commits can hold the mutex longer.

The shared member flush orders data, pointers and checked CoW pages
before certification. The inline certificate needs its own FUA or
durable-write fallback. The log still needs both durable head phases
on every leg after verification. See the
[limits and ordering](rfcs/0047-durable-write-back-log.md#explicit-drain-stage-4-subset).
The pooled native map directory stays at version 2 after detach.
Older readers that require version 1 cannot open it.

Run `python3 tests/integration/shorafs-log-dispatch.py "$bin" --case backlog`.
Queue 2,048 scattered pages behind a held member barrier, then hold
the next checkpoint while replacing 100 selected pages, one write
and sync per request. All completed without a retry or a completed
backlog checkpoint. On file members with one file log, median / p99 /
maximum were 225.6 / 374.1 / 412.5 ms. A control below the cold
threshold cycling through 32 pages took 233.6 / 397.0 / 485.8 ms.
One run checks progress under a stalled barrier. The times include
log I/O, transport and scheduling.

## Direct appends

Full pages of a [large write](rfcs/0047-durable-write-back-log.md#large-writes)
go to the native zone FIFO. The WRITE frame holds the ordered locations
and CRC states. Installation folds adjacent spans into Format 3 mappings
and packs only surviving inline images. A sync covering these references
includes the array checkpoint. Other commits need only the log barriers.

Run `shora_tests "write log direct"` for simulator command counts and
`shora_tests "write log reference cuts"` for the crash matrix. Run
`tests/integration/shorafs-log-dispatch.py BINDIR --case stream` for
32 MiB streams at depth 16 or add `--stream-mib 64`. Use
`tests/integration/shorafs-logged.py BINDIR --stream` for mounted
SIGKILL, restart, drain and detach.

One packet run per size on shared file storage, four RAID10 members,
64 KiB units, 4 MiB per leg. Rates include the final sync in MiB/s.

| Stream | Stage | Single | Mirror |
|---|---:|---:|---:|
| 32 MiB direct | 38.2 | 27.6 | 23.3 |
| 32 MiB buffered | 38.2 | 33.6 | 27.9 |
| 64 MiB direct | 41.6 | 40.3 | 24.2 |
| 64 MiB buffered | 43.6 | 39.0 | 34.1 |

The simulator issued four 512 KiB member writes per MiB in both
modes for 1 MiB requests. Median over three 32 MiB runs through sync
was 176 MiB/s with staging and 270 MiB/s with one log leg.

`--case latency --rounds 1` queues a 4 KiB O_DSYNC overwrite on a
second file after each burst of sixteen 64 KiB buffered writes.
A sync can close a prefix containing both files. On the same file
storage, 100 samples with one leg gave median / p99 of 610 / 3,055 ms
before and 427 / 1,322 ms after. The packet harness uses the maximum
as p99 at this count. These runs do not predict device latency.

## Timed streams

Run [`shora_fs_log_stream 32768`](../benchmarks/shorafs-log-stream.cpp)
for a virtual FIFO of 16 one-MiB requests. Replace each on completion.
Charge queued appends, initial recovery, worker turns and final sync
to the [same disks](#mounted-worker-latency). Virtual time excludes
CPU, FUSE, kernel writeback and stage scratch latency.

Add `--realtime` for 16 independent submitters and the mounted worker.
Reserve offsets before admission. Sleep until each member command
completes and include host scheduling in the wall time. Both drivers
check that direct and buffered streams reach 90% of stage.

One earlier 32 GiB run on a shared host. Rates include final sync.

| Driver | Stage MiB/s | Direct MiB/s | Buffered MiB/s | Direct / buffered installs |
|---|---:|---:|---:|---:|
| FIFO | 489.9 | 467.9 | 467.9 | 16 / 16 |
| Threaded | 175.6 | 307.5 | 297.0 | 16 / 16 |

Each logged FIFO stream issued 16,384 member data writes averaging
4 MiB, 136 flushes and 136 FUAs. Neither retried. Each threaded stream
retried 528 times. Maximum write times were 7,211 ms for stage and
2,066 / 2,082 ms for the logged streams. A writer can wait first
for a native barrier and then for room behind the frozen pack.
Absolute threaded rates depend on callback order and host load.

Use `python3 tests/integration/shorafs-log-stream.py BINDIR --mib 4096`
for mounted file members, a concurrent sync writer and remount checks.

## Streams after small files

Run `shora_fs_log_stream 32768` with `--clean`, `--churn` or
`--random` on the [FIFO model](#timed-streams). Use one 4 GiB leg.
Churn creates, rewrites and renames 5,000 one-page files, draining
every 500. Delete them all, draining halfway. Leave 2,500 committed
unlinks at stream start. Random adds one 4 KiB write per MiB to
another file. The rewrite uses `3072 --model 196608 --rewrite` over
the first 3 GiB of a 32 GiB file with 759 MiB dirty. Seed and replay
use the same clock. The driver samples drive load on service checks.

Baseline at `8c922a5` and changed writer, same workloads. Write rates
include final sync. Scan checks every MiB before forcing installation.

| Workload | MiB/s | Max write ms | Installs during write | Scan MiB/s |
|---|---:|---:|---:|---:|
| Clean | 469 / 487 | 232 / 156 | 16 / 0 | 851 / 851 |
| Churn | 464 / 485 | 265 / 193 | 18 / 0 | 851 / 851 |
| Random | 378 / 411 | 381 / 361 | 65 / 37 | 761 / 824 |
| Rewrite | 83 / 479 | 904 / 122 | 89 / 0 | |

After churn the first GiB fell from 2.509 to 2.076 s. Each mirrored
pair already writes concurrently. An 8 MiB batch gives each drive
4 MiB. The first checkpoint makes the new extents durable before
the log body. Installing their mappings needs another verified
checkpoint before floor release. The bound array uses checkpoints
without a separate stripe journal commit.

At 250 MiB/s per drive, two copies cost 65.536 s of the 70.63 / 67.59 s
after churn. Mean additional service per drive in seconds follows.

| Seeks | Commands | Flush | FUA | Zone management | Metadata and reads | Log and imbalance |
|---:|---:|---:|---:|---:|---:|---:|
| 2.98 / 0.80 | 0.88 / 0.85 | 0.52 / 0.11 | 0.31 / 0.07 | 0.16 / 0.07 | 0.20 / 0.13 | 0.05 / 0.03 |

Member zero crossed between the outer conventional area and data
37 / 15 times. Other seeks include checkpoint verification. A full
log group without the 4 GiB data threshold reached 489 MiB/s with
a 226 ms maximum. Forced installation after the scan took 0.09 / 1.58 s.
The changed rewrite left 199,680 frames, taking 19.66 s to install
after an independent sync. The mixed workload still pays for page
deadlines. Its longest write covered 125 ms of commit and 236 ms
of installation. These service times exclude host contention and FUSE.

A separate 4 GiB `--realtime --churn` pair gave 140 / 230 MiB/s.
Maximum write fell from 8,135 to 358 ms, p99 guard acquisition from
372 to 84 ms. Neither paced. Worker retirement took 9.27 / 0.07 s.
Waits overlap across 16 clients. This sparse simulator checks zero
payloads again on flush. Final sync took 284 / 3,529 ms on the shared
host. These times cannot apportion a hardware stall.

A 1 GiB clean trace counted 393,353 / 132,233 scalar allocations.
Each MiB still needs 256 page CRC extensions and 16 native shard
checksums. Sampling every 32nd call with the thread CPU clock gave
about 0.27 / 0.32 s per GiB in CRC routines and 0.13 s in allocation
on both builds. These CPU costs overlap device service.

For mounted file members run `python3 tests/integration/shorafs-log-stream.py BINDIR --mib 32768 --sequence churn`.
Use `clean` or `random` for the other streams. The mounted churn leaves
all installation to the worker. Check request counts for kernel splits
and use the reported guard waits and path times alongside client latency.

## Cost of one edit

Two-member v9 mirror, 4 KiB stripes, one log leg. Force 1, 1, 8, 32
and 64 scattered pages in successive edits. The first also folds the
pre-bind journal (26 member writes before, 18 now). The second breaks
down as follows. Certificate writes include invalidations.

| Kind | Merged writes | Bytes | Updated writes | Bytes |
|---|---:|---:|---:|---:|
| Data | 2 | 8,192 | 2 | 8,192 |
| Tails | 0 | 0 | 0 | 0 |
| Indexes | 6 | 40,960 | 6 | 40,960 |
| Map | 2 | 8,192 | 2 | 8,192 |
| Journal | 0 | 0 | 0 | 0 |
| Preparations | 2 | 8,192 | 0 | 0 |
| Certificates | 4 | 16,384 | 2 | 8,192 |
| Total | 16 | 81,920 | 12 | 65,536 |

One cold page filled a stripe and could trigger all 14 metadata writes.
Bound edits checkpoint directly. Packing the complete root into each
certificate saves four commands when it fits. Eight pages still cost
12 writes. Both 32 and 64 cost 14. That experiment used 64 pages
(256 KiB) as the budget and cold target. Keep stripe alignment
separate. The 30 s deadline gives a sparse stream time to accumulate
30 pages at one per second and spans the 10 s promotion window. It is a
scheduling choice. Sync already made the writes durable.

A partial floor holds its segment. On the 768 KiB mixed trace with
a 64-page budget and 85% critical pressure, moving from two to four
segments cut 292 member writes to 264. Raising critical pressure to
95% cost eight writes but reduced payload from 176 to 164 pages and
raised the oldest dirty age from 279 to 799 ms. Eight segments at 95%
took 310 writes (304 versus 354 on random). Keep four where they fit.
Cleaning still starts at 70%. A refusal forces service.

## End-to-end counts

Issue 800 writes one simulated millisecond apart. Sync every operation.
The mixed trace repeats four hot overwrites followed by one of 160
scattered writes. Random overwrites a prefilled 1 MiB file uniformly in
4 KiB pages (MT19937 seed 47). Append adds 512 bytes at EOF. The files
trace creates a file then writes 4 KiB once, with separate syncs. Each run
starts fresh. Service once every 40 writes, force service and retry
on space refusal, then charge a final full drain. Verify detached bytes.
Exclude setup, detach and flush commands.

Each pair is **HDD payload pages / member writes**. The last three
columns describe the updated 64-page step. The CSV gives all policies'
commands and bytes by kind, log totals including copies, the copy
subset (including rollover and commit), refusals, pauses and ages.

| Log KiB | Trace | Merged full | Merged 12 | Updated full | Updated 64 | Log writes | Max µs | Oldest ms |
|---:|---|---:|---:|---:|---:|---:|---:|---:|
| 768 | mixed | 240 / 412 | 176 / 430 | 240 / 328 | 164 / 272 | 2576 | 603 | 799 |
| 768 | random | 737 / 482 | 654 / 1348 | 737 / 398 | 706 / 354 | 2632 | 1859 | 297 |
| 768 | append | 100 / 336 | 103 / 268 | 100 / 252 | 100 / 140 | 2616 | 495 | 159 |
| 768 | files | 800 / 486 | 800 / 1442 | 800 / 316 | 800 / 328 | 4946 | 1081 | 60 |
| 4096 | mixed | 240 / 412 | 164 / 430 | 240 / 328 | 164 / 78 | 2417 | 2072 | 799 |
| 4096 | random | 737 / 482 | 407 / 584 | 737 / 398 | 556 / 150 | 2433 | 1820 | 426 |
| 4096 | append | 100 / 336 | 100 / 150 | 100 / 252 | 100 / 50 | 2453 | 2274 | 599 |
| 4096 | files | 800 / 400 | 800 / 1174 | 800 / 316 | 800 / 200 | 4841 | 1291 | 95 |
| 32768 | mixed | 240 / 412 | 164 / 430 | 240 / 328 | 164 / 78 | 2411 | 2091 | 799 |
| 32768 | random | 737 / 482 | 407 / 584 | 737 / 398 | 556 / 150 | 2427 | 1739 | 426 |
| 32768 | append | 100 / 336 | 100 / 38 | 100 / 252 | 100 / 26 | 2405 | 5428 | 799 |
| 32768 | files | 800 / 400 | 800 / 1174 | 800 / 316 | 800 / 200 | 4828 | 1379 | 95 |

Max is the longest synchronous service call including any final drain.
These are sparse simulated devices on a shared host. Age is sampled
before each service from first-dirty timestamps, outside the timer.
799 ms spans the whole trace. No physical latency or RAID+XFS result
follows from these counts.

* The new default reduced member commands and bytes against both
  merged policies on every trace. Random used more pages than merged
  12 at every size. At 32 MiB the updated 12-page control wrote just
  327 pages and 4,399,104 bytes but took 308 commands versus 150.
* New files and appends saved no payload against full drain. At
  768 KiB new files cost one refusal, 12 extra commands and 8,192
  extra bytes against updated full drain. At 32 MiB both retention
  policies deferred all appends to the final drain.
* Keeping hot data can increase log traffic and pauses. The 768 KiB
  mixed run copied 68 pages in 102 extra log writes. At 32 MiB the
  longest append service took 5,428 µs versus 492 µs for merged full.

## Mounted request path over pipes

Build `shorafs_dispatch` and run
`python3 tests/integration/shorafs-log-dispatch.py "$bin" --bench`.
[Three rounds](evidence/shorafs-log-dispatch.csv), alternating which
configuration runs first. Fresh native v9 RAID10 file members and
Format 3 per configuration per round. One FUSE worker. Seed 4701 plus
round number. Compare ordinary write-back with one 4 MiB log file.
Both paths use the same host filesystem. Other tests shared the host
and storage during these runs.

Each row gives the median of the three trial medians in milliseconds
per operation, then the median total seconds for 100 operations
including clean exit and, where bound, explicit drain. Exclude setup
and open. Include pipe round trips and one file sync per operation.

| Workload | Ordinary ms | Logged ms | Ordinary total s | Logged total s |
|---|---:|---:|---:|---:|
| Random aligned 4 KiB overwrite of a 256 KiB file | 106.2 | 361.2 | 23.04 | 60.05 |
| Create, write 4 KiB, sync and release | 65.3 | 308.7 | 10.39 | 50.24 |
| Append 512 bytes at EOF | 60.7 | 235.9 | 8.53 | 34.62 |

The log lost on all three. Even the fastest logged trial had a slower
median than the slowest ordinary trial for each workload. The log
requires multiple persistence barriers on the same storage here.
The largest individual create took 10.35 s. With 100 samples the
reported p99 column is the maximum. These runs preceded the immediate
worker wakeup at 70% ring occupancy. They do not establish performance
with separate Optane and HM-SMR devices or a kernel mount.

## Buffered writes

Run on disposable files with four workers. The second run requires
FUSE. Use a memory-backed temporary directory to measure CPU without
storage latency.

```sh
python3 tests/integration/shorafs-log-dispatch.py "$bin" --buffered --rounds 3
python3 tests/integration/shorafs-log-dispatch.py "$bin" --buffered --mounted --rounds 3
```

Compare two 64 MiB log legs with a 64 MiB file stage. Overwrite a
4 MiB file in four random permutations at depths 1 and 32. Extend a
new file by 32 MiB at depth 1 with 64 KiB packets or 1 MiB mounted
writes. Times are µs per write. Daemon CPU includes all threads.
Sync and packet collection columns are cumulative. Collection drains
and can run GC. Both runs check every byte after read-only reopen.
The mounted run kills the daemon after sync, before unmount.

[Five packet rounds](evidence/shorafs-log-buffered.csv) alternated
the [first overlay build](#logged-open-profile) and the update. A test adapter mapped the scratch files to
Linux memfds, reporting one link for each. Reads, writes and barriers
used the file adapter. Median daemon CPU per write before sync fell
from 62.13 to 49.98 µs at depth 1, from 40.53 to 33.78 µs at depth 32
and from 243.11 to 206.04 µs sequentially. Stage used 15.04, 6.08 and
127.83 µs in the updated runs. These results exclude kernel FUSE.

[Three separate instrumented rounds](evidence/shorafs-log-profile.csv)
count the measured mount through collection and close. CPU columns
use the calling thread clock. Publication includes verification, tree
edits and member append. Write includes mapping and encoding. Step
replay excludes explicit drain. Guard and summed waiter times are
elapsed. Early wakes exclude credit requests and timer polls.
Log counts include both legs and release. Copy bytes count linked
memcpy and memmove calls of at least 4 KiB, excluding inlined and
kernel copies. The write columns restrict counts to admission.

## Real mount with a fast log

FUSE mount on Linux 6.18 (WSL2). Members are regular files on a shared
hard disk with ext4. The log is one 64 MiB file on tmpfs, a stand-in for
a device with very fast barriers. It is not durable and shows only what
the HDD path costs a request. Up to 400 operations, one fdatasync or
fsync each. One run, median / p99 in µs.

| Operation | ext4 on the same disk | Ordinary mount | Log on tmpfs |
|---|---:|---:|---:|
| Random 4 KiB overwrite | 7,755 / 43,912 | 49,084 / 465,593 | 71 / 784,956 |
| Append 512 bytes | 24,638 / 95,762 | 57,800 / 164,950 | 72 / 227 |
| Create and write 4 KiB | 32,604 / 77,880 | 66,181 / 1,051,242 | 204 / 674,281 |

All four members and the ext4 control share that disk, so the ordinary
mount pays for [barriers](shorafs-barriers.md) that separate drives would
run in parallel. It is not a comparison with RAID on four drives.

This run predates concurrent installation. Requests other than covered
syncs could wait up to 2.5 s for the worker. Two alternating rounds of
the same script then compared `ebaa277` with the concurrent worker, 400
operations each and other work on the host. p99 in ms, both rounds:

| Operation | Serialized worker | Concurrent worker |
|---|---:|---:|
| Random 4 KiB overwrite | 767, 422 | 365, 399 |
| Append 512 bytes | 425, 0.19 | 0.25, 0.24 |
| Create and write 4 KiB | 486, 460 | 375, 354 |

Medians stayed below 0.4 ms on both. The largest operations still took
0.3 to 0.6 s with the concurrent worker. It retried 63 operations per
round for lack of log credits, which wait for a batch on the hard disk.

## Concurrent installation over pipes

Build `shorafs_dispatch`, `shorafs` and `shora`. Run
`python3 tests/integration/shorafs-log-dispatch.py "$bin" --delayed --rounds 3`.
Compare `e9269fc` and the concurrent worker on fresh RAID10 file
members and one 4 MiB log, all on the same shared disk. One FUSE
worker. Delay each fsync on one member by 20 ms starting after open.
Begin each burst of 40 requests at the worker's first held barrier
for a separate 64-page file. The worker can finish during the burst.

Time each operation through file sync. Create includes a 4 KiB write
and release. Overwrites are aligned in a 256 KiB file. Append writes
512 bytes at EOF. Verify contents on reopen. Exclude setup, drain and
reopen. One run per version, 120 samples per row. Times in ms.

| Workload | Before p50 | p99 | Max | After p50 | p99 | Max |
|---|---:|---:|---:|---:|---:|---:|
| 4 KiB overwrite | 336.1 | 2,058.2 | 3,027.8 | 376.1 | 5,468.9 | 11,152.0 |
| Create | 616.1 | 6,862.4 | 10,092.3 | 222.1 | 697.7 | 838.9 |
| Append | 395.7 | 2,775.7 | 3,859.7 | 279.6 | 1,144.9 | 3,254.6 |

The member hit 17, 23 and 15 delayed barriers before the change and
18, 18 and 15 after, including drain. The overwrite tail got worse
here but not in the mounted rounds above.
Creates and appends got faster in this run. Builds, tests and parts
of the two runs overlapped. These runs used three log barriers
per commit on shared storage. These timings do not isolate the injected
delay or establish a win over RAID+XFS.

With `--case overlap` the earlier binary timed out on a request at a
held member barrier. The concurrent worker served requests at all
three held barriers and passed restart and detach. This checks lock
independence. Device contention and cold reads still matter.

## Waits for write-back credits

Create 18,000 files over pipes, rename one, remove one and sync a new
4 KiB file. Restart and append one page per request without sync.
RAID10, six 512-page zones, 2,048 metadata pages and two 64 MiB logs.
The original 46.86 s append at page 512 crossed 100 checkpoints. The
batch counter advanced from 15 to 115, the background count from one
to two and installed pages from zero to 512. Foreground retries ran
the other 99 checkpoints under the request mutex.

With 20 ms added per barrier on one member, the single-zone version
took 79.60 s there. It still had 5.9 MB of ring space. F advanced from
6,144 to 18,515 over 101 checkpoints and 210 new barrier notices.
There were 11,859 namespace frames ahead of the data. At 128 frames
per step that took 92 namespace edits, one mixed edit and eight more
data edits. Each placed page spent exactly the space it returned until
the entire zone filled. The old slot charge would also have run out
after 525 pages.

The restart floors differed (4,224 before and 6,273 after), but ring
occupancy just before page 512 was identical at 52,801,536 bytes.
With multi-zone credits that append took 95 µs with no retry or
completed batch. The maximum of the first 1,024 appends was 7.50 ms.
In a separate fill without added delay all 2,559 available pages fit.
Reusing log segments still cost two waits, with a 3.12 s maximum.
Run the `credits` and `segment` packet cases for controlled waits.

Repeating the synced `--delayed --rounds 3` run above, 120 samples
per row, gave the following times in ms. The same shared disk held
members and log. Other tests and builds overlapped, especially after
the change. All three p99s got worse. The counts establish progress
under pressure. These timings give no evidence of faster sync.

| Operation | Single zone p50 | p99 | Max | Multi-zone p50 | p99 | Max |
|---|---:|---:|---:|---:|---:|---:|
| Overwrite | 182.2 | 386.7 | 1,367.1 | 309.0 | 1,539.4 | 1,601.2 |
| Create | 167.4 | 404.5 | 704.2 | 343.7 | 1,312.1 | 1,800.9 |
| Append | 197.9 | 1,389.2 | 1,714.1 | 329.6 | 2,057.8 | 2,157.0 |

## Scale and barrier counts

Build `shora_fs_log_scale` with `--benchmarks=y` on Linux with glibc.
Use sparse simulated RAID10 members, a 64 KiB strip and one 4 GiB
log. The benchmark wraps the actual request mutex. Sum held intervals
and exclude time acquiring it and time unlocked.

### Memory at the frame limit

The session keeps uncommitted images and caches recent images up to
64 MiB (one eighth of the ring on smaller logs). The pending group can
exceed that target on small rings. Each dirty page names an absolute
log position and a CRC32C. A turn reads the frozen prefix in log order.
It gathers forward copies before the cut, joining nearby reads within
a segment up to 2 MiB.

Run `python3 tests/integration/shorafs-log-restart.py "$bin" --dense`
with `shora_test_logged_session`, `shorafs_dispatch`, `shorafs` and
`shora` built. Add `--mounted` for FUSE. Allow 70 GiB for regular files.
The helper installs 32 GiB on RAID10 with a 64 KiB strip, then fills one
4 GiB log with installation stopped. At 512 B alignment, 927,690 random
4 KiB overwrites left 878,154 distinct dirty pages. The default test
starts with a sparse file instead.

Live MiB after writable replay on x86-64 with glibc. Tear down each
structure separately and measure the change in allocated heap and
mapped bytes with `mallinfo2`. Reduce each index cache to one page.
The last row includes the array, session and allocator residue.

| Allocation | c6397cc | With image cache |
|---|---:|---:|
| Dirty page images | 3,443.7 | 0 |
| File offset map | 120.6 | 120.6 |
| Session records and predecessors | 219.4 | 219.4 |
| Writer anchors and segment digests | 75.6 | 75.6 |
| Dirty-set reservation | 84.9 | 84.9 |
| File index, 1,565 pages | 5.7 | 5.7 |
| Native checksums, 4,162 pages | 15.1 | 15.1 |
| Other | 10.8 | 10.8 |

The offset map used 144 bytes per dirty page. Session records and
writer entries used 248 and 85.5 bytes per frame respectively.
Full-page replay leaves the image cache cold. A separate sparse fill
used 65.3 MiB for the populated cache including list nodes. These runs
did not fill the 131,072-page file index cache.

After one turn, 926,695 frames remained. The largest input buffer grew
from 256 KiB to 8 MiB. Up to three segments can be live during replay,
including read-ahead. The temporary hash table used 51.2 MiB and sorting
877,258 live keys used another 20.1 MiB. Both are freed before serving
requests.

### Full log restart

On the same dense files, kill the four-worker packet daemon and time a
new process through its first stats reply. On repeated opens, restart
took 13.86 s at c6397cc and 6.73 s with the image cache. Peak RSS
through the sample reads fell from 3,987 to 619 MiB. The backlog stayed
at 3,596,918,784 bytes. Times varied on the shared host. One new dense
open took 10.27 s. The sparse test took 11.28 s after SIGKILL under load.

Instrumented writable opens of the helper, seconds. The first column
uses 256 KiB windows and short tails. The second reads ahead one segment
on regular files and verifies item checksums in parallel. Only exposed
waits count towards the total. Each open scanned the log once.

| Phase | c6397cc | With image cache |
|---|---:|---:|
| Open array and base indexes | 0.11 | 0.06 |
| Log reads including buffering | 3.21 | 0.09 |
| Page CRC32C and chain SHA-256 | 1.20 | 0.002 |
| Other scan work including framing and writer index | 0.55 | 0.59 |
| Transaction decode | 0.15 | 0.23 |
| Second page CRC32C | 0.21 | 0 |
| Dirty statistics | 4.17 | 0.93 |
| Sort and build dirty index | 0 | 0.68 |
| Remaining replay including page map and records | 5.58 | 2.67 |
| Other open work including barriers | 0.01 | 0.81 |
| Total | 15.21 | 6.06 |

The log reader requested 4,278,203,904 bytes in both runs. Other file
reads totalled 39.5 MiB. Log range reads fell from 31,625 to 514.
The new read workers spent 2.08 s and item verification took 1.41 s
including 0.43 s on page CRCs and 0.81 s on SHA-256. Replay retains
the verified CRC. No head repair can precede successful validation
of the final batch on every leg.

With the same benchmark arena on both builds, `shora_fs_log_stalls
model 4096 32768` took 3,982 model ms for 14 turns on each.
`shora_fs_log_stream 256 --model 8192 --rewrite` reported 217.394 µs
for the inline sync on both. For `full 4096 4800`, pause both drivers
after setup and time their requests back to back. Throughput went
from 2,097 to 2,092 IOPS and retirement from 3,406 to 3,418 pages/s.
Separate runs gave 1,950–2,150 and 1,422–1,524 IOPS respectively.
The threaded results do not rule out a slowdown.

### Pending files

Run `shora_fs_log_scale MODE COUNT` with `pending` (one directory),
`spread` (100 directories) and `hidden` (unlink a prefix of the base).
Create and write one 4 KiB page per file in the first two modes. Sync,
reopen and sample with installation stopped. These are medians of three
run means in µs of process CPU on a shared host. Open includes lookup
and stat. List covers all directories, including open and close.

| Files | Directories | Stat | Open | Create | Rename | Unlink | List |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1,000 | 1 | 0.05 | 0.24 | 1.92 | 2.50 | 2.36 | 27 |
| 1,000 | 100 | 0.05 | 0.19 | 2.00 | 2.55 | 2.84 | 46 |
| 10,000 | 1 | 0.30 | 0.71 | 1.90 | 2.32 | 2.36 | 462 |
| 10,000 | 100 | 0.48 | 0.90 | 2.50 | 2.91 | 3.02 | 872 |
| 100,000 | 1 | 1.64 | 2.35 | 2.07 | 2.48 | 2.67 | 7,549 |
| 100,000 | 100 | 1.90 | 3.33 | 4.33 | 4.62 | 4.76 | 11,165 |

One baseline run at `2ddcde9` took 1.10 / 1.05 µs for stat and 1.95 /
3.10 µs for create at 100,000 files. The point calls already used
ordered indexes. The hardware slowdown did not reproduce. Full listings
took 28,703 / 60,998 µs. With 1k, 10k and 100k hidden names before
one survivor, the first reply took 19, 360 and 8,502 µs. It now takes
0.16, 0.16 and 0.13 µs. `state::children` used to walk hidden names.
The live index holds pointers to visible files. Old handles skip entire
gaps in `read_directory`. Edits update each handle on the affected parent.

The glibc heap freed on close after sync, less an empty session on the
same base, was 5,290 bytes per file at 100k, including data. At 300k
pages in one file it was 4,598 bytes per page. The small base cost
50.2 MB including preallocated dirty slots. Copying the packed index
on open added about 17 bytes per clean name at 100k. Background steps
replay only the selected prefix and keep a separate physical reader.

On removal, `state::namespace_edit` used to visit every pending page
of the victim. Above 128 pages and hole ranges combined, detach the
inode and use dirty subtree counts for the visible totals. Keep the
page and slot charges. The worker removes discarded entries in groups
of at most 128 before selection or at the end of a racing installation.
`state::rebase` also yields while rebuilding masks, retiring records
and dropping inode shadows. An exclusive drain still runs to completion.

Use `overwrites` with 1k, 100k and 300k pending pages. Two bursts each
replace 1,024 random pages. One submitter used 3.76, 9.22 and 17.72 µs
per write. With 32 submitters sharing the mutex the costs were 6.69,
11.24 and 11.68 µs. Both bursts together including their syncs issued
142 log reads, 138 writes and six barriers. The file samples through
32 individual create and sync pairs issued 214, 148 and 99. All issued
zero member commands. The single 4 GiB simulated log has no device delay.
The samples exclude FUSE and concurrent installation.

Then force one step on four timed RAID10 members with 64 KiB units,
130 logical zones and 256 MiB sequential zones. Each disk serializes
commands at 250 MiB/s with a 12 ms seek, 100 µs per command and one
8.33 ms rotation for FUA or a dirty flush. At 300k the step installed
8,140 pages and rebased one inode in 369.34 ms of model time. Its 152
commands included 64 reads, 28 metadata writes, 32 data writes and
eight flushes. Retirement yielded 127 times. The longest mutex hold
over three steps was 2.14 ms of wall time. The `write log steps` tests
count visits and check progress between slices, including unlink and
rename over a dirty file.

### Idle installation

The worker and `needs_service` use the same dirty counts, stripe fill,
earliest expiry and pressure thresholds. Ring use includes uncommitted
frames. At 64 cold pages the [scheduler](shorafs-random-writes.md#admission)
can wait for a wider pack or a lull in HDD traffic. A short first stripe
followed by more hot pages than the copy budget can still block it.
The worker remembers that cut until expiry or a change and coalesces
new frames for up to 10 ms after a rejection. Pressure, refusals,
remaps and repairs can wake it sooner. Selection saves narrower cuts
during the same record walk.

An empty selection no longer commits the log. Independently of
placement, the first pending frame schedules a commit at 29 s.
This leaves 1 s of the 30 s batch interval for scheduling and I/O.
Explicit sync and drain keep their barriers. Unsynced writes can be
lost until the commit completes.

Run `shorafs-log-service.py` with the binary directory, using tmpfs for
temporary files. It kills an idle daemon at 30 s after a create, a
one-page write and a hot overwrite in separate runs. Each must
survive replay without another request. The selection test puts 17
hot pages after the first cold page.
At 100 cold pages, 1,000 lookups triggered 668 worker turns before and
one after. At 10,000 and 100,000 cold pages the count stayed at one.
After the first rejection the session test counted zero more record
visits. The worker started installation at expiry without a request.

With `--bench`, send 32 buffered 64 KiB writes and sync, 600 random
4 KiB overwrites with fdatasync, 600 synced 512-byte appends and 300
creates with fsync. Use 32 libfuse workers, parallel reads, 130 logical
zones of 256 MiB and one 4 GiB log. These are medians of run means in
µs of daemon CPU, including maintenance. Run 20 pairs, alternating the
order. Both builds had the directory changes. A test adapter opened
fresh anonymous tmpfs copies of the same images. The probe left at
least 64 cold pages in 20 runs before and 19 after.

| Operation | Before | After |
|---|---:|---:|
| Stat | 114.0 | 14.9 |
| Create and fsync | 247.1 | 57.9 |
| Unlink | 180.3 | 26.5 |
| Random overwrite | 168.1 | 34.9 |
| Random overwrite and fdatasync | 140.4 | 76.7 |
| List 301 names | 1,407.5 | 237.3 |

The remaining backlog depends on scheduling. In nine earlier pairs on
the shared host, seven baseline runs finished below 64 cold pages.
Stat took 4.4 / 5.8 µs and create with fsync 37.8 / 39.9 µs there.
Neither series measures mounted latency or media time.

### Buffered requests

Run `shora_fs_log_scale buffered 64`. Repeat with 128 and 256.
Force installation after each burst of that many pages. Count log
writes, barriers, edits and pages over 16 MiB. CPU includes installation.
Guard times per request separate foreground calls and worker turns.
The simulator runs them serially.

In three alternating runs, median CPU per random 4 KiB write fell
from 35.82 µs on the first overlay build at 64 pages to 26.09 µs at 128. Log writes
fell from 4,360 to 396 and barriers from 320 to 160. Request guard
time fell from 3.30 to 2.30 µs per write. Worker guard time rose from
2.97 to 5.48 µs. At 256 pages it reached 6.44 µs.

### Synced requests

Run `shora_fs_log_scale sync 1000`. Hold the first member barrier of
a 64-page step. Issue each workload separately from another thread.
Include the edit and sync in one guard interval. Overwrites cycle
through 64 pages. The first 512-byte append fills a partial page.
Create includes a 4 KiB write. This measures the session without FUSE.
Alternate versions for 20 runs. Report medians of run percentiles in µs.

| Operation | Log writes per sync | Log barriers | fa388a1 guard p50 / p99 | Updated p50 / p99 |
|---|---:|---:|---:|---:|
| Overwrite | 3.002 | 3 | 12.8 / 54.2 | 13.3 / 61.9 |
| Create | 4.002 | 3 | 13.6 / 53.1 | 14.2 / 66.6 |
| Append | 3.002 | 3 | 10.1 / 37.7 | 10.2 / 34.0 |

Counts matched exactly. One operation per thousand crossed a segment
and issued two extra writes. Every operation finished with **zero**
waits for member barriers or batches. Each worker used 20 member
barriers in total. Placement can change that count. In a separate
half-stripe test the new allocator sealed the stripe (20 barriers).
The older version started a second tail (16).

Overwrite p99 ranged from 32 to 238 µs before and 44 to 183 µs
after. These shared-host samples cannot separate scheduling
from extra CPU work. The counts exclude extra commit I/O in this test.
They give no bound on an Optane commit or a cold metadata or data read.
Even a funded request can queue behind a read, a log group or an
exclusive native operation. Large ZERO_RANGE and collection drain
under the guard. Credit or ring pressure can require worker turns,
remap or collection. Recovery and explicit drain also wait for members.

Repeat the packet `--delayed --rounds 3` experiment against fa388a1
with 20 ms added to one member. These are end-to-end times in ms for
120 operations per row. Members and log again shared a disk. Other
tests and builds ran concurrently.

| Operation | fa388a1 p50 / p99 / max | Updated p50 / p99 / max | Delayed barriers each, including drain |
|---|---:|---:|---:|
| Overwrite | 188.9 / 1,008.0 / 1,538.2 | 257.0 / 1,457.9 / 1,756.5 | 17 |
| Create | 168.1 / 1,047.8 / 1,063.7 | 419.3 / 2,287.9 / 2,531.4 | 18 |
| Append | 153.2 / 314.1 / 330.7 | 458.4 / 2,250.7 / 3,283.4 | 15 |

All three medians, p99s and maxima worsened. An earlier run
before optimizing the inode switch had medians of 98.5,
104.8 and 110.3 ms. Shared-disk timing cannot isolate the change.
A delayed barrier can overlap a request. The held-barrier runs test
that dependency directly.

### Namespace and extent cost

Compare b4c838f with the updated session. Run `shora_fs_log_scale files N`
with 10,000, 100,000 and 1,000,000 empty files in one directory, then
`shora_fs_log_scale extents 1000000` with alternating 4 KiB mappings
and holes in one file. Each process makes an ordinary filesystem,
restarts, binds and opens a writable logged session. Issue 64 dispersed
4 KiB writes, each followed by sync and a forced one-page background
step. Sync is separate from admission. Each pair is **before / after**.
Use medians of three runs on a shared host, except for maxima over
all three runs. Heap is the change in glibc allocated bytes on open
and the amount freed on close after stepping, in decimal MB. These
estimates exclude most simulated media and temporary validation
storage. The original logged bitmap needed 4 KiB per occupied 128 MiB
interval during open, about 855 MB for 28 TB fully populated.

| Fixture | Logged open ms | First step elapsed ms | Heap on open MB | Heap after steps MB |
|---|---:|---:|---:|---:|
| 10k files | 43.9 / 21.0 | 8.66 / 0.40 | 7.6 / 3.7 | 11.7 / 4.0 |
| 100k files | 554.7 / 294.2 | 271.54 / 1.44 | 69.6 / 31.2 | 108.3 / 31.5 |
| 1M files | 5,225.2 / 2,177.1 | 2,610.84 / 1.76 | 675.4 / 291.4 | 1,060.0 / 292.0 |
| 1M extents | 977.3 / 1,518.3 | 0.98 / 1.14 | 50.8 / 58.9 | 51.0 / 59.1 |

Times in µs. Stats includes stat of the written inode, usage and log stats.

| Fixture | Step guard p50 | Guard max | Admission p50 | Admission max | Stats p50 |
|---|---:|---:|---:|---:|---:|
| 10k files | 7.8 / 6.6 | 52.3 / 142.0 | 9.9 / 7.4 | 112.2 / 54.4 | 0.19 / 0.14 |
| 100k files | 13.9 / 8.1 | 116.1 / 54.3 | 15.6 / 11.3 | 106.1 / 264.3 | 0.28 / 0.18 |
| 1M files | 20.2 / 13.1 | 217.6 / 4,115.1 | 17.2 / 14.5 | 4,084.8 / 840.5 | 0.36 / 0.20 |
| 1M extents | 22.5 / 16.1 | 4,101.9 / 8,057.8 | 112.5 / 87.9 | 4,407.7 / 12,243.5 | 0.56 / 0.25 |

The removed namespace copies ran on open and in first-step setup
outside the guard. Format 3 still follows the inode chain, builds the
name index, checks parents and walks the trees and proofs to establish
ownership and free slots. Separately timing ordinary mount after native
assembly gave 17 / 7, 380 / 250, 3,868 / 1,840 and 722 / 554 ms in row
order. These controls include validation and mount setup. They vary
independently of logged open.

The million-extent logged open was slower and used 8 MB more for
subtree counts. Admitting a truncate to half that file fell from
242.6 to 0.31 ms. Installation still releases each removed mapping
and proof outside the guard.

### Logged open profile

Instrument the `shora_fs_log_scale extents 1000000` driver across
the parent (fdd425b), the first build with the sparse overlay
(`overlay` in the CSVs, never published) and the updated tree walk. Run the three
processes together in [two batches](evidence/shorafs-log-open.csv)
on a shared host. Each time is a median over four fresh opens of
the same clean fixture per process. Split process CPU at fence
open and base reset. Sample PCs and scalar operator new call sites
on a separate open with the session on the stack.

| Per open | fdd425b | Overlay | Updated |
|---|---:|---:|---:|
| Wall ms, batches 1 / 2 | 671 / 411 | 680 / 420 | 552 / 334 |
| Fence CPU ms | 203 / 114 | 192 / 115 | 189 / 111 |
| Base CPU ms | 471 / 300 | 487 / 309 | 361 / 224 |
| Allocations on opening thread | 1,750,543 | 1,752,525 | 752,525 |
| Index hits during reset | 3,967,275 | 3,967,275 | 1,201,647 |
| Subtree block searches | 0 | 1,000,000 | 6,836 |
| Ownership map searches | 0 | 1,000,000 | 1,000,000 |

All three loaded a million nodes, zero proof slots and 32,730
index pages. Of 273 CPU samples on the overlay build, 57 landed in
`decoder::u8` and 21 in hardware CRC.
Both older versions allocated a pair of CRC endpoints per
mapping even when unused. Check the proof requirement directly,
reuse the last verified index leaf and the leased zone reports,
and remember the last subtree block. Keep all 1,954 blocks
(8.08 MB) for range queries. The earlier 541 ms gap did not repeat.

Batch 2 also used the root total at verified EOF. After 64 single-page
steps, half-file truncate admission took 112.1 / 0.132 / 0.077 ms
in column order. Three separate runs of the updated benchmark took
47, 66 and 57 µs. Each visited 20 nodes, down from 40. Check one
page and one inode per step and one search path for this truncate.

Logged open tracks one physical run per occupied 128 MiB interval.
A gap converts the run to exact page bits until the interval fills.
`shora_fs_log_scale ownership 28` feeds the checker 28 decimal TB
in adjacent runs up to 8 MiB. The 208,617 intervals used 16.69 MB
of glibc heap and no bitmap. This excludes the rest of mount.
Simultaneous gaps in every interval can still need 855 MB of
bitmaps plus the interval records.

### Packet wait trace

Run `python3 tests/integration/shorafs-log-dispatch.py "$bin" --delayed
--rounds 1 --wait-trace waits.csv`. Use the same dispatch probes on
both revisions. [Request rows](evidence/shorafs-log-waits.csv) cover
three 40-operation bursts per workload, seed 4701, in parent/child,
child/parent, parent/child order. One leg, 20 ms delay, shared disk.
Each cell gives median / p99 in ms. The remainder subtracts the
callback's log fsyncs and the part of guard acquisition spent behind
worker log fsyncs. It includes transport and scheduling.

| Operation | fdd425b | Overlay | Parent remainder | Child remainder |
|---|---:|---:|---:|---:|
| Overwrite | 176.2 / 727.5 | 169.4 / 1,051.4 | 0.73 / 16.67 | 0.44 / 13.69 |
| Create | 177.4 / 611.0 | 255.6 / 727.3 | 0.65 / 3.86 | 0.68 / 49.71 |
| Append | 170.1 / 556.2 | 271.6 / 1,096.5 | 1.45 / 10.42 | 0.44 / 22.46 |

Log fsyncs accounted for 99.33% / 99.38% of total time. Of 705
requests over 100 ms, 704 spent at least 90% there. In 13 / 23
operations a worker log flush overlapped a guard wait. The longest
create spent 1,690 ms flushing its leg and 778 ms acquiring the guard,
including 684 ms of worker log flushes. A worker can also commit a
write before its sync callback. No request flushed a member or retried
for credits. The trace separates the priority wait after locking
from `retry_ns`, the wait for the worker after a refusal. The
`credits` and `segment` controls check metadata and ring refusals
and handoff after one and two turns respectively.

With `--hold` the first member barrier stayed blocked through all 120
operations on each revision. Every operation completed three log
flushes. Delay overlap is concurrent time. These results point to
shared storage timing variation. They cannot reconstruct the earlier
runs or exclude a smaller CPU or scheduling effect.
