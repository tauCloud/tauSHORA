# shoraFS operations

All commands here are experimental. Keep an independent backup. Supply the
members of one native array in any order, using either emulator files or
labelled Linux HM-SMR devices. Use paths to the original members. Cache files
are never members. Stop mounts and exports before using offline operations.
The member adapters take shared locks for inspection and exclusive locks
for changes.

## Offline status and filesystem check

```sh
shora fs status data a b c d
shora fs fsck data a b c d
shora fs fsck data --repair a b c d
```

`status` opens the committed namespace and reports geometry, native and
filesystem versions, membership, active jobs and allocation in JSON. Capacity
excludes unwritable zone tails. Live bytes count allocated file data. Written
bytes also include discarded data awaiting collection. Reserve is the current
GC estimate. Use `native-inspect` to examine a volume if its filesystem
metadata prevents opening the namespace.

`fsck` scans all reachable records and file contents. Its JSON includes the
transaction, inode and extent counts, and the first findings. A nonzero exit
means the check could not certify the volume as clean. A failure opening
members or assembling the array can occur before any JSON is available.
An incomplete scan invalidates every planned change. A complete scan can
still have outstanding repairs. A clean logical result on surviving members
does not certify every physical copy.

With `--repair`, the command first checks read-only. A clean volume stays
read-only throughout. For an actionable plan it requires the full, idle
roster, obtains exclusive access, checks the array incarnation and checkpoint,
then repeats the scan. It applies just the unambiguous changes in one
transaction and verifies the result on a fresh read-only assembly. See
[RFC 0044](rfcs/0044-shorafs-fsck.md) for the allowed fields and limits.
After an interrupted operation, check again before retrying. Never discard
an unreadable member to make a check pass.

The [process regression](../tests/integration/shorafs-ops.py) verifies
reordered and degraded read-only assembly, lock exclusion, argument handling
and byte-identical no-op checks. The [fault tests](../tests/fs/fsck_test.cpp)
exercise damaged records, journal loss and interrupted publication.

## Growing a volume

```sh
shora fs grow data --zones 128 --metadata-pages 8192 a b c d
shora fs grow data --zones 128 --metadata-pages 8192 --apply a b c d
```

Review the JSON plan before applying. Both values are **absolute**. Zero
or an omitted dimension keeps its current value. At least one dimension
must be specified. The first command only inspects the volume. The second
commits the plan and reopens the members to verify the new geometry.
A retry at the same size performs no write. Shorthand additions, shrink
and degraded growth are unsupported.

The allocator can claim unowned empty zones and extend the pool up to the
native geometry limit. Metadata needs an aligned, zero-filled continuation
of the last index on all members. Use another volume or a separate array
if a later index prevents extending this one. Existing files, other volumes
and the filesystem format are preserved. See the
[commit protocol](rfcs/0046-shorafs-growth.md) and
[interrupted growth cases](evidence/s5-shorafs-growth.log).
