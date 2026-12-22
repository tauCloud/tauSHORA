# S1.5-C · Four HC620 drives

This directory prepares the [S1-20 measurements](../../docs/roadmap.md#s1-20-hc620-acceptance).
**`media.py --write-empty-zones` writes raw disks. The `raw.py` library writes
and resets zones on a dedicated native test export when called by a supervisor.**
Permission to inspect a disk does not authorise writing it. The
[preparation record](../../docs/evidence/s15-hc620-preflight.log) describes
the state before the first media test. See the [measured media ceiling](../../docs/hc620-media-ceiling.md)
and [per-job CSV](../results/s15-hc620-media.csv). The [four raw layouts](../../docs/hc620-raw.md)
have a separate [per-job CSV](../results/s15-hc620-raw.csv) and replay archive.
See the [write retest](../../docs/hc620-raw-retest.md) for current results and
[updated measurements](../results/s15-hc620-raw-retest.csv).
The [filesystem report](../../docs/hc620-filesystems.md) links the archive and
[per-job CSV](../results/s15-hc620-fs.csv).

## Before reserving the disks

From the repository root with Python 3.11 or later, prepare a new directory on the
system disk. No root access or block device is required.

```sh
python3 -m unittest discover -s benchmarks/hc620
python3 benchmarks/hc620/rehearse.py /path/to/shora
python3 benchmarks/hc620/acceptance.py plan local/s1-20
for job in local/s1-20/jobs/*.fio.in; do fio --parse-only "$job" || exit 1; done
```

The rehearsal uses four fresh sparse files in a temporary directory per layout.
Each file has a 1 GiB metadata reservation and 155 simulated 256 MiB zones.
Use a filesystem with sparse file support and at least 40 GiB **per-file size**
support. The CLI checks a 152-zone array, a 130-zone data volume and a 22-zone
metadata volume backing a 131072-block conventional export. It reads back the
checkpoint budget and geometry. File members use 512-byte sectors and unlimited
hardware slots. This checks the layout only.

On the designated host, use explicit whole-disk WWN links for all four SAS
members, in stable slot order. With util-linux, sdparm and access to the disks,
run the following from a trusted copy. Keep stderr private.

```sh
sudo python3 -B benchmarks/hc620/inventory.py "$HDD0" "$HDD1" "$HDD2" "$HDD3" \
    > inventory.json 2> inventory.private.log
```

This reuses the read-only checks from the [CMR harness](../cmr/README.md).
It checks identities, claims, partitions, mounts, swap, signatures, WCE,
queue limits and the full zone map. Exit nonzero means stop and investigate.
JSON contains pseudonymous WWN hashes. Keep it with the private run log.
No inventory can guarantee that a disk is disposable. Even a successful
report does not verify the contents of the 131 GiB conventional prefix.
The native initializer requires all of it to be zero and all sequential
zones empty. Member ceiling tests leave written zones behind.

Before any writes, obtain explicit approval for the exact four drives,
the Optane range if used, and each destructive transition between stacks.
Recheck identities and usage immediately before each transition. Verify
the system disk and result directory are separate. Keep the daemon's
disposable QEMU guard in place. A marker file, root access or absence of
signatures alone is insufficient to designate a machine for destructive tests.

## Bounded media test

Use only on four exclusively reserved, disposable HC620 drives. An empty zone
can still be allocated to a live array. Stop other raw users. The exclusive
block claims guard against new mounts and device-mapper claims but cannot
prevent a concurrent raw writer or access from a second host.

The native initialisation check above rejects **any** nonempty sequential
zone. If the only findings are nonempty zones and the owner has explicitly
released separate empty ranges for benchmarking, the media test can use
those ranges. It repeats the inventory by WWN and compares the kernel,
geometry, identity hashes, WCE, queue settings and zone counts. It requires
six adjacent 128-zone windows empty on every member. It assigns alternating
windows to the single and parallel cases so paired repetitions cover adjacent
positions without a reset. The inventory digest pins the reviewed snapshot.

```sh
# Read-only. Review the proposed zero-based starting zones before writing.
digest=$(sha256sum inventory.json | cut -d' ' -f1)
sudo python3 -B benchmarks/hc620/media.py inventory.json --sha256 "$digest"
```

The following command consumes **192 GiB on HDD0 and 96 GiB on each other
HDD**. It needs fio with zbd, a trusted code directory, a new output path
on the separate system disk and an uninterrupted session. Run only after
authorising these writes. Keep all output private until scrubbed.

```sh
sudo python3 -B benchmarks/hc620/media.py inventory.json --sha256 "$digest" \
    --write-empty-zones /path/on/system-disk/new-run
python3 benchmarks/hc620/acceptance.py media /path/on/system-disk/new-run
```

The runner checks each selected range immediately before use, runs the write
with final fsync, checks for full zones, then runs fio with `--readonly`.
It checks per-disk written and discarded sectors and finally compares all
other zone reports with the original maps. Reads measure throughput and
completion. They do not check payload contents. No reset or rollback is
performed. If a run stops, retain the partial results, inspect the media
again and request approval before any additional writes.

The media report needs all 12 results. For the combined short report, keep
`windows.json`, `completed.json` and `results/` together when adding later
layout runs. A missing final check, overlapping offsets or wrong job options
invalidates a rotated run. The fixed templates below are an alternative only
on freshly prepared disks.

## Native raw volume

`raw.py` has no command-line entry point. Its `exercise` function requires a
site supervisor that owns the four reserved members and the entire lifecycle
of the standalone ublk export at ID 28. Do not pass an existing export. Keep
device selection, disk erasure, privilege and marker handling local to the site.
When handing off a whole disk after closing a writable descriptor, wait for
udev to settle and verify all four locks are available together. Retain the
native exclusive-open and flock checks even after a successful preflight.

For each layout, create a 152-zone array and a single 130-zone data volume.
Verify the checkpoint budget, absence of pending maintenance, 4 KiB sectors
and zone geometry. Hold the reservation through all three write/read pairs.
On each reopen check every zone and compare SHA-256 of the first and last
4 KiB of payload. Only then reset the previously written logical zones for
the next pair. Reopen a fourth time to verify the last pair. Keep the queue
attributes, daemon counters, placement and member disk statistics with the
fio output. The digest samples the edges and does not cover the entire payload.
Sample the export's `status` and `smaps_rollup` in procfs after each timed job.
The numeric `*.memory.json` fields include current RSS and the high-water mark
in KiB. The latter spans the process lifetime, including a preceding reset
and write when measured after the read. Each pair gets a fresh process.
Keep the `native_staging` line with each process's batch count, admission
waits and peak outstanding member writes.

Score the 12 media and 24 raw jobs together, using one `results` directory
and the media run's `windows.json` and `completed.json`.

```sh
python3 benchmarks/hc620/acceptance.py raw local/s1-20
```

This subset scores only the four raw write targets. The full `report` command
still requires the complete filesystem and dm-zoned matrix.

## Short run sheet

Use the same kernel, fio, firmware, WCE, member order, scheduler, stripe policy,
cache policy and placement range across repetitions. Record package versions,
kernel and binary SHA-256, actual queue backend and counters. Pin the write-back
build with per-request durability disabled. Use the same four drives throughout.

1. Measure HDD0, then all four in parallel. The first sequential zone is 524.
   Use 32 GiB **per member**. Rotate through the verified empty windows above
   or re-establish the same empty range before each repetition under separate
   approval. Check all four independent fio jobs finish. The four-job ceiling
   uses total payload divided by the window from first start to last finish.
2. For each RAID0/10/5/6 use a fresh native raw volume, zoned XFS with protected
   same-array conventional metadata, and zoned Btrfs with default DUP. Keep
   64 KiB native stripe units and 130 data zones. For XFS use the paired
   allocation above and a formatter accepting `-r rtdev=...,zoned=1`.
   Check the actual open/active limits and checkpoint fit. Record any different
   allocation. Do not substitute a loop-backed metadata device.
3. Repeat ext4 and XFS on the matching dm-zoned stack. The reference configuration
   has one dm-zoned target per HDD, fresh 40 GiB slices, md metadata 1.2,
   256 KiB chunks, RAID10 n2, a 60 GiB origin and dm-cache in writethrough
   mode with smq, 64 KiB cache blocks, 8 GiB Optane data and 64 MiB metadata.
   Ensure md is healthy and idle. Reset or rotate dm-zoned buffers between groups
   and record their generation and free space. A new slice alone does not
   establish a fresh buffer state. Historical results cannot fill new rows.

Templates use libaio, direct 1 MiB I/O at QD16, one job per target, seed 47011
and final fsync on writes. Run three independent repetitions, each write
immediately followed by its read. Follow `measurements.csv` order. Keep the
unbound templates for review. Bind copies only after checking the target.

| Placeholder | Binding | Range |
|---|---|---|
| `@HDD0@` … `@HDD3@` | Approved member WWN links | From `windows.json`, or 524–651 for fixed templates |
| `@EXPORT@` | Checked standalone zoned ublk export | Starts at logical zone zero |
| `@FILE@` | Fresh 32 GiB sparse regular file on the verified mount | Same file for the read |

All jobs disallow file creation. Pre-size a fresh sparse test file before the
write, outside the timed interval. Use simple paths without fio metacharacters.
Raw jobs use zbd. RAID5 needs 43 × 1024 MiB address space for 32 GiB of payload
because only 768 MiB per zone is writable. The other raw jobs cover 32 GiB.
Do not truncate, reset or remount between write and read. Verify a recorded digest
after reassembly separately from measured I/O.

For each reviewed, bound job, collect fio JSON with `--output-format=json`
and `--output=.../results/NAME.json` where NAME drops `.fio.in`. Use
`--readonly` for reads. Keep options in the job file. Record member counter
deltas and timestamps independently for application completion, final sync and
return to baseline dirty cache level. Leave unavailable values explicitly
unknown. fio end_fsync alone cannot separate these times.

```sh
python3 benchmarks/hc620/acceptance.py report local/s1-20 > local/s1-20/short.csv
```

The report requires 132 matching jobs (66 write/read pairs, with four workers
in each parallel job). It checks job names, option sets, fio version consistency,
error status, I/O count and bytes. Exit 2 means invalid or missing input,
1 means a throughput miss, 0 means all **short rate** targets were met.
It reports min/median/max MiB/s, worst per-job total latency p99 in ms and
median efficiency against the matching repetition's four-member ceiling
scaled by data width / 4. Use median raw write rates against 800/400/550/400
MiB/s in layout order. For each filesystem and direction require a strict
improvement over the faster of the two matching dm baseline medians.

### Filesystem evidence

`fsbench.measure_pair` **writes a new file on a dedicated mount**. The host
supervisor owns the mount, verifies its source, provisions the array and saves
the telemetry. It must check the returned digest against `fingerprint` after
unmount, reassembly and remount. The digest samples 33 blocks of 4 KiB.
`dmstats.py` parses the expected four-drive dm-zoned and dm-cache status
formats. Keep device selection, credentials and destructive setup private.

`fsreport.py DIRECTORY` replays individual filesystem jobs, checking fio,
member error counters, reassembly evidence, queue limits and baseline state.
Use `--native-only` to check just XFS and Btrfs before the control runs.
Only `acceptance.py report` scores the full matrix against both baselines.

### Additional dm-zoned controls

The [follow-up report](../../docs/hc620-dm-controls.md) includes the replay
commands for 48 fresh filesystems and 192 fio runs. Keep the original short
score separate. The uncached mode uses a 60 GiB linear slice of md and
requires no Optane I/O during the measured jobs. For the cached mode the
supervisor checks the writethrough target before passing `cached_random=True`
to `measure_pair`. This **overwrites the populated test file** in four timed
passes after the sequential pair, read then write at QD1 and again at QD32.
Use only the conventional dm controls for this workload.

`dmreport.py` checks each run and its telemetry, including remount evidence.
Its `--summary` output groups by layout, filesystem, cache mode, direction
and depth. Latency columns use total fio latency in ms. Cache counters and
disk activity include the 10 s ramp. Timed fio statistics exclude it.

## RAID10 mirror reads

Use `python3 benchmarks/hc620/raid10.py DIRECTORY` on an extracted
[RAID10 series](../../docs/hc620-raid10.md#复算). It checks the fio options,
geometry, queue count, sampled verification records and member counters for
all 18 jobs. Each member traffic field counts 512-byte sectors in array order.
The peak RSS and next export open time describe a write/read pair and repeat
on both rows. Preserve the original four-layout matrix separately.

## Follow-up on cache admission

The [translated RAID10 results](../../docs/hc620-steady.md) use the fixed
sequence in [steady.py](steady.py). The templates contain no device paths.
Use `--block-metrics --no-stripe-cache` before `--block` in every group.
The `off` group has no cache. Add `--cache-file PATH --cache-direct` for
`cache` and also `--random-writeback` for `early`. Use a new preallocated
cache file on a dedicated filesystem for every cached group. Keep kernel
dm-cache results separate. See the [ordering contract](../../docs/durability.md#experimental-ublk-cache-policy).

1. Recreate the packed volume and rotate mode order across three repetitions.
   Run each sequence on one attachment. For each job record counters before
   fio and after any explicit sync. Hold the export open across jobs. Record
   elapsed process time separately from fsync on the open descriptor.
2. Capture total latency logs with `--write_lat_log` and JSON output. Repeat
   the same random read permutation on each probe range. Check changes in
   touched slots, hits, staged pages, drain triggers and GC progress. Use
   actual copy and reclaim counts to locate GC across phase boundaries.
3. Close, remove the disposable cache, reopen from the members and check
   sampled 4 KiB pages against the pattern history. Include the unwritten tail.
   Repeat the capacity sweep separately on the larger volume.

Run `python3 benchmarks/hc620/steadyreport.py DIRECTORY` on the extracted
`steady` directory, optionally with `--summary`. The report checks the job
matrix, device counters, verification fingerprints and completion counts and
maxima. It reads per-job `.seconds.csv` extracts or reduces private fio logs
in `lat/` with the same `timeline()` function. Each second begins at the
integer second of elapsed time. An empty second has zero completions and
zero placeholders for latency. The last second can be partial. The gap
includes the wait from job start to the first completion in each direction.
For mixed I/O the two rows share job-level counters, memory and fsync time.
Count those once. Member and Optane traffic is in 512-byte sectors.

For the stall retest use `--stalls` with the same replay command. The extra
`control-1` case repeats the 16 GiB workload with checkpoint timing alone.
`large-1` uses the fixes. The three small rounds use the fixed build, with
the same mode rotation. Compare GC counters across the entire sequence. A
phase named `gc-stale` does not guarantee that reclamation occurred there.

`checkpoints` and `checkpoint_ms` use cumulative differences. Each snapshot
also reports the duration and extent count of the most recent publication.
When the count advances by more than one, `samples` is smaller than
`checkpoints`. The sampled peak and count over 1,500 ms are lower bounds.
`gaps_over_1500ms` counts completion gaps strictly exceeding 1,500 ms
using the per-second maxima. At most one such gap ends in any second.
The summary sums counts and checkpoint time across repetitions and takes
the largest observed maxima. For mixed jobs only the gaps are per direction.

For the [full-window comparison](../../docs/hc620-stalls.md#离线复算), extract
both archives and run `python3 benchmarks/hc620/stallwindows.py STEADY STALLS`
on the two directories. Pool the four 4 KiB overwrite phases from `gc-live`
through `gc-stale` or the four disjoint 64 KiB fills. Each row is one run.
Use the sum of fio runtimes for throughput and the sum of process times
plus final syncs for the inclusive rate. Exclude inter-job pauses and probes.
The script reads private latency logs if present, otherwise the retest's
`hist/{steady,stalls}` extracts. Each histogram records the inclusive upper
bound in milliseconds and the number of writes. Check counts and maxima
against the validated jobs, then pool counts before taking nearest ranks.
The baseline large run is historical. Use the retest's `control-1` and
`large-1` for the instrumented comparison.

For the [checkpoint breakdown](../../docs/hc620-checkpoints.md#验证和复算), run
`checkpointreport.py` on the extracted `checkpoints` directory. Use the
`build` column to identify the implementation. Each build has an independent
16 GiB volume, the same four fills and the same subsequent probes. Each
`stages` row describes the last publication observed when the counter changed.
The report requires full coverage during fills. Short probes can have fewer
samples than publications. On the short synchronous path, `prepare_ms`
includes member-local writes, flushes and verification. For queued pages
these stages have separate columns. For pure writes, `gap_ms` identifies the
completion gap over one second with the largest overlap, or zero if none
overlaps. Use `windows` to count gaps once and `jobs` for individual probes.

### Longer follow-up

The matched series uses short bulk controls and retains state across depths.
For a separate long run with fully independent starting states:

1. Start each repetition with the same volume occupancy and a fresh attachment.
   Count **usable** cache bytes as slots × 4096. Record file size separately.
   Write and read the 32 GiB sequential file first. Check record-cache counters
   and Optane traffic across this phase to catch unintended bulk admissions.
2. Use the 4 KiB direct I/O options from `dmrandom.options` at QD1 and QD32.
   Recreate starting state for each direction and depth. Compare cold and
   warmed reads on an identical LBA sequence. Then run a longer overwrite
   exceeding the usable cache size, recording one-second bandwidth, latency,
   cache activity and member sectors. Track GC and confirm the working set
   actually exceeds the cache before reporting steady state.
3. Time application completion, final fsync and shutdown separately. Record
   p50, p95, p99, p99.9 and maximum latency alongside the recovery time.
   Reopen without the cache and verify the final synced contents. Repeat at
   90–95% tested-volume occupancy. An earlier completion alone does not
   demonstrate faster durable writes.

## Remaining evidence

The CSV cannot validate physical identity, placement, data integrity, cache
state or persistence. Review the run sheet and actual telemetry alongside it.
Keep raw files private. Publish only scrubbed templates, summaries and hashes
without device names, serials, WWNs, host details or paths.

Repeat after cache saturation and at 90–95% **tested-volume** occupancy. Record
volume size, actual occupancy, GC progress where supported, sustained rates,
p99, physical write bytes / payload bytes, peak RSS, recovery time and foreground
latency during rebuild. A replacement requires separately designated media.
Keep random overwrite on conventional layers. The 130-zone export does not
establish full-drive behaviour. Physical power interruption belongs to S1.5-D.

## Combined S1.5 and S2 validation

`steady.acceptance_cases()` specifies 18 independent RAID10 runs. Each
mode appears once in each position at each size. The 512 MiB series
includes live and stale reclamation. The 16 GiB series measures a 15 GiB
fill, reads at QD1 and QD32, overwrites and 70/30 mixed traffic. Record
HDD-only readback, stage timings, raw latency logs, WCE and errors on
each run. Replay with `python3 steadyreport.py DIRECTORY --acceptance`
and add `--summary` for medians. Keep the historical `--stalls` input
separate. Use `longrun.members` to decode the sparse per-member
histograms emitted on clean exit by `shora_ublk_lab --member-metrics`.
They measure SQE preparation through CQE consumption for data-device
rings across one export. They exclude helper calls, metadata and
synchronous requests. Percentiles are inclusive bucket upper bounds.

The extended profiles use three 64 GiB raw pairs per layout and three
48 GiB RAID10 Btrfs pairs. Keep QD16, 1 MiB and end fsync. Recalculate
the exported LBA span for short RAID5 zones. Check the written WP and
reopen before reset. For replacement use a new member identity, pause
after enrollment and resume while measuring verified direct 4 KiB reads.
Record sample count, p99, max, RSS, duration and restored redundancy.

See [CMR controls](../cmr/README.md), [file-cache traces](../../docs/file-cache.md),
[full-scale simulator](../../docs/rfcs/0024-hc620-paged-recovery.md) and
[attended power test](../../docs/hc620-power.md). No offline helper here
can initiate a power cut.

Run `python3 batchreport.py DIRECTORY` on a complete copy of the
combined batch. The CMR summaries keep per-step SCSI counters,
individual WCE probes, latencies and fio direction totals. Remove
device paths, serials, hostnames and command lines before publication.
A state qualifies only if it meets the gates in all three rounds.

The [combined report](../../docs/hc620-batch.md) includes archive extraction
and replay commands. Use `--table summary`, `windows`, `gaps`, `long` or
`members` to reproduce one CSV. For a new sequential profile, pass the same
byte count to `acceptance.job(..., size=...)` and `acceptance.sample(..., size=...)`.
The default remains 32 GiB.

## Completion queue and device waits

Use [the queue report](../../docs/hc620-queue.md) to replay a single instrumented
control and three rotated rounds of the large RAID10 cases. Run
`python3 queuereport.py DIRECTORY windows` on the extracted evidence. The
other views are `jobs`, `stages` and `gaps`. No device access is required.

Keep the block metrics log for each export. A `block_queue` record spans
polling and dispatch through submission of results to ublk. For a joined
batch it has no individual hold measurement. The single-request fallback
records the time from the first result to submission. The log covers
dispatches of 100 ms or longer and fallback passes with multiple ready
tags. It excludes idle fetch waits. Member submission and completion
waits are nested within each checkpoint phase. Do not add them twice.

Preserve the final second of each fill's fio total-latency log with
`queuereport.tail` as headerless millisecond and count pairs in
`NAME.tail.csv`. Replay checks the counts, endpoints and maximum gap
against the per-second summary. The full gap and latency statistics
include every request. A second view separates a final group of exactly
31 writes sharing one timestamp at QD32. Ambiguous groups stay in the
stream measurement.
