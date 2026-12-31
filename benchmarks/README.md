# HC620 hardware acceptance

The [S1.5-C run sheet](hc620/README.md) covers read-only disk inspection,
sparse-file layout checks, generation of unbound fio jobs and scoring the
three-repetition short matrix. [Single and four-drive media rates](../docs/hc620-media-ceiling.md)
are available with [per-job results](results/s15-hc620-media.csv).
The [four native raw layouts](../docs/hc620-raw.md) have [24 measured jobs](results/s15-hc620-raw.csv).
The [retest](../docs/hc620-raw-retest.md) adds [per-job memory and disk activity](results/s15-hc620-raw-retest.csv).
The [filesystem measurements](../docs/hc620-filesystems.md) include
[per-job throughput, latency and disk counters](results/s15-hc620-fs.csv) and the
[full short matrix](results/s15-hc620-short.csv) for all four layouts.
The [dm-zoned follow-up](../docs/hc620-dm-controls.md) compares sequential
I/O with and without dm-cache and includes [cached random IOPS and latency](results/s15-hc620-dm-summary.csv).
The [RAID10 retest](../docs/hc620-raid10.md) records [per-member traffic and latency](results/s15-hc620-raid10.csv)
for three new raw, XFS and Btrfs rounds. The original matrix remains intact.
The [translated RAID10 experiment](../docs/hc620-steady.md) compares cache
admission and volatile batching under random overwrite, including
[per-job counters](results/s15-hc620-steady.csv) and
[latency and rate summaries](results/s15-hc620-steady-summary.csv).
The [HC620 stall retest](../docs/hc620-stalls.md) covers both GC and non-GC writes.
Compare [whole write windows](results/s15-hc620-stalls-windows.csv),
[per-job timing](results/s15-hc620-stalls.csv) and [phase summaries](results/s15-hc620-stalls-summary.csv).
The [non-GC investigation](../docs/hc620-checkpoints.md) aligns write gaps with
[checkpoint stages](results/s15-hc620-checkpoints-stages.csv) and compares
[capacity sweeps](results/s15-hc620-checkpoints-windows.csv) and [short probes](results/s15-hc620-checkpoints-jobs.csv).

The [combined batch](../docs/hc620-batch.md) records extended sequential jobs,
foreground reads during replacement and three matched cache rounds per size.
The [completion queue retest](../docs/hc620-queue.md) separates ublk result
submission, checkpoint I/O waits and fio's final drain.
See the [CMR decision](../docs/hc620-cmr.md) and [file cache comparison](../docs/hc620-file-cache.md).

## Stage 1 write log

Build the standalone [RFC 0047](../docs/rfcs/0047-durable-write-back-log.md)
media benchmark in release mode.

```sh
xmake f -P . -m release --benchmarks=y
xmake build -P . -j 3 shora_write_log
xmake run -P . shora_write_log
xmake run -P . shora_write_log --file
```

The default uses `memory_device` with a shared simulator scheduler for
one and two legs. The additional `ram-independent` mirror gives each
leg its own scheduler and enables concurrent member I/O. `--file` uses
new temporary regular files under the system temporary directory. Set
`TMPDIR` to choose the filesystem. The file adapter uses a write and
flush for FUA. It does not request parallel dispatch.

Each case explicitly selects both 512 and 4096 bytes, shown in
`log_block`, regardless of the backing filesystem. Depth counts
separate mutations per commit. Run one-page writes at
depths 1, 8 and 32 and 16- and 256-page writes at depth 1. Each mutation
includes a 128-byte metadata item. Each run uses five
8 MiB segments and releases through the latest commit every 20 groups.
Exclude format, open and 20 warm-up groups. Each CSV row reports
process CPU in microseconds per commit across threads, elapsed append
and commit percentiles in microseconds, user MiB/s and mean adapter
calls per commit on the indicated leg. The CPU, throughput and call
counts include periodic release. The latency samples exclude it.
FUA counts as one adapter call. Per-leg bytes per payload byte include
frames, PAD and segment headers in `ring_bytes_per_byte`. The
`total_bytes_per_byte` column adds both commit and release head writes.
These are adapter transfers. Filesystem and device write amplification
can change the physical byte count.
The 256-page case measures the media codec with inline data. The
proposed filesystem would normally send a write that large to HDD.
These runs include no filesystem replay, destage or physical power cut.

## Checkpoint placement

A new standalone translated volume accepts an optional
`--map-reserve-mib N` after its block count in either `block-create` or
`block-create-packed`. The default is zero. Each MiB reserves 256 extra
4 KiB index pages **per member** from conventional metadata space. Provision
at format time only. This consumes room otherwise available to other indexes
and increases minimum replacement geometry. Inspect `mapping_total_pages` with `block-inspect`. It does not expand an existing
volume, change its logical capacity or extend the journal.

With `--benchmarks=y`, build `xmake shora_checkpoint_placement`. Run
`shora_checkpoint_placement EXTRA_MIB SEED` with 0 or 256 and seeds 47011,
47012 and 47013. The [results](results/s3-checkpoint-placement.csv) compare
the previous first-fit library (the queue retest build) and the current
library. Both run the same benchmark, including the same arena size within
each pair. There is no hardware I/O. The test uses the deferred index on
two simulated metadata members, writes and verifies each capture and
scrubs the resulting tree.

For the 16 GiB logical map the minimum arena is 66,709 pages. In each of
the first four phases, 61,440 shuffled 64 KiB writes populate another
3,840 MiB. Phase 5 overwrites 256 MiB with shuffled 4 KiB writes.
Check for publication every 256 bulk or 8,192 small writes, on exhaustion
and at every phase end. The run target is 192. `extents` counts disjoint
ranges before splitting at 1 MiB. `max_writes` models the largest split
request count per member in a capture. Medians across the three seeds are
shown below.

| Policy | Extra MiB per member | Publications in phases 1–4 | Phase 4 extents | Phase 5 extents |
|---|---:|---:|---:|---:|
| First fit | 0 | 379 | 70,986 | 769 |
| Current | 0 | 379 | 70,986 | 349 |
| First fit | 256 | 97 | 6,667 | 123 |
| Current | 256 | 66 | 2,895 | 19 |

A longest-free-range trial exhausted contiguous space early in tight maps.
At seed 47011 it raised phase 4 extents from 70,986 to 79,256. The current
policy keeps first fit for scattered updates in those arenas. The extra
space accounts for most of the publication reduction. At a fixed 256 MiB
reserve the placement change alone reduced the median from 97 to 66.
This replay isolates metadata work. It omits SMR payload I/O, journal
occupancy, elapsed-time commits, queue contention and physical flush
latency. Repeat the hardware runs before drawing latency conclusions.

# Reclaiming conventional-volume workload

`block-steady` measures a finite, verified workload on fresh regular-file zoned
emulators. It does not measure physical HM-SMR devices, kernel ublk throughput,
cold-media recovery, or a production latency guarantee.

Build with the repository's pinned xmake and a supported compiler:

```sh
xmake f -m release --benchmarks=y --sanitizers=n
xmake -j2 shora_block_steady
python3 benchmarks/block-steady.py build/linux/x86_64/release/shora_block_steady > steady.jsonl
```

The Python runner creates a private temporary directory per profile. It removes
successful fixtures and retains a failed fixture for investigation. All members
are newly created regular files; no existing member or block device is opened.
`--directory PATH` selects the parent filesystem. Each profile runs in its own
process. Defaults cover mirror, RAID5 and RAID6, with no optional record cache
and with a 64-slot disposable cache. Use `--layout` and `--cache-slots` to select
profiles, and `--warmup` / `--operations` to set finite run lengths.

Every member has six 1 MiB physical zones plus 64 MiB of conventional metadata
reservation. Native placement uses five virtual zones, 4 KiB stripe units and
paged checksums. The conventional volume uses checkpointed format v3 and has
320 logical 4 KiB blocks for mirror or 640 for RAID5/RAID6. All logical blocks
are initialized and remain populated. This is 100% **logical-volume occupancy**;
the native spare, block GC headroom, record framing and parity remain reserved.
It is not 100% utilization of physical file capacity.

After initial population, a fixed-seed uniform-address workload performs 75%
4 KiB overwrites and 25% reads. Warmup lasts at least 1,500 operations and four
reclaimed segments. A configured cache must also receive at least four times
its slot count in writes. Measurement then runs 3,000 operations by default and
must include further reclamation. Every deferred write drives GC with a
256-record scan / one-record copy quantum. Write latency includes every such
quantum and retry needed to acknowledge that write.

JSONL records contain the binary/source hashes and host environment, measured
operation counts and wall time, write/read p50 and p99 latency, maximum write
latency, GC deferrals/copies/reclaims, bounded index-cache page counts, process
RSS and 500-operation time/reclaim windows. Latency sample buffers are allocated
and initialized before the initial measured RSS sample. RSS includes the test
process and its oracle; it is sampled every 256 operations and at the end, so
short-lived intermediate peaks may be missed. The separate process peak includes
setup and post-measurement validation. Neither RSS number establishes memory per
TiB or a bound at every supported geometry. GC copy counts exclude parity,
metadata, pointer journals and cache writes; they are not physical write
amplification.

Reads compare against a versioned independent oracle. Payload generation and
that comparison execute inside measured operations; these are verified pipeline
measurements, not isolated device service times. The final flush is included in
total wall time but not in per-request latency samples or the time windows.
After measurement, the cache is detached, all logical blocks are verified from
members, and a full scrub runs. All adapters are then closed and the members
reopened without the optional cache. Every block must match again and clean v3
recovery must decode zero historical records before a result is emitted.

The host page cache remains warm and filesystem `fsync` behavior is part of the
result. Report the filesystem, kernel, compiler, concurrent host activity and
run length with any numbers. Four warmup reclaims demonstrate repeated reuse;
they do not establish statistical stationarity. Inspect the windows and repeat
runs before attributing differences to caching or changing performance targets.

# Native timing model (RFC 0023 S1-3)

`native-model` runs native and translated workloads on in-memory simulated
members wrapped in `timed_device` / `timed_zoned_device`
(`include/tau/shora/device/timed_device.hpp`). It reports two kinds of numbers,
and neither is a hardware measurement:

- **Exact counters** (`"exact"` in the JSONL): command counts of the engine's
  member I/O during the measured phase: member flushes, FUA writes, CMR
  (metadata) and SMR (data) write commands and bytes, reads issued during writes,
  zone commands and zone reports. As of S1.5-B, `checkpoints` counts full
  publications only. `journal_transactions` counts successful nonempty commits,
  `journal_groups` counts their logical groups once regardless of replica count.
  A capture superseded by a full checkpoint contributes only to `checkpoints`.
  Historical `checkpoint_sequence` deltas can include both types of publication.
  `groups_per_flush` divides all groups in the measured phase by explicit workload
  FLUSHes, or is null when there are none. It includes groups triggered by
  internal operations. `dirty_flush_waits` and `fua_requests` count successful
  array waits. `fua_writes` counts member commands. Queue fields count actual
  queue creations over the engine lifetime, including setup and any fallback
  from io_uring. The timing model's devices use inline queues.
- **Timing model** (`"model"`): virtual time from a deterministic clock per member
  (RFC 0023 10.4): 240 MiB/s transfer, 8 ms for a CMR↔SMR switch or any
  non-sequential access, 4.2 ms rotation for a FUA write or a flush with dirty
  data, and 0.1 ms per drive command. It ignores drive caches, firmware and the
  HBA, is calibrated only against the single-disk 231 MiB/s, and is used for
  trends and relative comparisons, never for S1 acceptance. Seeks are split into
  `readback_seeks` (a read of one of the disk's last 64 writes) and `other_seeks`.

Members overlap as `member_phase` runs them on independent Linux members:
commands issued in increasing member order start together; a command for a
lower member index than the previous one waits for every issued command, and
the driver waits for everything at the end of each request. Timed devices report
no independent member I/O, so the engine issues all commands from one thread and
the output is bit-for-bit reproducible. Both views of a member share one flush
domain, as with `linux_zoned_device`, so the engine takes the same shared-flush
commit path it takes on HC620 members. Host CPU time is not modelled. A command
is counted and charged only after the forwarded simulator call succeeds.

The SMR view follows the Linux adapter's command pattern rather than the
simulator's: a `write_run` is one write command of any size (the adapter accepts
up to 64 MiB) plus one flush when durable, and a `verify_run` is one read. The
adapter sends durable runs with `RWF_DSYNC`, which a FUA-capable drive may serve
as a FUA write; the model charges a write and a flush instead.

Zone reports are reported twice:

- `engine_zone_report_calls`: every `report_zones`, `report_zone` and
  `nonempty_zones` call the engine makes;
- `drive_zone_reports`: the `BLKREPORTZONE` commands the Linux adapter would send
  for them: one per `report_zones` and `report_zone`, none per `nonempty_zones`
  (answered from its cached inventory), one hidden report per `write_run` and two
  per `manage_zone` (before and after). Only these cost model time. Since S1-10
  the Linux adapter trusts its submitted write pointer and no longer reports
  before every `write_run`, so the model overstates that cost; since S1-12a
  foreground stripes are written through the io queues, not `write_run`.

## Known biases

- **Optimistic for the S1-3 baseline engine.** Every member loop is modelled as parallel,
  including serial loops outside `member_phase` (`read_stripe`, the
  `ensure_band` report loop, `reclaim`, the zone close loop and the
  `checkpoint_store` repair and scrub loops). On hardware these run one member
  after another, mostly costing 0.1 ms commands per member, plus seeks for
  `read_stripe`. Moving them into `member_phase` or the `io/` queues later will
  therefore show no gain in this model.
- **Pessimistic for read-after-write.** Every readback pays a full 8 ms seek
  because the model has no drive cache, although a drive usually serves a
  just-written range from its cache. Readback seeks are 24–39% of member busy
  time in the baseline below. Switching to `on_read` verification (S1-8a) is
  credited with savings that hardware may not deliver; check
  `readback_seeks` and the exact read counters instead of virtual latency.

## Running

The runner executes every profile twice and fails if the two outputs differ;
`--smoke` uses tiny request counts. It adds the source commit and the binary and
source hashes to the environment line.

```sh
export XMAKE_CONFIGDIR=$PWD/local/codex/xmake
xmake f -c -m release --toolchain=clang --cc=clang-18 --cxx=clang++-18 --tests=y --benchmarks=y -o build/codex -y
xmake -j16 shora_native_model
python3 benchmarks/native-model.py build/codex/linux/x86_64/release/shora_native_model > native-model.jsonl
# one profile: LAYOUT MEMBERS WORKLOAD REQUESTS FLUSH_EVERY
build/codex/linux/x86_64/release/shora_native_model raid5 4 translated 2048 0
```

Geometry: four members with 4 KiB sectors, six 16 MiB physical zones each
(capacity = zone size, 128 open/active zones), 32 MiB of CMR metadata, five
logical zones and a 64 KiB stripe unit. `verification` is the policy the
workload passes, or `null` where it uses the engine's default (`on_read` since
S1-8a, `on_commit` in the D8 build; it was `on_commit` for the baseline below). Every profile starts from a fresh array; volume creation and the
translated volume's initial fill are outside the measurement.
`queue_depth_requested` is the RFC's workload depth; `queue_depth_effective` is
the largest number of requests the driver had in flight: 16 for the sequential
workload (S1-12a), 1 for the others, which use the synchronous API.

| Workload | Requests | Definition |
|---|---:|---|
| sequential 1 MiB | 64 | From S1-12a: 1 MiB writes at the write pointer through a `volume_view` of a 4-zone volume, 16 in flight, with the engine's default verification (`on_read`), one FLUSH at the end; the model runs queued (below). Until S1-12a: `write_volume` with `on_commit` at QD1. |
| append 4 KiB, FLUSH every N | 1024 | `append_volume` of 4 KiB to one zone, `flush()` after every N appends (N = 1 and 32). |
| append-fua 4 KiB | 1024 | One FUA append per request. No explicit FLUSH. The request latency includes the durability wait. |
| 4 streams, 128 KiB | 256 | `append_volume` of 128 KiB round-robin over 4 zones (requested QD4), one FLUSH at the end. |
| translated 4 KiB overwrite | 2048 | `block_volume::write` of one 4 KiB block at a seeded uniform LBA over 4,096 populated blocks (format default, 4-zone native volume), one FLUSH at the end. |

## S1.5-B publication and durability accounting

[Full model output](results/s15-native-model.jsonl) covers 26 four-member
profiles. Each ran twice with byte-identical benchmark output. In the RAID5
4 KiB append profiles, 1,024 requests gave these measured-phase counts.

| Durability | Full checkpoints | Transactions | Logical groups | FLUSH requests | FUA requests |
|---|---:|---:|---:|---:|---:|
| FLUSH after each append | 1 | 1,023 | 1,023 | 1,024 | 0 |
| FLUSH every 32 | 0 | 32 | 32 | 32 | 0 |
| FUA on each append | 1 | 1,023 | 1,023 | 0 | 1,024 |

The [four-drive VM matrix](../docs/vm-validation.md#s15-four-drive-matrix)
measures actual elapsed times in a guest. The lab's `native_metrics` line is
cumulative over a native session, including assembly, formatting, shared XFS
metadata, and clean close when applicable. The `flush` and `fua` fields give
counts, total nanoseconds and maximum nanoseconds from entering the array's
durability wait to successful completion. They include staging drains and
commit work, exclude clean FLUSH, implicit D8 waits and zone-management
commands, and can overlap between callers. A zero count means no such wait
was observed. The guest's ublk transport and the engine's member queues are
separate layers. Enabling io_uring in the build does not force the file
emulator to select it.

## Baseline: engine at commit cfe7d0a (before the journal)

Raw rows: [`results/native-model-cfe7d0a.jsonl`](results/native-model-cfe7d0a.jsonl).
The engine sources are those of commit cfe7d0a; the run used the uncommitted
S1-3 benchmark and timed devices (`source_dirty` in the environment line).
Recorded on 2026-12-09 with the commands above: Intel Core Ultra 7 270K Plus
(24 threads), 93 GiB RAM, WSL2 kernel 6.18.40.1-microsoft-standard-WSL2,
Ubuntu 24.04.4, clang 18.1.3, xmake 3.1.1, release build. The GCC 13.3.0 build
produced identical rows.

Requests and FLUSHes are counted separately; "per request" divides by the data
requests only, and virtual MiB/s and IOPS cover the whole measured phase,
FLUSHes included. MiB/s, IOPS, latencies, seeks and the readback share are
**virtual timing-model output**; every other column is an **exact count**. The
runner's `host_wall_seconds` (about 7 s for all 20 profiles) is the only real
measurement and times the in-memory simulation, not storage.

| Layout | Workload | Requests | Virtual MiB/s | Virtual IOPS | Virtual p50 / p99 ms | Member flushes / req | Checkpoints / req | CMR bytes / data byte | SMR bytes / data byte | Reads / req | Read bytes / data byte | Engine zone report calls / req | Drive zone reports / req | Readback seeks / req | Other seeks / req | Readback seek share of busy time |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| raid0×4 | sequential 1 MiB | 64 | 19.26 | 19.3 | 51.5 / 51.5 | 8.19 | 1.016 | 0.05 | 1.000 | 8.00 | 1.03 | 8.12 | 8.06 | 8.00 | 12.12 | 31% |
| raid0×4 | append 4 KiB, FLUSH every 1 | 1024 | 0.11 | 29.2 | 34.0 / 49.9 | 8.01 | 1.001 | 134.07 | 1.000 | 4.06 | 131.06 | 0.13 | 0.13 | 4.06 | 8.07 | 24% |
| raid0×4 | append 4 KiB, FLUSH every 32 | 1024 | 0.11 | 29.2 | 34.0 / 49.9 | 8.01 | 1.001 | 134.07 | 1.000 | 4.06 | 131.06 | 0.13 | 0.13 | 4.06 | 8.07 | 24% |
| raid0×4 | 4 streams, 128 KiB | 256 | 2.51 | 20.1 | 34.0 / 79.4 | 8.19 | 1.016 | 2.32 | 1.000 | 7.78 | 3.19 | 4.06 | 8.03 | 7.78 | 11.91 | 31% |
| raid0×4 | translated 4 KiB overwrite | 2048 | 0.05 | 13.2 | 74.8 / 90.5 | 8.00 | 1.000 | 140.12 | 2.000 | 13.71 | 140.12 | 0.25 | 0.25 | 12.94 | 16.49 | 37% |
| raid10×4 | sequential 1 MiB | 64 | 15.57 | 15.6 | 61.7 / 83.0 | 8.38 | 1.031 | 0.05 | 2.000 | 9.86 | 2.04 | 8.25 | 8.12 | 9.86 | 12.25 | 34% |
| raid10×4 | append 4 KiB, FLUSH every 1 | 1024 | 0.11 | 29.0 | 33.5 / 66.1 | 8.01 | 1.001 | 70.14 | 2.000 | 4.19 | 68.19 | 0.25 | 0.25 | 4.12 | 8.19 | 24% |
| raid10×4 | append 4 KiB, FLUSH every 32 | 1024 | 0.11 | 29.0 | 33.5 / 66.1 | 8.01 | 1.001 | 70.14 | 2.000 | 4.19 | 68.19 | 0.25 | 0.25 | 4.12 | 8.19 | 24% |
| raid10×4 | 4 streams, 128 KiB | 256 | 1.57 | 12.6 | 82.6 / 82.6 | 8.19 | 1.016 | 0.38 | 2.000 | 13.56 | 2.31 | 8.06 | 16.03 | 13.56 | 15.50 | 39% |
| raid10×4 | translated 4 KiB overwrite | 2048 | 0.05 | 13.1 | 74.2 / 106.7 | 8.01 | 1.000 | 76.26 | 4.000 | 13.96 | 78.37 | 0.50 | 0.50 | 13.15 | 16.65 | 38% |
| raid5×4 | sequential 1 MiB | 64 | 13.28 | 13.3 | 76.9 / 98.2 | 8.38 | 1.031 | 0.31 | 1.332 | 12.58 | 1.63 | 8.19 | 8.12 | 12.58 | 14.94 | 37% |
| raid5×4 | append 4 KiB, FLUSH every 1 | 1024 | 0.11 | 29.1 | 33.7 / 66.1 | 8.01 | 1.001 | 101.16 | 1.312 | 4.12 | 98.50 | 0.17 | 0.17 | 4.08 | 8.13 | 24% |
| raid5×4 | append 4 KiB, FLUSH every 32 | 1024 | 0.11 | 29.1 | 33.7 / 66.1 | 8.01 | 1.001 | 101.16 | 1.312 | 4.12 | 98.50 | 0.17 | 0.17 | 4.08 | 8.13 | 24% |
| raid5×4 | 4 streams, 128 KiB | 256 | 1.78 | 14.3 | 82.6 / 99.4 | 8.19 | 1.016 | 2.41 | 1.312 | 11.57 | 3.63 | 5.31 | 10.53 | 11.57 | 14.34 | 37% |
| raid5×4 | translated 4 KiB overwrite | 2048 | 0.05 | 13.2 | 74.5 / 98.6 | 8.00 | 1.000 | 108.36 | 2.688 | 13.84 | 109.13 | 0.34 | 0.34 | 12.98 | 16.62 | 37% |
| raid6×4 | sequential 1 MiB | 64 | 15.57 | 15.6 | 61.7 / 83.0 | 8.38 | 1.031 | 0.05 | 2.000 | 9.86 | 2.04 | 8.25 | 8.12 | 9.86 | 12.25 | 34% |
| raid6×4 | append 4 KiB, FLUSH every 1 | 1024 | 0.11 | 29.0 | 33.5 / 66.1 | 8.01 | 1.001 | 70.14 | 2.000 | 4.19 | 68.19 | 0.25 | 0.25 | 4.12 | 8.19 | 24% |
| raid6×4 | append 4 KiB, FLUSH every 32 | 1024 | 0.11 | 29.0 | 33.5 / 66.1 | 8.01 | 1.001 | 70.14 | 2.000 | 4.19 | 68.19 | 0.25 | 0.25 | 4.12 | 8.19 | 24% |
| raid6×4 | 4 streams, 128 KiB | 256 | 1.57 | 12.6 | 82.6 / 82.6 | 8.19 | 1.016 | 0.38 | 2.000 | 13.56 | 2.31 | 8.06 | 16.03 | 13.56 | 15.50 | 39% |
| raid6×4 | translated 4 KiB overwrite | 2048 | 0.05 | 13.1 | 74.2 / 106.7 | 8.01 | 1.000 | 76.26 | 4.000 | 13.96 | 78.37 | 0.50 | 0.50 | 13.15 | 16.65 | 38% |

No row issued a FUA write. Reading the baseline:

- Every request publishes about one protected checkpoint, costing 8 member
  flushes on four members (two per member: the shared data-and-page flush and
  the certificate's durable write). FLUSH itself issues no I/O, so a FLUSH every
  request and a FLUSH every 32 requests give identical numbers.
- Sub-stripe requests rewrite the zone's replicated partial tail in the CMR area
  on every request: a 4 KiB append writes 70–134 CMR bytes per data byte, and a
  translated 4 KiB overwrite 76–140.
- `on_commit` verification and checkpoint page verification read back about as
  many bytes as they write. Full-stripe requests make about two zone report
  calls per member per request; about half are `nonempty_zones`, which cost a
  Linux member no drive I/O, while each `write_run` adds a hidden report.
- RAID10×4 and RAID6×4 have the same shard geometry (two data and two redundant
  64 KiB shards per stripe) and therefore identical counts.

## S1-12a: the pipelined sequential workload

The sequential workload now keeps 16 requests in flight through the asynchronous
API, and the model runs **queued** (`timing_model::set_queued`): a command
starts once the host has issued it and its disk has finished the commands
issued before it, and the host waits only for reads and zone reports (their
results feed it), for the request the driver waits for, and in `sync()`. A
request's virtual completion is when the last command issued while submitting
it ends; the engine completes one zone's writes in order. The other workloads
keep the S1-3 phase model at QD1, so their rows are unchanged.

RAID0×4, 64 requests of 1 MiB (exact counters, then virtual time):

| Engine and driver | Verification | QD | Reads during writes | Virtual MiB/s |
|---|---|---:|---:|---:|
| S1-11 (beb09bb), `write_volume` | `on_commit` | 1 | 256 | 87.97 |
| S1-11 (beb09bb), `write_volume` | `on_read` | 1 | 0 | 449.39 |
| S1-12a, `volume_view` | `on_read` | 16 | 0 | 649.75 |

The S1-12a row issues no per-write zone reports or closes: a zone's first stripes
check its band once (24 engine zone report calls, 8 drive reports in all), the
first band is committed by the FLUSH instead of at once (1 commit: 4 member
flushes and 1 FUA write), and the band is closed only when no later write is in
flight. The rest of the virtual time is the members' transfer and the end FLUSH.
RAID10×4 and RAID6×4 reach 384.66 and RAID5×4 522.47 virtual MiB/s, all with 0
reads during writes.


## S1-12b: write-back staging

Full stripes are staged in RAM per zone and written as batches of `zone_batch_bytes`
(16 MiB for RAID0×4: 4 MiB per member, two 2 MiB commands each) when a batch fills, its
zone fills, or the FLUSH forces it. A sequential run gets as many zones as its requests fill
(`model_rig` adds one logical zone and one spare band beyond them); the 896-request profile is
the largest the four 256 MiB simulated members hold, and runs for RAID0 only. Reclaim no longer
reports every full zone at each zone switch: those reports, issued one member after another,
left the other members idle.

RAID0×4, 1 MiB writes at QD16 through a `volume_view`, one FLUSH at the end (exact counters,
then virtual time):

| Engine | Requests | Data writes | Drive zone reports | Virtual MiB/s |
|---|---:|---:|---:|---:|
| S1-12a (654047e) | 64 | 256 | 8 | 649.75 |
| S1-12b | 64 | 32 | 4 | 691.90 |
| S1-12a (654047e) | 896 | 3,584 | 1,412 | 753.59 |
| S1-12b | 896 | 448 | 92 | 915.62 |

The S1-12a rows of 896 requests ran its engine with this benchmark source. The 64-request run is
dominated by the fixed costs, 8 ms for the first seek and 16.8 ms for the FLUSH (data flush, CMR
seek, FUA write); 64 MiB take at least 66.7 ms at 4 × 240 MiB/s.

### tmpfs acceptance harness (S1-12b part b)

`shora_tmpfs_sequential` (`benchmarks/tmpfs-sequential.cpp`, built with `--benchmarks=y`, never part of
the test shards) measures the software path on tmpfs: four file members in `/dev/shm` with 256 MiB zones,
a RAID0×4 array with one `thread_queue` per member and a commit thread, 4 GiB of 1 MiB writes through a
`volume_view` at QD16, then one FLUSH. It reads a sample of every zone back and fails below 1.6 GiB/s
(`--minimum`, 0 disables the check). `--write-through` turns staging off for comparison.

```sh
build/codex/linux/x86_64/release/shora_tmpfs_sequential [DIRECTORY] [GIB] [DEPTH] [--write-through]
```

On the S1-3 host (24 threads, WSL2), six runs wrote 3.3–3.9 GiB/s with staging (256 batches of
16 MiB, at most 30 member writes per member in flight) and 5.3–5.6 GiB/s write-through. Staging is slower on
this CPU-bound path, where its encoding under the zone lock and the writer's wait for its own batches cost
more than fewer, larger member writes save. That is accepted: HDD members are what staging is for, and
the target is met. The S1-12b model rows above are part b's (batches grow by doubling, and a writer under
budget pressure completes its own batches before it cuts open ones short); part a measured 913.75 virtual
MiB/s with 512 data writes for 896 MiB.

## S1-14: parity throughput

`shora_parity` (`benchmarks/parity.cpp`, built with `--benchmarks=y`, never part of the test shards) times
the parity code on one core with 64 KiB shards, in GiB of payload per second: `encode_shards` of one full
stripe, the CRC32C of the data shards that a normal read checks, `decode_shards` with every shard present
(the re-encode a scrub runs, and what reads cost before they were CRC-only), and decodes with one or two
data shards missing. `L5 us` is what a write does per full stripe under the zone lock: encode, CRC every
shard, copy it into its member run. It fails when a RAID6 encode is below 1.5 GiB/s (`--minimum`).

```sh
build/codex/linux/x86_64/release/shora_parity [UNIT_KIB] [--minimum GIBPS]
```

On the S1-3 host (clang-18 release, no `-march`), before and after S1-14:

| layout | encode | verify (scrub) | lose 1 | lose 2 | L5 µs per stripe |
|---|---|---|---|---|---|
| RAID5×4 | 1.73 → 3.20 | 0.80 → 14.99 | 0.71 → 20.40 | — | 88 → 39 |
| RAID5×10 | 3.14 → 19.62 | 0.77 → 17.46 | 0.65 → 15.85 | — | 245 → 100 |
| RAID6×4 | 0.78 → 12.34 | 0.68 → 10.16 | 0.62 → 9.71 | 0.22 → 2.25 | 186 → 39 |
| RAID6×10 | 0.56 → 13.76 | 0.54 → 12.70 | 0.47 → 9.38 | 0.20 → 2.13 | 979 → 107 |

The CRC of a normal read runs at 9.6–9.9 GiB/s throughout. `encode_shards` is bounded by its
per-stripe allocations, and the low RAID5×4 encode figure (before and after) comes from glibc trimming
the heap after each call, which hits other widths in other processes (about 16–17.5 GiB/s with
trimming disabled). Two-erasure decodes use a 256-entry product table per factor and are scalar. In the
"lose 1" column a RAID5 decode has no shard left over to check, so it is not comparable with the
verify column.

## S1-15: the read path

`sequential-read` writes 1 MiB requests as `sequential` does, outside the measurement, then reads them
back in order, one synchronous 1 MiB read at a time, checking every byte. Reads complete within their
call, so the model runs in phases, not queued: a read's member requests start together and the next read
waits for them. Read-ahead (a window doubling from 2 stripes to 8 MiB, refilled once half consumed) makes
each member request about 1.25 MiB.

| Profile | Virtual MiB/s | Member reads |
|---|---:|---:|
| raid0×4 sequential-read, 896 × 1 MiB (S1-15 acceptance, ≥ 900) | 933.4 | 744 |
| raid5×4 sequential-read, 256 × 1 MiB | 683.2 | 243 |
| raid10×4 sequential-read, 256 × 1 MiB | 464.3 | 200 |
| raid6×4 sequential-read, 256 × 1 MiB | 464.3 | 200 |

RAID10 reads each shard of a stream from one copy (the other copies serve other threads), so a stream moves
two members' worth of data, like RAID6×4 with the same two data members. RAID5/6 members skip their parity
units, so each member's runs are not contiguous and pay the model's 8 ms seek. These are model trends only. `shora_tmpfs_sequential` now reads its whole run back the same way: 2.7–3.1 GiB/s for
RAID0×4 on tmpfs (4 GiB, thread queues), beside 3.9 GiB/s for the writes.

## Combined offline validation

Build `shora`, `shora_tests`, `shora_file_cache` and `shora_ublk_lab`
with tests, benchmarks, uring and ublk_lab enabled. Run
`python3 scripts/verify_s15_s2.py BIN_DIRECTORY --output NEW_DIRECTORY`
from the project root. The suite needs temporary Unix sockets. Append
`--hardware COPIED_BATCH` to check the complete HC620 evidence, including
restored WCE, CMR gates, file traces, workload counts, per-member timing
and HDD-only recovery. This command opens no block devices. Physical
power interruption remains a separate attended procedure.

## Mounted file comparison

For deterministic [shoraFS sync costs](../docs/shorafs-sync.md), run
`shora_fs_sync` with no arguments. It uses simulated members and reports
one CSV row per operation, including the journal and checkpoint commands.

The [S6 file workload](hc620/s6files.py) measures small files, metadata,
synced appends and renames, overwrites, concurrent streams and tree
extraction on a prepared directory. See the [run sheet](../docs/s6-files.md)
for local smoke tests, matched XFS controls and the
[offline comparison](hc620/s6files_report.py).

## shoraFS sustained writes

The [S4 95% run sheet](../docs/shorafs-steady.md) describes the
[benchmark](shorafs-steady.cpp), [runner and verifier](shorafs-steady.py),
[ext4 results](results/s4-shorafs-disk.csv) and [tmpfs controls](results/s4-shorafs-ram.csv).
It creates disposable file-backed members and needs no hardware access.

The [batch GC retest](../docs/shorafs-gc.md) adds alternating old/new
binary runs on identical traces. The verifier also checks adaptive
reserve accounting, foreground and background batch counts and lock waits.

The [deferred reset retest](../docs/shorafs-reset.md) compares depths zero
and eight on 80 and 320 MiB volumes. The [runner](shorafs-reset.py) saves
individual requests, checks ticket sequences, and produces window and
tail tables. The three-argument benchmark invocation remains available.

The [scheduling study](../docs/shorafs-schedule.md) uses `--schedule`
to hold depth at eight and alternate the two policies. Add `--zones 40`
or `--zones 160` for a separate single-size run. The final filename
component in each raw pair identifies the policy, with 0 for single
resets and 1 for grouped resets and publication scheduling.

The [640 MiB pressure study](../docs/shorafs-pressure.md) uses a
[separate runner](shorafs-pressure.py) for longer paired sweeps with
fixed seed 51003. Its optional competing writer fsyncs every 1 MiB on
a separate disposable file. Published results include per-slot
checkpoint times, slow requests and measured competing throughput.

The [writeback runner](shorafs-writeback.py) holds merging on and
varies early payload writeback. The optional final argument to
`shora_fs_steady` selects `demand`, `early`, `probe` or `early-probe`.
Probe modes actively wait for page writeback before each timed data
fsync. Keep them separate from the ordinary performance comparison.
See [measurements and reproduction](../docs/shorafs-writeback.md).

The [reset pacing runner](shorafs-pacing.py) compares `demand base`
and `demand paced` with merging enabled in two opposite orders. The
per-slot traces include pointer lock, pointer publication, payload and
overlap with background reset service. Choose an explicit scratch path
on an independent filesystem. See the [NAS report](../docs/shorafs-pacing.md).

The [T1 comparison](../docs/shorafs-tiers.md) uses a separate
[mounted workload](shorafs-tiers.py) over real HC620 drives. It creates
one new file on the specified filesystem. The caller must supply an
empty path for both data and trace and handle mounts separately.
Recompute the [summary](results/s4-hc620-tiers.csv) from the individual
[call times](results/s4-hc620-tiers.jsonl) and repeat for the
[optimized mounts](../docs/shorafs-optimized.md) with `--batch-appends`.

```sh
python3 benchmarks/shorafs-tier-report.py benchmarks/results/s4-hc620-tiers.jsonl --verify benchmarks/results/s4-hc620-tiers.csv
python3 benchmarks/shorafs-tier-report.py benchmarks/results/s4-hc620-optimized.jsonl --verify benchmarks/results/s4-hc620-optimized.csv
```

### HC620 write pipeline and Optane capacity

The [capacity workload](shorafs-capacity.py) operates on an existing
shoraFS mount. See [run conditions](../docs/shorafs-capacity.md) before
using it. `replay` takes a fresh file path, the high-fill flag and a
callback returning the result of `shorafs cache stats FILE`. Its
`resume_hot=True` option **overwrites the first 384 MiB** of a verified
test file from the previous high-fill run. Reserve this mode for the
disposable test volume. `verify` regenerates the expected bytes and reads
the entire file after remount without the stage. The traces include
monotonic nanoseconds, end-of-phase space reports, unmount counters,
reopened file hashes and device deltas in member order followed by Optane.
Each device row holds reads, sectors read, writes and sectors written.

Reproduce both tables offline without mounting any member.

```sh
for policy in initial revised; do
    base=benchmarks/results/s4-hc620-capacity-$policy
    python3 benchmarks/shorafs-capacity-report.py "$base.jsonl" --verify "$base.csv"
done
python3 -m unittest discover -s benchmarks -p 'test_shorafs*.py'
```

### HC620 long overwrite and burst test

The [soak workload](shorafs-soak.py) **overwrites the first 384 MiB**
of the existing 19 GiB test file. Use only on a disposable volume
with the verified contents of the high-fill capacity run. The size
and occupancy checks alone cannot identify the correct file. A failed
run may leave the hot region changed.

`replay(path, stats, record)` uses the same stats callback as the
capacity workload. Persist the `START` and each `PHASE` record as
they arrive. After the final restore group, unmount, remove the scratch
file and run the capacity workload's `verify(path, True)` on an HDD-only
remount. See the [hardware report](../docs/shorafs-soak.md) for the
mount options, sample windows and interpretation. Each gzip stream
starts with the run metadata, initial stats, unmount counters, device
deltas and remount hash, followed by one JSON object per phase. Times
in the phase records are monotonic durations in nanoseconds.

The CSV separates the first four passes (`first4`), the first 45
ordinary groups including 11 bursts (`first45groups`) and the entire
run including restoration (`all`). The middle window compares equal
work across the runs. For mixed throughput, divide total MiB by
the sum of the four phase durations in seconds within one window.

The [reserve retest](../docs/shorafs-reserve.md) uses the same
workload and adds unmount counters for early relocation, partial
sources, loans and synchronous fallback. To count half-second delays,
count entries of at least 500,000,000 ns in each phase's `calls` and
`syncs` separately. For the equal-work comparison use `group < 45`.

Recompute and check the six reports offline.

```sh
for policy in sliced assisted reserve grouped paced mixed; do
    base=benchmarks/results/s4-hc620-soak-$policy
    python3 benchmarks/shorafs-soak-report.py "$base.jsonl.gz" --verify "$base.csv"
done
```

## Concurrent HC620 overwrites

The [concurrent replay](shorafs-concurrent.py) **overwrites the first
1 GiB** of the same disposable 19 GiB payload. Verify the original
contents first. An interrupted run can leave changed data. Use the
[recorded setup](../docs/shorafs-concurrent.md) with fresh staging.
The workload runs complete pairs of four and eight writers for at
least 1,200 timed seconds. Each client uses a disjoint range on the
same file descriptor. A phase starts at the earliest client start and
ends at the last completion. The CSV pools individual syscall times
across clients and divides total bytes by elapsed wall time.

Save the `WSTART` and `WIDE` records from `replay(path, stats, record)`.
It returns the group count and expected page values. After clean
unmount and scratch removal, reopen on HDD with the pipeline enabled.
`check_restore(path, pages)` checks the whole first GiB, returns its
digest and rewrites that span to its original contents after the check.
Close and reopen without scratch again and check all 19 GiB with
`verify(path, True)` from the capacity workload. The trace header
adds `readback` for the changed first GiB and uses `remount` for the
restored file. Client times and durations are monotonic nanoseconds.
Reproduce the report offline with Python 3.12 or later.

```sh
base=benchmarks/results/s4-hc620-concurrent
python3 benchmarks/shorafs-concurrent-report.py "$base.jsonl.gz" --verify "$base.csv"
```

Use `--stalls` to check the affected phases separately. The overlap
column is a lower bound on the maximum simultaneous one-second calls
in the phase. A client can spend time outside syscalls. For each call,
add all that slack to its earliest possible start and none to its
earliest possible end. Count the peak overlap of the remaining positive
intervals. A count of zero gives no evidence either way. Relocation
and reset deltas describe a whole phase and cannot identify the cause
of an individual delay.

```sh
base=benchmarks/results/s4-hc620-concurrent
python3 benchmarks/shorafs-concurrent-report.py "$base.jsonl.gz" --stalls --verify "$base-stalls.csv"
```

The `paced` and `mixed` variants use `--trace-requests` on the
concurrent mount. Both record per-client Linux thread IDs and
monotonic syscall starts. Save the daemon's stdout separately from
its unmount JSON. Use `attach_timings(phases, lines)` in
[the report module](shorafs-concurrent-report.py) to join trace rows
in thread order before writing the gzip. A missing, extra, reordered
or out-of-interval callback invalidates the join. Each client
`timings` row contains pre-callback, lock and service times in ns,
foreground GC in µs, fallback and incremental turn counts, and sync
drain and barrier times in ns. The residual after service includes
trace output, reply and client wakeup. The time before entry includes
kernel and FUSE queueing, delivery and scheduling. It is an upper
bound on queue time. Percentiles are computed independently. GC and
sync times are nested in service time. Do not add them. Use `--outliers`
to recover all components for each one-second call. Pass
`--first-groups 32` instead to compare identical work across the three
traces, including the original concurrent run without callback timings.

```sh
for policy in paced mixed; do
    base=benchmarks/results/s4-hc620-concurrent-$policy
    python3 benchmarks/shorafs-concurrent-report.py "$base.jsonl.gz" --verify "$base.csv"
    python3 benchmarks/shorafs-concurrent-report.py "$base.jsonl.gz" --stalls --verify "$base-stalls.csv"
    python3 benchmarks/shorafs-concurrent-report.py "$base.jsonl.gz" --outliers --verify "$base-outliers.csv"
    python3 benchmarks/shorafs-concurrent-report.py "$base.jsonl.gz" --timings --verify "$base-timings.csv"
done
```

## S4 RAID staging, tree and FUSE experiments

With `--benchmarks=y` the [partial-stripe model](../docs/raid-staging.md)
compares RAM and RAID staging for all four layouts. It verifies the
committed bytes from HDD images after discarding volatile writes. The
[extent tree benchmark](../docs/shorafs-tree.md) records recovery I/O,
heap growth and probe reads for dense and sparse files on formats 2
and 3. These two commands use simulated media.

```sh
xmake f -m release --benchmarks=y
xmake build shora_raid_staging
xmake build shora_fs_tree
xmake run shora_raid_staging
xmake run shora_fs_tree
```

The [sequential comparison](../docs/shorafs-sequential.md) uses a separate
guest, a native volume and FUSE. It records initial and repeated reads
separately. Keep these guest timings separate from the physical
[HC620 measurements](../docs/shorafs-admission.md).
