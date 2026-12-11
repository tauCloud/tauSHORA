# Development roadmap

Status: 2026-12-11. This page records where the stages stand. It promises no dates and no performance
numbers before hardware measurements. [Implementation status](implementation.md) and
[VM validation](vm-validation.md) hold the measured results.

## Stages

Work is organised in stages. S0 cleaned up the repository: the legacy logical engine, old formats
and the CMR-only laboratory were removed, and modules, naming, formatting, static analysis and CI were
reorganised. S1 is the performance foundation: write-back durability, the journal and asynchronous
I/O, specified by [RFC 0023](rfcs/0023-write-back-journal-and-async-io.md). S1 is accepted only by
the HC620 runs of S1-20.

## S1: delivered increments

S1-1 to S1-16 and S1-19 are delivered on branch `s1`. Section 11 of RFC 0023 gives each increment's
scope, tests and acceptance; the "as delivered" notes in its sections 4–8 record deviations.

| # | Increment | State |
|---|---|---|
| S1-1 | Exception-free core error model and the freestanding core check | Delivered |
| S1-2 | Volatile device caches, FUA and power-cut policies in the simulator | Delivered |
| S1-3 | Timing model and exact I/O counters (`shora_native_model`) | Delivered |
| S1-4 | Journal format: codec, scan with resync, merge with proof of loss | Delivered |
| S1-5 | Journal runtime: rings, group commit, epochs, recovery reader | Delivered |
| S1-6 | Deferred publication for `paged_index` | Delivered |
| S1-7a–e | Native format v8, in-place zones and band allocator, journaled zone deltas and replay, tails only at checkpoints, journaled block-map deltas | Delivered |
| S1-8a1, S1-8a2 | Journaled band releases; the write-back contract for native arrays and D8 `per_request_durability` | Delivered |
| S1-8b | The write-back contract for pools and translated volumes | Delivered |
| S1-9 | `io/` queue interface: inline, thread and simulated queues | Delivered |
| S1-10 | io_uring queue backend | Delivered; null_blk VM run pending |
| S1-11 | Lock split, ranked locks and the commit thread | Delivered |
| S1-12a | Pipelined writes through per-zone tickets and admission budgets | Delivered |
| S1-12b | Write-back staging with the 50 ms staging timer; the lab write buffer removed | Delivered |
| S1-13 | Background recovery remap | Delivered |
| S1-14 | GF-table parity; documents the CRC-only rule for normal reads (in force since S1-8a) | Delivered |
| S1-15 | Parallel member reads without holding L4, `stripe_cache`, read-ahead, RAID10 copy choice | Delivered |
| S1-16 | Asynchronous ublk lab: one `volume_request` per tag | Delivered; VM acceptance pending |
| S1-19 | Documentation (this page, [architecture](architecture.md), [durability](durability.md)) | Delivered |

## S1: not done

| # | Item | State |
|---|---|---|
| S1-17 | Journal entries for job progress, so rebuild, maintenance and balance stop publishing checkpoints | Optional; not done |
| S1-18 | Stripe intents, so recovery can adopt verified stripes instead of remapping them | Optional; not done |
| S1-20 | HC620 acceptance: fio raw `zbd`, XFS and Btrfs on RAID0/10/5/6, run on real hardware by the supervisor | Pending |

VM acceptance runs still pending:

- **S1-10**: `tests/integration/linux-zoned.py --require-uring` on null_blk in the VM, with the core
  built with `--uring=y` ([VM guide](../scripts/vm/README.md)).
- **S1-16**: `tests/integration/ublk-async.sh` on zoned Btrfs (baseline kernel) and zoned XFS
  (enhanced kernel), including its fsx and fsstress smoke runs and the killed-daemon check, plus the
  regression scripts listed in [VM validation](vm-validation.md#asynchronous-ublk-export-rfc-0023-s1-16-not-yet-run).
  No PASS is claimed until their logs are recorded.

## Deferred until after S1-20

RFC 0023 records these for after the HC620 runs (section 13 and the "as delivered" notes):

- **Encode outside the zone lock.** A write encodes its stripes, computes shard CRCs and copies them
  into member runs while holding its zone's lock (39–107 µs per 64 KiB-unit stripe on one core since
  S1-14). Moving the encode out of the lock waits until S1-20 shows contention on a zone (5.2).
- **Non-blocking FUA and FLUSH in the ublk lab.** A FUA write or a FLUSH currently stalls its whole
  ublk queue while it commits. Such tags should complete once their target is durable while new tags
  start, and an eventfd signalled by the array should replace the 100 µs poll (7.5).
- **Measurements on HC620**: how much the queue stall costs, and how RAID10's per-shard copy choice
  behaves on real disks.
- **Array-wide overlay memory budget.** Each deferred index bounds its own overlay, but nothing
  bounds their sum (about 15 MiB per block map at 4,096 dirty pages).
- **`zone_write_depth > 1`.** S1 keeps one write in flight per member band with large transfers;
  zone write plugging on newer kernels is to be measured first (open question 2).

Also open in RFC 0023 section 13: the default `logical_max_active` for unlimited devices (128), the
recovery read amplification of a large journal ring, the 30 s checkpoint timer that the RFC specifies
and the code does not implement, and the CLI flag for `accept_journal_loss`, which is not wired.

## S2 and later

S2 is an experimental stage, not a set of product commitments:

- **CMR experiments.** Measure whether the conventional zones at the start of an HM-SMR disk can
  serve as a durable staging tier for small writes when no non-volatile cache exists. The harness for
  experiments C1–C6 is in [benchmarks/cmr](../benchmarks/cmr/README.md) and has not run on real disks
  yet. Its results also inform deferred S1 questions, such as asynchronous or pipelined commits (RFC
  0023 open question 7).
- **Cache layer.** A cache tier with RAM and non-volatile (SSD or Optane) implementations, under the
  same rule as today: HDD members remain the only durable authority.

Later stages plan shoraFS, a copy-on-write filesystem designed for HM-SMR and built on the native
zoned RAID layer. It has no design document in this repository yet. Remote block export and the
native object and extent API are not scheduled.

## Release gates

These requirements from the original plan still apply to any release, whatever the stage:

- **Durability.** Every acknowledged durable write survives within the advertised fault model, and
  unacknowledged writes never corrupt other data. A crash is injected at every persistence boundary
  and the result compared with an independent reference model. Hardware power-cut tests are required
  before durability claims for real disks; a clean daemon exit or a process kill does not emulate
  volatile device-cache loss.
- **Assembly.** HDD-only assembly with an empty host configuration and all external caches absent.
  Missing or corrupt metadata copies, foreign or duplicate members and divergent epochs are rejected
  or resolved by documented rules.
- **Layouts.** Mirror, RAID5 and RAID6 each pass crash plus member loss up to their budget,
  reconstruction, rebuild during foreground I/O, and scrub.
- **Filesystems.** Zoned Btrfs and zoned XFS (enhanced kernel) on native volumes; ext4 and XFS on
  translated volumes; growth through the qualified path in [compatibility.md](compatibility.md).
- **Tooling.** ASan/UBSan and ThreadSanitizer runs, fuzzing of on-media parsers, and privileged
  suites that refuse undesignated devices.

## Performance evaluation

Compare native single-disk access, tauSHORA layouts and translation against an appropriate
dm-zoned baseline, and record each layout separately. Do not compare redundant storage with
unprotected disks without stating the cost. Measure sequential streams across one and many zones,
random reads, small writes through translation, mixed I/O, tail latency, CPU per I/O, memory, write
amplification, recovery time and foreground latency during rebuild. Report logical and physical bytes,
cache size, warmup, run length, firmware and geometry, and include steady state after caches fill and
reclaim starts, not only initial ingestion.

## Documentation policy

English is the source language for design documents, RFCs, API documentation, comments, command
help and error identifiers. Chinese companions use `.zh-CN.md` and link back to the English
document, which is authoritative. On-disk format and recovery rule changes are recorded in versioned
specifications and test vectors.
