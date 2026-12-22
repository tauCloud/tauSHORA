# shoraFS experimental mount

The S3 prototype runs on one leased native RAID volume backed by regular-file
zoned emulators. It provides a low-level FUSE 3 frontend, a formatter and a
read-only checker. It is experimental and can fill its append space even when
the directory looks empty. Keep the only copy of every important file elsewhere.

## Build and run

On Linux with xmake, pkg-config, the libfuse3 development package and a working
FUSE mount environment, build the optional frontend and native CLI together.

```sh
xmake f -m release --shorafs=y
xmake shora
xmake shorafs
bin="build/linux/x86_64/release"
python3 tests/integration/shorafs.py "$bin"
```

The integration test creates its own temporary members. For an interactive
example use a separate empty directory and fresh emulators. Run the following
from the repository root in Bash.

```sh
set -e
bin="$PWD/build/linux/x86_64/release"
work=$(mktemp -d)
mkdir "$work/mnt"
members=("$work"/member-{0..3})
for m in "${members[@]}"; do
    "$bin/shora" native-member-create "$m" 1 8 16
done
"$bin/shora" native-array-create raid10 demo 5 "${members[@]}"
"$bin/shora" native-volume-create files 3 "${members[@]}"
"$bin/shorafs" mkfs files "${members[@]}"
echo "$work/mnt"
"$bin/shorafs" mount files "$work/mnt" "${members[@]}"
"$bin/shorafs" check files "${members[@]}"
```

The mount stays in the foreground. In a second terminal use the printed path,
close open files and run `fusermount3 -u PATH`. The first terminal will then
check the unmounted filesystem. To remount, use the same mount command and
member files. Do not repeat mkfs or write to the backing volume with another
frontend. A second format on an initialized root is rejected.

## Files and space

New volumes use [format 2](rfcs/0026-shorafs-extents.md). The same mount
command opens a [format 1](rfcs/0025-shorafs-prototype.md) volume read-only.
Use a fresh volume and copy the files to migrate. Do not run mkfs on an
existing volume.

- Create nested directories, move entire subtrees and atomically replace
  files or empty directories across parents. Names are 1–255 bytes.
  File sizes use signed 64-bit offsets. Writes beyond EOF and truncate
  extensions create holes that read as zeros. Truncation to any shorter
  length hides all removed bytes, including the last partial page.
- Runs of consecutive data use extents of up to 1 MiB each. A file can span
  many extents and zones. Split writes preserve the unmodified edges and
  aligned contiguous appends can coalesce. A small read may verify a full
  extent. The reported block count excludes holes.
- Both conventional metadata and zoned append space must fit. At format time
  use `shorafs mkfs ID --metadata-pages N FILE...` to choose the number
  of 4 KiB pages per member. The default uses one page per full 8 MiB of
  volume capacity, clamped to 384–16,777,216 pages. The requested arena
  must fit alongside the journal and other indexes. Each page budgets
  24 slots on average. An empty file with a name up to 22 bytes takes one
  slot and each additional 47 name bytes or fraction takes another. Each
  extent takes one slot. There is no fixed per-file allocation.
- For example, a 384-page arena has 9,216 slots. A 255-byte name takes six
  slots. A dense 4 MiB file with a short name takes five slots if written
  as four full runs. Fragmentation can require more. Metadata slots are
  reusable after unlink, replacement or truncate. Payload zones still
  require S4 GC. Removing a file does not restore append capacity.

## Limits and durability

- One serialized request loop. No links, xattrs or persistent ownership,
  timestamps and permissions. Directories use mode 0700 and files use 0600.
  Unlink and replacement of an open file return EBUSY. An open directory
  holds a listing snapshot. Mount keeps inode and extent indexes in RAM.
- Direct FUSE I/O bypasses the page cache. Ordinary writes may be volatile.
  Use file fsync, rename, then fsync the affected directories for durable
  replacement. These operations flush the native array on sync. Each FUSE
  request is a separate transaction. Mount and check read all mapped data.
  The checker never repairs media.
- The native RAID engine runs in the application. FUSE provides the kernel
  filesystem interface. The separate ublk lab exports block devices.

## Verification

The [VM run](evidence/s3-shorafs-vm.log) used Linux 7.0.0-44-generic,
libfuse 3.14.0 and disposable files in QEMU. RAID0, RAID10, RAID5 and RAID6
passed the [mounted test](../tests/integration/shorafs.py). Each test moved
a directory with 96 siblings and a large file, killed the server after sync,
ran the checker, remounted, compared data at both ends of a sparse gap,
truncated and extended the file, and removed all entries. RAID10 used an
explicit 512-page arena. The optional `--legacy PATH` argument takes a
format 1 executable. With the frontend and filesystem sources from
`d83f815`, the test also verified journal recovery, EROFS and byte-identical
member files after a read-only mount.

The [simulator](../tests/fs/shora_fs_test.cpp) exercises metadata exhaustion
and slot reuse, 129 nested child directories, a 4 TiB sparse offset, 180
random writes and resizes against an independent byte vector, and semantic
corruption with valid record checksums. The [cut runs](evidence/s3-shorafs-cuts.log)
interrupt file writes, directory replacement, truncate, sparse regrowth,
metadata reuse and checkpoints. Each mirror persistence site is tested with
four fault types and four volatile cache outcomes.

| Mode | Single-zone images | Cross-zone images | Tree and extent images | Total |
|---|---:|---:|---:|---:|
| Write-back | 352 | 448 | 416 | 1,216 |
| Per-request durability | 352 | 512 | 448 | 1,312 |

After the last sync in each scenario the test also assembles each survivor
alone, totaling 1,024 additional assemblies per build on those same images.
Run `shora_tests shoraFS` to repeat. Neither simulated cuts nor process
termination establishes physical power-loss behavior on HC620 hardware.
