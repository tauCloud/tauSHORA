# S4 · Whole-array portability

The [integration test](../tests/integration/whole-array-portability.py)
moves complete, healthy native arrays between two Linux environments. Only
the four member files per layout cross the boundary. Pool membership comes
from the member labels and commit certificates. No source path list, cache,
user configuration or running daemon is required on the destination.

## Read-only import

After all source writers have synced, cleanly unmount and wait for the
foreground daemon to exit successfully. Keep the source offline for the
entire handoff. Identify all members of one healthy array before mounting.
The following example uses file-backed members and an empty mount point.

```sh
set -- /import/disk-c /import/disk-a /import/disk-d /import/disk-b
shora native-inspect "$@"
shorafs check files "$@"
shorafs mount files /mnt/check --read-only "$@"
```

`--read-only` keeps the initial read-only member handles and assembly,
uses the filesystem checker mode and passes `ro` to FUSE. It rejects
external cache files and write scheduling. The image can be inspected
without opening writable members, starting background GC or closing a
writable array. The same option can be combined with `--linux` for the
Linux member adapter. The test below exercises the file adapter.

After checking contents and inode attributes, unmount, wait for the
daemon, then remount without `--read-only` only if the complete set is
healthy and exclusively available. Stop on ambiguous membership or a
conflicting history. This procedure assumes a clean release and one writer
at a time. It provides no distributed fencing against two hosts writing
simultaneously.

## Reproduce

Use a Linux build containing `shora` and `shorafs`, Python 3, a working
`/dev/fuse`, an unmount helper and local temporary storage supporting
direct I/O. Budget 2 GiB each for temporary files and the transfer
filesystem. The test never takes a block device or a list of existing
arrays. Prepare requires a new directory. Verify only reads that directory
and makes fresh disposable working copies.

```sh
# Source guest, with an empty transfer filesystem mounted at /media
python3 tests/integration/whole-array-portability.py "$bin" \
  --phase prepare --transfer /media/members

# After clean shutdown, attach only the transfer medium to a fresh guest
# read-only. Start the destination with the same build and no host state.
python3 tests/integration/whole-array-portability.py "$bin" \
  --phase verify --transfer /media/members
```

For a single-host regression, omit both `--phase` and `--transfer`.
The default exercises format 2. Add `--format3` to both phases to request
format 3 and check persistent ownership, mode and nanosecond timestamps.
Use root for the explicit change of owner. The optional `--stripe-stage`
adds a separate 128 KiB RAID staging file on the source and checks that
no dirty RAID staging bytes remain after clean shutdown.

For the [native v9 handoff](evidence/whole-array-portability-v9.log),
pass `--format3 --stripe-stage --native-v9` on **both** hosts. The
source creates four 4 KiB-sector members per layout. Each has twelve
1 MiB zones and a 32 MiB metadata region. The five-zone array uses
64 KiB stripe units. The destination checks the native version as
well as the layout before importing the three-zone volume.

## Checks and evidence

The [format 2 run](evidence/whole-array-portability.log) and
[format 3 run with RAID staging](evidence/whole-array-portability-f3.log)
each use two independent QEMU 8.2.2 boots with Linux 7.0.0-44-generic,
separate RAM filesystems and no network. The source exported sixteen
regular files to a disposable ext4 virtio disk. The destination attached
that disk read-only with journal replay disabled. Both ran as root with
new home directories and no user configuration. The logs include the
binary and test digests, boot IDs and both exit codes.

| Four members per layout | Format 2 round trip | Format 3 round trip | RAID bytes staged in format 3 | Mixed sets rejected across both formats |
|---|---|---|---:|---:|
| RAID0 | Pass | Pass | 20 KiB | 6/6 |
| RAID10 | Pass | Pass | 96 KiB | 6/6 |
| RAID5 | Pass | Pass | 32 KiB | 6/6 |
| RAID6 | Pass | Pass | 96 KiB | 6/6 |

- Each member has eight 1 MiB simulated zones and 16 MiB of metadata
  space in the v8 trials. A three-zone shoraFS volume holds a nested payload with a
  cross-page overwrite, a sparse file extending past 4 GiB and a saved
  inode snapshot. Payload bytes and holes are checked independently.
- The source pins the payload in a clean tier, stages an overwrite and
  syncs files and directories. File staging handled 8 KiB per array in
  both runs. The format 3 run also exercised RAID staging. Both layers
  reported zero remaining dirty bytes before their files were discarded.
  The daemon must exit successfully and all four members must accept
  simultaneous exclusive locks before export.
- The destination changes all paths and supplies slots in order 2, 0,
  3, 1. It disables file and stripe read caches. Shared locks stay held
  through inspect, check and read-only mount to catch accidental exclusive
  opens. The mount must report read-only, reject creates with `EROFS` and
  leave every byte of every member unchanged.
- The destination reverses the order for writable assembly, renames and
  overwrites the payload, syncs the file and directories, unmounts, then
  rotates the order again for read-only verification. Format 2 presents
  fixed modes and mounting-user ownership. Its snapshot comparison assumes
  the same mounting UID/GID on both ends. Format 3 additionally checks
  UID 12001, GID 12002, mode 0640, explicit atime and mtime, and the
  original ctime to nanosecond precision before the destination reads the
  payload. A second snapshot follows the destination update.
- A separate copy of a current member tests duplicate identity. An
  unrelated array with the same pool name and geometry tests foreign
  membership. Two independently valid copies of the same array commit
  different volume maps at the same generation, then contribute two
  members each. Inspection, filesystem check and a mutating volume-create
  attempt must reject each mixed set for the expected reason. Both valid
  histories must retain their previous generation.

The separate v9 run passed all four layouts, including the three
mixed-history rejections per layout. The source drained all file and
RAID staging bytes. The destination verified each imported payload,
updated it without caches, synced it and checked it again on remount.
The SHA-256 of the 1,280 MiB transfer image was identical before and
after the second boot. The two guests shared no writable state.

Physical transfer between two machines remains untested. This exercise
covers clean handoff only. It makes no claims about pool-internal migration,
degraded import, hot removal, physical power loss or hardware performance.
