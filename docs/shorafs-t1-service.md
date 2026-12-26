# Small random-write service in shoraFS

[Paired tests at 95% occupancy](s6-staged-pairs.md) · [中文实测](s6-staged-pairs.zh-CN.md)

A 512 MiB file staging area reached 10 MiB of dirty data in the first
S6 T1 run. The limit was set by scheduling. On stages of at least
16 MiB, background service starts at an initial 8 MiB watermark or
100 ms of age. A foreground writer assists when the outstanding backlog
reaches the watermark plus 2 MiB. Both maintenance and foreground work
take the same filesystem guard.

In that [first RAID10 run](evidence/s6-hc620/checks.csv), 1,868
file-stage publications were proactive and 2,386 were foreground
assists. The run reported matching 240,721
file-stage slot reads and writes, no hard-capacity pressure and no
staging failures. The independent 512 MiB RAID stage peaked at 156 KiB.
A scattered publication contains at most 64
ranges, typically 256 KiB for isolated 4 KiB writes. The estimator
in the original hardware run (`66b758c`) ignored publications below
512 KiB. The observed estimate
remained zero and the longest sync spent 1518.6 ms draining data.
Increasing the backlog can leave more work for that final sync.

The current estimator adds the bytes and active time of successful
publications until they cover at least 512 KiB. It excludes idle time
and failed attempts and starts a fresh sample after each update.
It caps sample time at 10 s, bounds cost to 1–100 ms/MiB and gives
each subsequent sample weight 1/8. The 100 ms target still selects a
4–8 MiB trigger. The staging regression interrupts a 508 KiB sequence,
retries the last 4 KiB and checks the complete file after loss of T1.
This correction is separate from the experimental watermark below.

## Space for the first busy drain

Reducing the dirty threshold also used to delay proactive relocation.
At an 8 MiB threshold and exactly 8 MiB dirty, a new, busy queue could
start a funded move with up to 20 MiB left after paying for the live
bytes. At 4 MiB, both the backlog and its allowance shrank, leaving
only 12 MiB. A sync could then reach the reserve floor before the
worker had a chance to move the data.

The first busy turn in a pipeline now allows two 8 MiB windows plus
the existing 2 MiB worker and 2 MiB pressure margins. Count the
threshold once in the backlog and subtract completed drain bytes
from the extra allowance. A short queue that aged out keeps the
smaller allowance. After a reset with no new writes, the worker
protects only the remaining backlog and its next drain. The checks
for a funded victim, minimum gain, journal budget and final live
data audit still apply. This changes when a move may start. It does
not increase the dirty threshold or reserve 20 MiB permanently.

The [regression](../tests/fs/gc_test.cpp) delays one staged read to
select the 4 MiB threshold. It checks the initial move, a second
turn with no new writes and recovery after interruption with a
member missing. The [four initial large-volume trials](evidence/s6-gc-lead/README.md)
found no sync lasting a second with this change, but 33 foreground
writes waited at least a second. Those trials predate the extent
scan optimization. The larger comparison uses the `lead` schedule
in [shorafs_pairs.py](../benchmarks/shorafs_pairs.py). Check foreground
write waits and sync waits separately, since an earlier move can
transfer work from one to the other.

## Optional packed edit cache

Use `--stage-tree-cache` with a writable Format 3 mount, `--pipeline-writes`
and `--stage PATH BYTES` of at least 1 MiB. The library entry point is
`enable_staging(device, true)`. The existing scheduling, slot reads,
large-write bypass, scratch capacity, on-disk format and recovery
contracts stay in effect. The default is off.

During one packed edit, shoraFS can revisit the same paths for lookup,
deletion, rebalancing and insertion. Cache up to 2048 verified decoded
original mappings during that edit. The cache starts after placement,
so any placement-time GC already finished. Pending changes take priority,
and the cache goes away on return or exception. A retry begins afresh.
Keep the original mapping in the index when the final node agrees in
every field and the transaction has no other write to the same slot.
This includes comparison of addresses, generation, CRC, proof, child
links and height, even when the slot was freed and reused within the edit.
The `edit_hits` and `unchanged_nodes` counters measure path reuse and
elided publications. The owner still drains all data and calls the native
flush before acknowledging sync. Recovery uses HDD members alone.

The cache uses bounded temporary RAM per packed edit. It is independent
of the existing 4 KiB split-proof cache, clean read cache, file-stage
slots and RAID stripe stage. Existing 64-range, 256-record and 4 MiB
pack limits stay in force.

The [staging tests](../tests/fs/staging_test.cpp) cover a missing scratch
device, a later corrupt slot, a failed incoming write and retry. The cached
publication case exercised 1,056 recovery checks across 22 fault sites.
The [mounted test](../tests/integration/shorafs.py) rejects incompatible
options before creating scratch. It also updates a 5 MiB file twice with
64 disjoint ranges each time, syncs, discards scratch and compares every
byte after reopening the HDD members in reverse order.

## Local comparison

Enable the benchmarks option and build
[`shora_fs_t1_service`](../benchmarks/shorafs-t1-service.cpp).
Run it without arguments for 4 GiB in reversed order on the second
trial, or use `--full` for one pair of 32 GiB trials. Both write CSV
to stdout. The simulator uses four sparse native v9 RAID10 members,
256 MiB physical zones, 64 KiB units, 512 MiB file and RAID stages,
a 64 MiB split cache and a 65536-page index budget. The volume has
156 logical zones (78 GiB before reserves). The ordinary read
cache is disabled. Initial zeroes go through the regular array writes.
The simulator elides zero data pages.

Each phase issues 8192 overwrites of 4096 bytes and syncs once. Odd
phases also offer one maintenance step every 64 requests. All trials
start with MT19937 seed 47011. A single owner includes every maintenance
step and final sync in the measured throughput. Before verification,
drop both stages and all unflushed device state. Read the entire file
back from the four members, checking every byte against the final stamp
at that offset.

The simulator excludes fio queue depth, FUSE dispatch, Optane latency,
HDD seeks and sustained high-occupancy GC. The run takes place on a
shared host. Time-based decisions, CPU load and checkpoints can affect
the timings. Each row measures one phase. `pending_bytes` is the backlog
before sync. `peak_bytes` is cumulative per mount. Aggregate IOPS divide
all requests by their total elapsed time including sync. The sync columns
show the median and maximum across the measured syncs.

## Isolating the mechanisms

The [32 GiB prototype trials](../benchmarks/results/s6-t1-service-ablation.csv)
used the same request trace. Each row below combines four phases. The
last column counts completed checkpoints during the phases.

| Policy | IOPS | Sync median ms | Sync max ms | Slot reads | Tree slot loads | Metadata MiB written | Checkpoints |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| original | 13448 | 226.4 | 296.1 | 32763 | 512856 | 110.92 | 1 |
| watermark | 11161 | 178.3 | 260.3 | 32764 | 598398 | 112.05 | 1 |
| gather | 14745 | 193.7 | 262.6 | 31920 | 512856 | 110.92 | 1 |
| memo | 9800 | 236.7 | 532.2 | 32763 | 410484 | 110.92 | 1 |
| memo+skip | 17835 | 150.7 | 268.8 | 32763 | 410484 | 107.92 | 1 |
| all | 16133 | 156.8 | 304.0 | 31879 | 419861 | 112.11 | 1 |

* `watermark` starts at 2 MiB. Successful passes are pooled into samples
  of at least 256 KiB. An exponential service-cost estimate (one eighth new weight,
  samples bounded to 1..1000 ms/MiB) targets 100 ms with a 1..8 MiB
  watermark. Foreground headroom is one quarter
  of the watermark with a minimum of 512 KiB.
* `gather` sorts up to 64 selected pages by scratch slot and groups
  consecutive physical reads up to 64 KiB. Each CRC is verified before
  scattering the pages into the unpublished buffer.
* `memo` reuses verified paths. `memo+skip` also omits unchanged tree
  nodes. `all` combines the three prototypes and unchanged-node elision.

Only `memo+skip` is exposed by the new option. The experiment observed
20% fewer tree slot loads and 37082 unchanged nodes with this policy.
Data writes, packed range counts, file-stage slot reads and checkpoints
matched the original policy phase by phase. Gathering saved 843 of
32763 scratch reads. The watermark trial increased tree slot loads.
All six trials recovered the full file without either staging device.
The sample sizes are too small for a hardware tail-latency conclusion.

## Replaying the shipped option

The [independent comparison](../benchmarks/results/s6-t1-service.csv)
runs the exposed option and its original baseline in one binary. The
last column counts checkpoints. Both cases completed cacheless full-file
verification on both volumes.

| Profile | IOPS | Sync median ms | Sync max ms | Slot reads | Tree slot loads | Metadata MiB written | Checkpoints |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 32768 MiB original | 8821 | 374.0 | 518.5 | 32763 | 512856 | 110.92 | 1 |
| 32768 MiB cached | 16757 | 171.2 | 241.3 | 32763 | 410484 | 107.92 | 1 |
| 4096 MiB original | 12681 | 180.5 | 319.1 | 65400 | 581576 | 69.41 | 0 |
| 4096 MiB cached | 18078 | 130.1 | 215.2 | 65400 | 492244 | 62.45 | 0 |

The 32 GiB replay matched the earlier original and `memo+skip` trials
phase by phase on tree slot loads, decoded path hits, skipped nodes,
metadata bytes, data bytes and checkpoints. Timing varied on the shared
host. Keep the option explicit pending target-system QD1, QD32 and
high-occupancy tests.

### Integrated replay

A [second comparison](../benchmarks/results/s6-t1-service-replay.csv)
used the Clang 18 release build at `410375d` on the shared host. The
4 GiB and 32 GiB traces passed full readback after losing both tiers.
The request counts, scratch reads, packed runs, range counts, HDD data
bytes, edit hits, skipped records and checkpoint counts agreed with
the previous comparison in all 24 phases.

| File | Path reuse | IOPS | Sync median ms | Sync max ms | Slot loads | Metadata MiB |
|---|---|---:|---:|---:|---:|---:|
| 32 GiB | Off | 8,874 | 341.5 | 449.5 | 513,871 | 111.09 |
| 32 GiB | On | 10,085 | 266.8 | 384.4 | 410,484 | 107.92 |
| 4 GiB | Off | 14,590 | 143.8 | 231.2 | 581,564 | 69.41 |
| 4 GiB | On | 30,395 | 76.2 | 92.0 | 492,244 | 62.45 |

In the second 32 GiB control run the worker completed one additional
publication before sync. Its slot loads and metadata bytes also changed
slightly. The two comparisons agree on fewer tree loads. The magnitude
of the elapsed-time change varied substantially.
