# RFC 0013: pool block translation and shared filesystem exports

Status: bounded implementation; validation results are tracked separately in
`docs/vm-validation.md`. This extends RFCs 0006, 0010 and 0011 without changing
their persistent formats.

## Conventional volumes on a multi-group pool

`BlockVolume` now accepts a shared `NativePool` as well as a `NativeArray`.
Both paths use the same record format, latest-version reconstruction, tombstones,
copy-before-reset GC and protected data-zone storage. The pool view translates
logical zone addresses through the committed extent directory. Header/data
zones may reside in different independent redundancy groups; every group and
the catalog retain their original protection policy.

A pool translation volume requires at least four uniform zones. Its header and
bounded RAM map retain the existing capacity and GC-reserve restrictions from
RFC 0006. Block addresses are always 4096-byte units, even when native pool
sectors are 512 bytes. Only the underlying zoned address mapping changes.
No external cache becomes authoritative.

The following commands take the usual member groups separated by `--group`:

```text
pool-volume-create metadata ZONES GROUPS
pool-block-create metadata BLOCKS GROUPS
pool-block-write metadata LBA INPUT GROUPS
pool-block-read metadata LBA BLOCKS GROUPS
pool-block-discard metadata LBA BLOCKS GROUPS
pool-block-inspect metadata GROUPS
pool-block-gc metadata GROUPS
pool-block-scrub metadata GROUPS
```

Create allocates no additional pool extents: it formats an existing empty pool
volume. The CLI reassembles from member media on every invocation. Scrub checks
the pool and then the reconstructed translation map. A missing/unwritable
backing group or read-only catalog prevents translated mutations. Recovery
requires all of that volume's extents to be readable. Unrelated raw pool
volumes retain their normal extent-level failure behavior.

## View ownership and migration

`NativePool::acquire_volume` grants an exclusive in-process capability. Raw
write/append/zone-management calls and migration initiation require that exact
capability while a view is active; both pointer and shared ownership identity
are checked. Unrelated volumes remain independently usable. Growth is refused
while a volume is leased. This supplements member/array writer fencing rather
than replacing it.

Translation acquires a stable view atomically with checking that its volume has
no pending pool migration. Its private capability prevents a concurrent caller
from initiating a move that would invalidate a partially executed append/GC
operation. Close translated views before moving their backing zones. A header
or data-zone move can then pause, restart, resume and promote through the normal
pool protocol; reopening translation reconstructs the same logical block map.
If such a move is pending after a crash, complete or cancel it before opening
the translated view. Other pool volumes can remain active throughout.

The zoned frontend carries its own capability through dispatch, including
append, zero writes and reset-all. It can reopen with a pre-existing paused move
and defer affected requests as before. Volume capabilities are transient and
are not persistent ownership records.

A translated volume's backing-zone count and logical block count remain fixed
by its existing header. This change does not implement translated-volume growth.
Native and pool growth check the protected map or on-disk block header before
allocating extents. This also protects version-1 volumes after the writer exits.
Multi-group member jobs are managed through their groups; the single-array job
methods on `BlockVolume` reject pool views rather than report misleading status.

## Shared VM exports

A `PoolSession` owns all opened groups, one `NativePool`, and shared maintenance
failure state. The disposable VM daemon adds:

```text
--pool-block VOLUME GROUPS
--pool-block-read-only VOLUME GROUPS
--pool-xfs DATA_VOLUME METADATA_VOLUME GROUPS
--pool-xfs-read-only DATA_VOLUME METADATA_VOLUME GROUPS
```

For a standalone writable conventional export, the frontend checks the budget
of each group independently. Its entire configured native logical zone count
(including the catalog) must fit the group's persisted [v8 logical
limits](../compatibility.md#what-the-ublk-lab-exports). A finite physical
active-zone limit must also leave two slots for replacement. A four-member
RAID5 with 128 open slots per member and unlimited active slots admits up to
125 configured logical zones at the defaults. Read-only conventional exports
consume no new slots. Live group addition applies the same checks. Zoned and
paired exports, including live ranges, still require unlimited physical
resources and writable groups must fit their logical limits.

The paired modes export a zoned realtime device and a conventional metadata
device at consecutive reserved IDs. Names must differ. Both backends share the
same catalog and group objects; each owns its volume capability. The existing
export lifetime owner unwinds partial registration and refuses foreign/live
registrations. The first export drives maintenance, so a pair does not double
the scheduled maintenance work. A maintenance failure fences both exports.

Metadata can continue translating writes while a zoned data request waits for
cross-group migration. A metadata backing-zone move itself is an offline
operation for that translated view. Read-only paired exports permit independent
member losses within every group's protection budget. All committed groups must
still be present, and the VM transport continues to require unlimited physical
open/active limits. Finite pool admission and production live management remain
separate work.

## Acceptance scope

The simulator adds concurrent zoned/translated writers, GC and lease bypass
checks, header/data migration with restart, both sector sizes, and all independent
maximum-loss combinations across two groups. The fault matrix injects every
write/discard/GC persistence event with crash-before/after, torn/dropped writes
and I/O errors, then reopens healthy and with independently rotating maximal
losses in both groups. A separate CLI test checks all maximal-loss combinations.

`pool-paired-ublk.py` checks native migration deferral, metadata progress, ordered
flush, killed-daemon recovery, degraded paired read-only exports, and pending
request shutdown. `native-pool-xfs.sh` formats zoned XFS with protected metadata,
enrolls another group offline, preserves metadata and existing data extents,
then grows the actual realtime volume from 1 to 2 GiB. It resizes mounted XFS,
writes 1025 MiB (more than the original device), verifies complete hashes after
SIGKILL/re-export, and performs strict pool/block scrub. The harness alone is
not a PASS claim; each layout needs a completed log. It does not qualify live
group enrollment, physical hardware power loss or production performance.
