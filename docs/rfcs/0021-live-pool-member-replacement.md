# RFC 0021: Planned member replacement in an active pool

Status: experimental implementation qualified on the documented simulator and
dual-kernel file-member VM profiles; see [validation](../vm-validation.md#planned-live-pool-member-replacement).
Builds and evidence for RFC 0020 remain frozen separately.

## Scope

A private same-owner control socket can enroll initialized empty replacements
while a healthy pool is exported. Mirror and RAID5 accept one target; RAID6
accepts up to two in the selected group. This reuses the native durable roster,
replacement epoch, page reconstruction and stripe-copy protocol; there is no
new on-disk format. A failed or degraded active session must still be reassembled
before writable service. Failed-target retargeting is not implemented.

```
taushora admin SOCKET group-status GROUP_UUID
taushora admin SOCKET member-replace SEQUENCE GROUP_UUID SLOT OLD_MEMBER PATH [SLOT OLD_MEMBER PATH]
taushora admin SOCKET member-pause SEQUENCE GROUP_UUID EPOCH
taushora admin SOCKET member-resume SEQUENCE GROUP_UUID EPOCH
```

`SEQUENCE` is the inspected pool catalog sequence. A start checks the current
member identity at every selected slot and requires distinct candidate identities
not already attached anywhere in the pool. Slot preconditions reject replay after
completion. An active job rejects duplicate enrollment. Pause/resume also checks
the durable job epoch and is idempotent while that job exists. These commands do
not change the pool directory sequence or volume identities.

`group-status` reports current members, native writability and an optional job
with epoch, paused state, target identities and progress. Overall pool status
only includes a rebuilding flag per group so its response remains bounded.
Native writability does not mean every translated map has finished reconstruction.

## Concurrency and recovery

Pool-backed block operations hold a compound-transaction guard from native
record append through mapping publication. Replacement enrollment and every
rebuild quantum take the same guard before the pool mutex. The order is compound
guard, block-volume mutex when applicable, pool mutex, native-array mutex.
The pool's own directory is array-backed, so it does not reacquire that guard.
This prevents an index/roster transition between the two durable phases of an
acknowledged translated write. GC copy and reclamation use the same discipline.

The frontend serializes enrollment with its last readiness check and foreground
mutation. Mutations to a fenced native group or translated map remain queued;
reads continue through the native recovery path. An anchor-group metadata fence
can temporarily affect all pool mutations. Existing queue conflict rules keep a
flush behind earlier deferred writes. Outside the fenced group, native writes
can proceed when the catalog is writable. Rebuild and cross-group migration
cannot start concurrently; either job must finish or migration must be cancelled
before starting the other.

A rebuild step performs native checkpoint enrollment, protected index repair and
then bounded stripe-copy/verification work. Pause is available only after native
metadata enrollment becomes writable. After process death, assembly receives the
surviving old and proposed members, prepares protected indexes before writable
export, and retains the persisted data-copy pause. No incomplete candidate is
promoted merely because its path was supplied again.

The guard serializes pool-backed translated mutations across volumes. It does
not prove a latency bound or fairness. A continuous stream modifying the same
native zone can invalidate its rebuild verification repeatedly; completion has
only been tested with a finite foreground burst followed by quiescence.

## Qualification

`tests/pool_rebuild.inc` covers both group positions in all three layouts,
preconditions, migration exclusion, pause/resume, finite interleaved writes and
discard, independent-zone progress, final scrub and maximum allowed target-group
loss. A separate concurrent case runs writer, reader and incremental GC threads
while enrollment and rebuilding execute. Initial Clang results pass 1,477
assertions across these cases, also passing Clang ASan/UBSan with leak detection
disabled. Restarting at all 324 completed rebuild-step boundaries passes 1,404
assertions, including under those sanitizers. Enrollment fault injection passes
2,939 assertions across 210 persistence scenarios, also under Clang ASan/UBSan.
The deterministic-overlap concurrency case passes TSan (85 assertions) in the
baseline VM with per-process ASLR disabled and no suppressions. Both kernels
pass conventional-pool replacement in every layout, including paused reassembly
and independent maximum-loss combinations. Both kernels also pass paired
zoned/block replacement, including both kinds of foreground mutation submitted
during enrollment and verified again after paused process-death recovery.

`tests/integration/live-member-replacement.py` is restricted to designated QEMU
VMs, fresh file members and reserved ublk ID 29. Setting
`TAUSHORA_MEMBER_PAIRED=1` adds zoned data on ID 28 and submits both native and
translated writes during enrollment, before waiting for pause/restart coverage. It exercises active conventional
exports, paused process-death recovery, subsequent foreground writes and flush,
replay rejection, both groups and independent maximum-loss combinations. The
fixture uses checkpointed block maps and paged native checksums. It does not
model physical device power loss or a failure of an already degraded live pool.
