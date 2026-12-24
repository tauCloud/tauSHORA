# shoraFS experimental mount

The shoraFS prototype leases one native RAID volume on Linux HM-SMR
members or regular-file zoned emulators. It provides a low-level FUSE 3 frontend, a formatter and a
read-only checker. It uses [batch GC](rfcs/0028-shorafs-batch-gc.md) to
recover space during idle periods and under write pressure. Keep the only copy of every important file elsewhere.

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

## Linux HM-SMR and Optane

Use `--linux` only with a preassembled set of labelled whole native
members. All members must be idle. The adapter claims the block devices
exclusively, checks geometry and opens their metadata and zoned views.
It does not label devices or create a RAID array. Use a dedicated
disposable volume. Keep both cache paths outside the mount.

Given an existing **empty** native volume named `files`, an array of
member paths in `members`, a mount point in `mnt` and a writable
filesystem on the SSD in `ssd`, run initialization once.

```sh
"$bin/shorafs" mkfs files --linux --metadata-pages 512 "${members[@]}"
"$bin/shora" cache-file-create "$ssd/clean" 65536
```

For each read/write mount, choose a fresh scratch filename. The
following example reserves 64 MiB of staging plus the file header.
The directory must already exist and support direct I/O and allocation.

```sh
"$bin/shorafs" mount files "$mnt" --linux --tier "$ssd/clean" --tier-direct \
    --stage "$ssd/new-stage" 67108864 "${members[@]}"
```

Omit `--stage NEW_PATH BYTES` to keep just the read tier. Omit both
tier options as well for HDD-only operation. After unmount, check
using `"$bin/shorafs" check files --linux "${members[@]}"`. Recovery
requires no cache file. The staging file can contain user data. Use a
private directory and retire old files after unmount. An existing path
is never overwritten by `--stage`, even after a failed mount.

- `--tier-direct` selects direct I/O on a labelled clean tier and
  rejects missing or unusable files at startup. Ordinary `--tier`
  allows buffered I/O and can fall back to RAM.
- `--stage` is opt-in and requires the write-back build. Use a
  multiple of 4096 bytes, at least 8192. Overwrites up to 64 KiB
  fitting in half the configured area are eligible. With less than
  1 MiB of staging, 64 KiB requests go directly to the HDDs. Extensions,
  appends and larger writes bypass dirty staging. A small sequential
  overwrite can qualify. Staging uses direct I/O and CRC32C.
- `--batch-appends` enables a single volatile 1 MiB buffer in the
  write-back build. It combines consecutive 4 KiB-aligned appends of
  128 KiB to less than 1 MiB. This option works with or without Optane.
  Reads and stat include the pending tail. A full batch, a conflicting
  write, idle maintenance or sync publishes the pending bytes. Check
  sync for delayed errors even on an HDD-only mount.
- `--pipeline-writes` enables an 8 MiB volatile window for continuous
  aligned appends and in-file overwrites of 128 KiB to less than 8 MiB.
  It also groups relocation writes and packs dirty ranges. It requires
  the write-back build and takes precedence over `--batch-appends`.
  See [publication and recovery](rfcs/0035-shorafs-pipeline.md) and
  the [Optane capacity comparison](shorafs-capacity.md).
- The maintenance worker combines dirty pages under age and occupancy
  pressure. It can fill short gaps with checked data in a dense range.
  For staging areas of at least 16 MiB, the worker starts at 8 MiB
  dirty and adapts the trigger to 4–8 MiB using measured drain cost.
  When the backlog exceeds the trigger by at least 2 MiB, the next
  eligible write helps drain up to 1 MiB. This trades some write
  latency for less work at sync. The worker and foreground share a mutex.
  An ordinary write may complete before reaching the HDDs. Check
  `fsync` for publication, capacity or device errors. A corrupt dirty
  page causes an error. Clean cache corruption can fall back to HDD.
- `--no-stripe-cache` disables array read caching for comparisons.
  After orderly unmount a JSON record on stderr reports dirty, peak,
  staged, replaced, bypass, dirty-hit and drained bytes, as well as
  drain counts, foreground pressure, clean-tier activity, append
  batches and separate drain and HDD barrier timing in nanoseconds.
  [GC counters](rfcs/0036-shorafs-gc-slices.md#interpreting-unmount-counters)
  include separate read and publication times in microseconds.
- See [ordering and thresholds](rfcs/0034-shorafs-t1.md) and
  [measured HC620 results](shorafs-optimized.md). No physical power-loss
  qualification has been performed.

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
  aligned contiguous appends can coalesce. A writable mount retains up to
  64 MiB of CRC32C prefix states for page-range verification. Extents
  without them still require a full read. The reported block count
  excludes holes.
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
  reusable after unlink, replacement or truncate.
- A deleted or overwritten extent releases its append space when GC resets
  its zone. The allocator separates recently rewritten regions from cold data.
  On volumes with at least four zones the evacuation target varies from one
  to four zones. With at least 20 zones the allocator may lend up to half
  the last zone if a different victim still fits in one contiguous
  tail. With the pipeline enabled, a partially filled source can
  qualify if all its live and unwritten sectors together fit in
  half a zone.
  Keep additional free space for the largest pending append.
  A large write can still fail with ENOSPC. The three-zone example above
  has no protected reserve.

## Cache and collection

The foreground mount enables a 16 MiB clean read cache. Recently repeated
reads admit 4 KiB pages. Use `--cache-bytes N` for another RAM budget
in bytes, `--cache-bytes 0` to disable caching, or `--manual-only` to
disable automatic admission. Put mount options before the member paths.
To add a disposable clean tier, first create a dedicated regular file
outside the mount with `shora cache-file-create NEW_PATH SLOTS`, then
pass `--tier PATH`. Mount never formats the tier. An unavailable tier
can be omitted on the next mount. The RAM and external read caches hold only clean data.

Use an existing regular file on the mounted volume. In the second terminal,
set `file` to its path and put `shorafs` on PATH. This example assumes
at least 8 KiB of file data.

```sh
shorafs cache prefetch "$file" 0 8192
shorafs cache pin "$file" 4096 4096
shorafs cache stats "$file"
shorafs cache unpin "$file"
shorafs cache drop "$file"
shorafs gc "$file"
```

Omit both range arguments to select the entire file. Ranges cover every
page touched and must end within the file. Prefetch is evictable. Pin
holds pages in the same RAM budget. An oversized selection fails. Unpin
makes the selected pages evictable. Drop clears the file's pins and pages
and changes the optional tier's attachment. Content changes retire that
file's cached version. A rename or GC move preserves its pins. Pins do
not survive remount.

Each command returns JSON with mount-wide cache capacity, resident and
pinned bytes, demand hits, misses and promotions, volume capacity, live,
written and reserved bytes, and cumulative resets, relocated and reclaimed
bytes. Manual GC attempts up to four victims on the volume. An unchanged
reset count means there was no eligible victim. A background worker checks
for low space after 25 ms of inactivity. With `--pipeline-writes` and
at least four zones it can also collect during foreground traffic,
releasing the mutex between [relocation turns](rfcs/0036-shorafs-gc-slices.md).
On pipelined volumes with at least 20 zones, the worker checks for
garbage up to a sixteenth of a zone before the reserve, capped at
32 MiB. An allocation under pressure can help with one turn before
borrowing space. See [reserve rules and counters](rfcs/0037-shorafs-reserve.md).
If a safe loan cannot fit,
allocation can still wait for synchronous collection. The maintenance
worker never runs on read-only mounts.

The reset count tracks durable logical releases. Writable format 2 mounts
can queue up to eight [physical resets](rfcs/0029-shorafs-deferred-reset.md)
on arrays without open or active limits. Old physical bands stay pinned
until every member finishes. Writes can wait for a band or a queue slot.
Clean shutdown waits for pending jobs. A reset failure requires reassembly.
Each durable release can group up to four physical resets per member.
Under physical pressure GC limits new destinations to protect foreground
writes. The allocator still enforces the persistent remap reserve.

Applications can use the [versioned ioctl](../include/tau/shora/fs/control.hpp)
or call the [C++ filesystem](../include/tau/shora/fs/shora_fs.hpp) directly.
The following calls assume a serialized instance `fs` and regular file `ino`.

```cpp
using action = tau::shora::shora_fs::selection;
fs.cache_file(ino, action::pin, 0, 4096);
auto pages = fs.cache_stats();
fs.cache_file(ino, action::unpin);
bool reclaimed = fs.collect();
auto space = fs.stats();
```

For group reclamation use `fs.collect_batch(4)`. A serialized service can
call `fs.maintain()` between requests or use the [worker](../include/tau/shora/fs/maintenance.hpp)
and hold its `acquire()` guard for every access to the filesystem.
C++ owners can set `array_options::deferred_reset_limit` before opening
the array and call `array.drain_resets()` to await physical completion.
Enable `array_options::schedule_reclamation` and use
`open_zoned_files(paths, true, true)` with threaded queues to match the
[mount policy](rfcs/0030-shorafs-scheduling.md).
See [cache semantics](file-cache.md) and the [95% retest](shorafs-schedule.md).

Use `shorafs mount ID DIRECTORY --merge-flushes FILE...` to try
[adjacent data barriers](rfcs/0031-shorafs-adjacent-flush.md). A reset
can reuse a successful whole-file flush that covers all prior writes.
Its new pointer records still need a durable flush. This option defaults
to off. See the [640 MiB pressure study](shorafs-pressure.md) for the
throughput and latency trade-offs.

On writable Linux file members, add `--early-writeback` to ask a worker
per member to submit dirty payload ranges ahead of the next data barrier.
It can be used alone or with `--merge-flushes`. This experimental option
defaults to off and requires range writeback support. A worker error
fails persistence on that handle. File and directory fsync remain
necessary. See [ordering](rfcs/0032-shorafs-writeback.md) and
[writeback measurements](shorafs-writeback.md).

The optional `--pace-resets` flag gives the foreground a brief window
before physical reset dispatch. Space pressure and drains override it.
On a limited member a single partially written physical band keeps
the release group synchronous. See [dispatch rules](rfcs/0033-shorafs-reset-pacing.md)
and the [NAS simulation](shorafs-pacing.md). Linux members reject
`--merge-flushes` and `--early-writeback`, which operate on emulated files.

## Limits and durability

- One serialized request loop. No links, xattrs or persistent ownership,
  timestamps and permissions. Directories use mode 0700 and files use 0600.
  Unlink and replacement of an open file return EBUSY. An open directory
  holds a listing snapshot. Mount keeps inode and extent indexes in RAM.
- Direct FUSE I/O bypasses the page cache. Ordinary writes may be volatile.
  Use file fsync, rename, then fsync the affected directories for durable
  replacement. With staging, sync drains pending updates before the native
  barrier. Several updates can share an extent transaction. A crash can
  preserve only parts of unsynced writes. Mount and check read all mapped data.
  The checker never repairs media.
- The native RAID engine runs in the application. FUSE provides the kernel
  filesystem interface. The separate ublk lab exports block devices.

## Verification

[Staging tests](../tests/fs/staging_test.cpp) cover partial updates,
pressure, corruption, interrupted multi-page writes, failed drains and
HDD-only recovery. The [Linux VM test](../tests/integration/linux-zoned.py)
accepts `--shorafs-only PATH_TO_SHORAFS` alongside the existing CLI
and adapter arguments. It requires the disposable guest and the
[shoraFS integration helper](../tests/integration/shorafs.py) on the
same path as the script. See [verification results](evidence/s4-optimized.log)
for both backends and the interrupted append and staging checks.

The [batch GC tests](shorafs-gc.md) extend this coverage to the idle
worker, grouped release, reserve lending and power interruption during
reclamation. The results below describe the initial S4 build.

The [S4 VM run](evidence/s4-shorafs-vm.log) repeats the mounted tests below
with automatic promotion, range controls, manual GC, forced process exit,
manual-only remount with a missing external tier on all four layouts.
The expected missing-file warning confirms fallback without recreating
the tier. Failed selections leave earlier pins intact and the legacy
read-only mount rejects collection.
The [S4 regressions](../tests/fs/gc_test.cpp) include 95% live occupancy
on all four layouts, degraded reassembly where redundancy allows, stale
pins, corrupt and unavailable cache records, stream placement, packing
across files and reserve exhaustion.

The [GC cuts](evidence/s4-shorafs-cuts.log) interrupt two relocation packs,
the flush and reset path, subsequent reuse and checkpoint on a mirror.
Each site uses before, after, torn and dropped operations crossed with
four volatile cache outcomes. Each image is checked once with both members
and again with each member absent. A subset of pre-completion cuts with
volatile data discarded also reopens writable, retries collection, writes
and syncs. These checks reuse the images counted in the first column.

| Mode | GC images | Single-member assemblies | Writable resumes |
|---|---:|---:|---:|
| Write-back | 640 | 1,280 | 80 |
| Per-request durability | 704 | 1,408 | 96 |

### Earlier S3 coverage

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
