# Logged session write-back

[Simulator](../benchmarks/shorafs-logged.cpp) for
[RFC 0047](rfcs/0047-durable-write-back-log.md#budgeted-drain-stage-4-subset).
Enable `--benchmarks=y` in release mode and run `shora_fs_logged`.
The [CSV](evidence/shorafs-logged.csv) includes a baseline using the
same driver and write counters with the merged library at `d542c02`.
Budget 0 drains fully. Both builds also ran 12 and 64-page steps.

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
12 writes. Both 32 and 64 cost 14. Use 64 (256 KiB), the full ticket
here, as the default budget and cold target. Keep stripe alignment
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
