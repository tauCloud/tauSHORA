# RFC 0008: Shared native and translated exports

Status: implemented experiment; filesystem qualification is recorded separately
in [VM validation](../vm-validation.md).

## Purpose and ownership

Zoned XFS needs a conventional metadata device as well as its zoned realtime
device. Two independent `NativeArray` objects cannot safely write the same
members: they would have independent checkpoint state and writer ownership.
The paired VM frontend instead owns one shared array, exports one native volume
as a zoned device and a different volume through `BlockVolume` as a conventional
device. Both devices' acknowledged writes therefore use the array's existing
redundancy, checksum and publication protocols. No on-disk schema changes are
introduced by this RFC.

`NativeArray::acquire_volume` returns an exclusive, process-local capability.
The array stores only a weak reference, so destruction of the last owning view
releases it. A `BlockVolume` holds this capability from before recovery/format
until destruction. The native frontend similarly leases its named volume.
Mutations to leased extents require the same pointer and shared ownership
identity; raw global and volume-relative operations cannot bypass the view.
Growth of a leased volume is rejected. Reads and repairs that preserve logical
contents remain possible. These capabilities prevent conflicting views within
one process; adapter writer leases and file locks still fence other writers.

The array mutex serializes mutations, reads and rebuild microsteps. Each block
view also protects its own mapping with a mutex. The lock order is block view
then array; the array never calls back into a view. Concurrent metadata GC and
native appends can interleave at array-operation boundaries. This provides
correctness, not a foreground latency guarantee or parallel media scheduling.

## Frontend lifecycle

Inside the marked disposable QEMU guest only:

```
ublk --disposable-vm ID --xfs DATA_VOLUME METADATA_VOLUME FILE...
ublk --disposable-vm ID --xfs-read-only DATA_VOLUME METADATA_VOLUME SURVIVORS...
```

`ID` is the zoned realtime export; `ID + 1` is the conventional metadata export.
Both backends must validate before either kernel registration is created.
Readiness is announced only after both devices start. Each registration has an
owner that stops its worker and deletes only its own successfully added device.
Failure to acquire the second ID unwinds the first registration. A live foreign
registration is never reclaimed. The earlier marker/UID/exited-PID checks still
apply to reclaiming a dead native registration.

The writable mode uses one set of file writer locks, completes pending CMR
publication before exposing devices, and runs shared rebuilding once from the
control thread. The read-only mode opens survivors read-only, skips publication
repair and background rebuilding, and marks both devices read-only. Degraded XFS
recovery must use `ro,norecovery`; this path does not replay a dirty journal.

For finite physical zone resources, the native frontend conservatively reserves
all non-data logical zones from the open-zone budget and an additional repair
reserve from the active-zone budget. A geometry with no remaining data budget
is rejected rather than advertised as unlimited. Current file-based filesystem
acceptance uses unlimited resource geometry; this is not finite-resource
hardware qualification.

## Boundaries

Block translation retains its bounded in-memory map and synchronous recovery/GC
limitations. Formatting a translated volume does not permanently prohibit raw
native access after its view closes; callers must still use the correct volume
format. Paired startup is transactional only for kernel registrations, not for
earlier durable CMR recovery. Live enrollment, live translated-volume growth,
production ublk replay and physical HDD adapters remain separate work.

The protected-XFS harness checks startup rollback, clean-unmount daemon death,
absent-member reconstruction of both devices, fsync during rebuilding, dm-linear
realtime growth, and one maximal-loss read-only mount per layout. These are
regular-file/VM tests. They do not represent host power loss, physical-drive
qualification, exhaustive filesystem crash points or sustained near-full loads.
