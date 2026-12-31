# Deferred member CLOSE for leased shoraFS writes

The [72 paired Linux trials](s6-packed-linux.md) measure packed writes
and check sequential CLOSE and REPORT counts across four layouts.
On [four physical HC620s in RAID10](s6-hc620-paths.md), the CLOSE
phase took 40.859 s of 53.041 s holding the guard in one 4 GiB write.
Deferring CLOSE reduced the phase to 0.278 s and the number of member
CLOSE operations from 16,352 to 96. The three-round comparison used
the original schedule throughout.

## Mount policy

With neither CLOSE flag, a writable `--linux --pipeline-writes` mount
of Format 3 on native v9 defers member CLOSE. Other ordinary mounts,
including file emulators, default to immediate CLOSE. The pipeline
remains opt-in and requires a write-back build. Deferral needs no append window or
additional payload buffer.

Use `--no-defer-band-close` for the previous schedule. An explicit
`--defer-band-close` accepts either adapter and fails without a writable
Format 3 pipeline on native v9. Specify either flag at most once and
never together.

The exit report includes `defer_band_close` or `immediate_band_close`
with value 1. `band_close_auto` is 1 when neither flag was given and
0 for an explicit choice. These fields describe the mount policy.
Individual tickets can still close immediately. Use
[`--member-stats`](linux-member-timing.md) to count Linux member commands.

## Where a write waits

With a zero append window, a 1 MiB EOF append passes through the
filesystem write path and an indexed native ticket. The filesystem waits
for the member writes and the ticket's installation. The last ticket for
a non-full band normally runs a synchronous member CLOSE phase. On an
open Linux zone with a valid inventory the adapter observes the zone,
issues BLKCLOSEZONE, then observes it again. Logical volume reports use
in-memory state. Native batches that have later tickets in flight can
already avoid intermediate CLOSEs.

The Linux block layer can split a single member request. Block write
counts do not directly measure CLOSE, REPORT or their latency. A slow
host submission can also include mirror waits, FUSE serialization,
CPU and checkpoint work. Use [path timers](shorafs-request-stats.md)
and member snapshots together to distinguish these costs.

## Hand-off and recovery

* An indexed pipeline ticket with one live volume lease can retain a
  band at 1 MiB or larger. A smaller ticket qualifies only for a
  preflighted, multi-range Format 3 staging pack in one logical zone
  with at least one full stripe of new payload. A carried partial
  stripe does not count toward this threshold. Ordinary small writes,
  GC and source checksum overlap keep their existing thresholds.
* FUA, per-request durability, readback
  verification, maintenance and rebuild keep the existing path. A
  finite open or active budget must exceed its logical admission limit.
  Logical admission still charges every open and active zone.
* One array-wide slot identifies an implicit or explicit open physical
  band. The last non-full ticket records it under its zone lock. The
  next validated physical write to the same ready band takes over the
  close only once submitted. A full zone uses normal finish handling.
  A pre-admission error leaves the existing slot available to drain.
* With a write log, native batches of at least 1 MiB of sealed stripes
  can retain the band automatically. Admission of a contiguous successor
  with at least one sealed stripe transfers the CLOSE to its FIFO batch.
  The array barrier forces even a partial batch before publishing any
  dependent reference. The ordinary pipeline flags do not apply.
* Under a zone lock the slot mutex is acquired only by try-lock.
  Switching streams and managing the retained zone drop the state and
  zone locks before waiting for CLOSE, then revalidate. A contending
  completion uses ordinary CLOSE. Exclusive sections drain the slot
  before changing membership, leases or band ownership.
* A data barrier closes a retained band before the normal member flushes
  and journal or checkpoint publication. A concurrent later ticket may
  have taken over the band. FLUSH still covers its original completion
  cut. All member writes, checksums, FUA and flush semantics are unchanged.
  A failed deferred CLOSE poisons the array and fails the operation
  that drains it. The error can surface on a later write, fsync or
  shutdown. A successful write alone offers no new durability guarantee.
* Clean shutdown must call sync and close as usual. Destruction issues no
  extra I/O. Recovery uses the persisted mapping and physical write
  pointers with the existing remap rules. The slot is volatile.

The [regression cases](../tests/fs/v9_test.cpp) interleave a flush with
ticket completion, run three simultaneous RAID5 streams against the one
slot and inject CLOSE failure on each member. The
[Linux guest test](../tests/integration/linux-zoned.py) ran on all four
layouts. It wrote three page-aligned 1 MiB buffers, synced, performed
partial overwrites and synced again. After one volatile overwrite,
process termination and removal of both staging files and the clean
tier, it checked the array and read the file with reversed member paths.
The same guest also checked v8 option rejection. These tests use
memory-backed `null_blk` members and do not measure HC620 latency.

## Reproduction

```sh
xmake f -m release --benchmarks=y
xmake build shora_fs_append_groups
xmake run shora_fs_append_groups --band-close
```

The [paired CSV](../benchmarks/results/s6-band-close.csv) records one
deterministic model pass per setting. Each case uses four sparse devices,
64 KiB stripe units, 129 ordered 1 MiB appends, one final filesystem
sync and a cold byte comparison after dropping volatile state. The
staged variant configures both scratch devices. The 1 MiB requests
bypass file staging. No append window is used.

| Layout | CLOSE commands | Modelled REPORTs | Model duration, ms | Final sync, ms |
|---|---:|---:|---:|---:|
| RAID0 | 516 → 4 | 1036 → 12 | 210.789 → 172.389 | 16.714 → 17.014 |
| RAID10 | 516 → 4 | 1036 → 12 | 345.197 → 306.797 | 16.746 → 17.046 |
| RAID5 | 516 → 12 | 1036 → 28 | 305.594 → 267.794 | 16.616 → 16.916 |
| RAID6 | 516 → 4 | 1036 → 12 | 345.197 → 306.797 | 16.746 → 17.046 |

Both stage settings give the same counts in this table. Data writes
stay at 516. FUA and flush counts also match within each pair. RAID5
crosses three barriers and leaves its modelled write P99 at 26.628 ms.
The model charges 100 microseconds per command and overlaps independent
members. Moving one four-member CLOSE phase to sync adds 0.300 ms in
this model. No real disk, kernel queue, HBA or firmware timing was
measured here. See [append grouping](shorafs-append-groups.md) for the
separate experiment that changes how much data each ticket carries.

[Source checksum overlap](s6-append-overlap.md) measures a later change to eligible deferred tickets.

## Packed overwrites

Run `xmake run shora_fs_append_groups --packed-close` for the
[paired counts](../benchmarks/results/s6-packed-close.csv). The probe
overwrites a checkpointed 3 MiB file in 4 KiB pages. Each arm uses
64 KiB stripe units, 512 MiB each of file and RAID staging, a 64 MiB
split cache, the staging tree cache and a zero append window.
One sync drains the burst. The probe drops volatile writes, removes
both scratch devices and compares all file bytes on cold reopen.

| Workload | Packs | Member CLOSE, off → on | Modelled REPORTs, off → on |
|---|---:|---:|---:|
| 384 distinct, non-adjacent pages | 6 × 256 KiB | 24 → 4 | 52 → 12 |
| 512 random writes with replacement | 3 packs, 376 unique pages | 12 → 4 | 28 → 12 |

Counts are totals across four members per arm. RAID0, RAID10, RAID5
and RAID6 agree on these counts. The probe counts CLOSE at the member
adapter and the model charges two REPORTs per CLOSE. Within each pair
the data bytes and write commands, metadata writes, flushes, FUA,
journal commits and checkpoint counts match. With more frequent syncs
or a different target band, the slot can drain sooner. These command
counts do not estimate hardware latency.

The regression also runs one proactive writeback turn before sync.
After a successful sync it checks all single-member losses on RAID10,
RAID5 and RAID6 and all two-member losses on RAID6. A separate RAID5
case cuts the remaining packs and sync at 26 device events under five
fault types and four persistence policies. A failed deferred CLOSE
must leave the previous file visible and an I/O error must poison the
live array.
