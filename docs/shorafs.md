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

## Limits and durability

- One serialized request loop and one flat directory with 32 regular files,
  up to 1 MiB per file. The underlying volume can run out of space first.
  No subdirectories, links, sparse allocation, GC, xattrs or persistent
  ownership, timestamps and permissions. The root is owner-only, files use
  mode 0600. Truncation supports zero length. Unlink and replacement of an
  open target return EBUSY.
- Direct FUSE I/O bypasses the page cache. Ordinary writes may be volatile.
  Use file fsync, rename, then directory fsync for durable replacement.
  Both sync operations flush the native array. Mount and check verify all
  mapped blocks. The checker never repairs media.
- [RFC 0025](rfcs/0025-shorafs-prototype.md) specifies publication, crash
  recovery and allocation. The CMR index stores metadata and the array
  journal. No external cache or translated block map is needed. The format
  is provisional. File cache integration and zone reclamation belong to S4.
- The current RAID implementation runs in the application. FUSE provides the
  kernel filesystem interface. The separate ublk lab exports block devices.
  The native RAID engine, FUSE frontend and shoraFS are not kernel modules.

## Verification

The [VM run](evidence/s3-shorafs-vm.log) used Linux 7.0.0-44-generic, libfuse
3.14.0 and disposable files in QEMU. RAID0, RAID10, RAID5 and RAID6 passed
the [mounted test](../tests/integration/shorafs.py), including killing the
server after directory fsync, checking, remounting and comparing bytes.

The [simulator](../tests/fs/shora_fs_test.cpp) also checked stale inode and
zone generations, corruption, partial writes, cross-zone allocation,
space exhaustion and missing members. In each of the [two builds](evidence/s3-shorafs-cuts.log)
the mirror experiment interrupted a write, file sync, replacement, directory
sync and checkpoint sequence. Four fault types combined with four cache
outcomes give 16 recovery images per persistence event.

| Mode | Single-zone events | Cross-zone events | Total recovery images |
|---|---:|---:|---:|
| Write-back | 22 | 28 | 800 |
| Per-request durability | 22 | 32 | 864 |

Each recovered file had to match the complete old or new version and every
acknowledged sync. After the directory acknowledgement the test also checked
each possible survivor, for 640 additional assemblies per build.
Run `shora_tests shoraFS` to repeat.
Neither process termination nor simulation establishes power-loss behaviour
on HC620 hardware.
