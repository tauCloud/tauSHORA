# RFC 0019: live pool administration and fixed-range zoned exports

Status: experimental implementation; qualification is recorded separately in
`docs/vm-validation.md`. This extends the disposable-VM frontend. It does not
introduce a production service or promise bounded foreground latency.

## Ownership and control protocol

The pool ublk process owns its existing member locks, native arrays, pool and
volume leases throughout administration. `taushora admin SOCKET COMMAND ...`
connects to the optional `--control SOCKET` listener. No second process opens the
same members to mutate their catalogs.

The listener is an AF_UNIX SOCK_SEQPACKET socket in a real, caller-owned private
parent directory (0700), with mode 0600 and same-effective-UID peer checks on both
ends. It never removes a preexisting path. Normal shutdown unlinks only the
socket inode created by that instance. After SIGKILL, the operator must reconcile
the dead process and its stale socket before removing the path and restarting.

Requests and responses use versioned CRC-protected frames, at most 64 KiB. There
are at most 64 arguments of 4096 bytes each. No shell parses arguments. Invalid
frames are rejected before dispatch. The server retains at most 16 idle clients,
expires them after five seconds, and accepts/dispatches at most four per poll.
Handlers run on the owning main thread; limits on packet work are not latency
bounds on storage operations. Large error text is bounded before replying.

The client sends once and never retries. A disconnect or deadline after sending
is an ambiguous outcome: the HDD mutation may still commit. Inspect status and
extents before deciding what to do next. Every mutation takes the expected pool
catalog sequence as its first argument; a stale sequence is rejected before
mutation. Background migration also changes this sequence. It is a precondition,
not a permanent operation identifier or an exactly-once transport guarantee.

## Commands

Read-only commands:

- `status`: pool identity/sequence, attached groups, volume identities and zone
  counts, migration state, session health and active exports. Exports reference the
  volume UUID, avoiding repeated escaped names that could otherwise exceed the
  packet bound at the maximum directory size.
- `extents VOLUME OFFSET COUNT`: a page of at most 64 logical-to-group mappings.

Mutation commands (all begin with `SEQUENCE`):

- `group-add SEQUENCE MEMBER...`: enroll an already initialized, compatible
  native group. File and supported Linux zoned member discovery use existing
  ownership and geometry checks. Limited-resource groups are not accepted by this
  frontend.
- `volume-create SEQUENCE NAME ZONES [GROUP]` and
  `volume-grow SEQUENCE NAME ZONES`: allocate an unexported volume or extend it.
- `move-start SEQUENCE VOLUME ZONE TARGET paused|running`: persist the initial
  migration state in one catalog publication. Starting paused never exposes an
  intermediate running intent, including after a crash.
- `move-pause SEQUENCE`, `move-resume SEQUENCE`, `move-cancel SEQUENCE`.
- `grow-export SEQUENCE VOLUME ZONES ID`: append durable pool extents and expose
  exactly that new range through another zoned ublk device.
- `range-export SEQUENCE VOLUME FIRST ZONES ID`: expose an existing, uncovered
  range, including one retained after interrupted registration.

All mutations reject a read-only or failed session. IDs must be in the lab range
20–31, absent in the kernel or a confirmed dead registration of this frontend
owned by the same UID, and different from the process's other exports.
At most 12 exports are supported per process. There is no live export-removal
command. Range overlaps are rejected. Planned healthy-member replacement is
specified separately in [RFC 0021](0021-live-pool-member-replacement.md). Live
translated block-volume growth remains separate work.

## Leases and migration races

NativePool permits growth and migration with the owning ordinary zoned-volume
lease. A missing, foreign or aliased token is rejected. Stable views, including
BlockVolume, cannot authorize either operation even with their own token.
Range exports of one volume share the same token inside the owning process.

A source-zone mutation waits while migration is active, including a paused job;
unrelated zones continue. Starting a migration is serialized with the worker's
final readiness check and execution. Checking readiness only in the queue scan
would race with a newly published migration and spuriously fail a write. The
existing deferred-I/O queue retains the request and orders flushes behind it.
Pool session failure releases deferred requests with errors rather than leaving
them waiting for a job that can no longer advance. None of this measures a strict
worst-case pause: catalog commits and allocation still use synchronous storage
operations and existing pool locks.

## Growth publication and recovery

Direct UPDATE_SIZE did not update the kernel zone table in either measured
profile, even where the capacity ioctl succeeded. Instead, each PoolBackend has
an immutable first-zone/count view. Reports, write pointers, zone append results,
reads, writes and reset operations are translated to that range; the original
export never silently gains access to its new neighbor.

`grow-export` checks the ID and range first, commits pool growth, then registers
and starts a fresh ublk device whose initial zone table covers the appended
range. The original process and export remain active. The administrator can
suspend an owned dm-linear mapping, reload a table including the new export,
resume it and resize the mounted filesystem. The daemon does not choose or
modify arbitrary device-mapper tables.

Filesystem acceptance is independent of the block geometry. The measured
baseline Btrfs single-device resize reports success but cannot allocate the
appended zones; see the kernel-source audit in the validation evidence. The
`btrfs-add` harness variant instead creates a separate protected pool volume and
uses Btrfs device addition. It must restore both volume exports after restart
and is only a limited alternative to the default single-volume requirement.

The HDD commit and kernel registration are not atomic. If registration fails
(or the process dies between them), growth remains durable. Reconcile catalog
sequence, volume size, extents and owned exports; use `range-export` for the
uncovered tail rather than issuing growth again. A failed dynamic startup cleans
up only its own registration and does not stop healthy published exports.

After reassembly, exporting the entire expanded volume as one fresh device is
also valid: the logical extents and volume UUID did not change. `--range FIRST
COUNT` can instead preserve an initial view before restoring the other ranges.
Both paired native-XFS and plain zoned pool modes accept this option; translated
block mode does not.

## Validation scope

`control socket` and `live pool leases` test packet/permission/path behavior,
error propagation, ambiguous timeout without replay, owning/stable lease rules,
paused intent persistence and migration. `live pool faults` injects crash-before,
crash-after, torn, dropped and I/O-error events into owner-authorized growth and
paused migration start, then independently loses maximum-budget members in both
groups. It checks acknowledged data, UUIDs, old/new catalog recovery, persisted
pause state and subsequent migration/scrub.

`tests/integration/live-control.py` exercises active kernel exports, enrollment,
sequence/lease/range rejection, tail-only reset, migration and ordered flush in
both ranges, SIGKILL, tail re-export and degraded HDD-only recovery for mirror,
RAID5 and RAID6. `live-pool-filesystem.py` keeps Btrfs or native zoned XFS mounted
through enrollment, range creation, dm reload and resize while foreground fsync
writes continue. It writes 1025 MiB past the original 1 GiB limit and verifies
all payload hashes after SIGKILL/reassembly. The scripts are tests, not evidence
of passing runs; consult the validation log table for measured outcomes.
