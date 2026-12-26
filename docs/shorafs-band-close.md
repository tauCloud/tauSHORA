# Deferred member CLOSE for leased shoraFS writes

Use `--pipeline-writes --defer-band-close` on a writable Format 3 mount
over native v9. The default keeps the previous CLOSE schedule. This
experiment needs no append window or additional payload buffer.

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
CPU and checkpoint work. Measuring actual member and ioctl times on
the target system is needed to attribute a real throughput gap.

## Hand-off and recovery

* Only indexed pipeline tickets of at least 1 MiB with one live volume
  lease can retain a band. FUA, per-request durability, readback
  verification, maintenance and rebuild keep the existing path. A
  finite open or active budget must exceed its logical admission limit.
  Logical admission still charges every open and active zone.
* One array-wide slot identifies an implicit or explicit open physical
  band. The last non-full ticket records it under its zone lock. The
  next validated physical write to the same ready band takes over the
  close only once submitted. A full zone uses normal finish handling.
  A pre-admission error leaves the existing slot available to drain.
* Under a zone lock the slot mutex is acquired only by try-lock.
  Switching streams and managing the retained zone drop the state and
  zone locks before waiting for CLOSE, then revalidate. A contending
  completion uses ordinary CLOSE. Exclusive sections drain the slot
  before changing membership, leases or band ownership.
* A data barrier closes a retained band before the normal member flushes
  and journal or checkpoint publication. A concurrent later ticket may
  have taken over the band. FLUSH still covers its original completion
  cut. All member writes, checksums, FUA and flush semantics are unchanged.
  A failed deferred CLOSE fails the operation that drains it and poisons
  the array. A successful write alone offers no new durability guarantee.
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
