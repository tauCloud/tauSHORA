# shoraFS experimental mount

The shoraFS prototype leases one native RAID volume on Linux HM-SMR
members or regular-file zoned emulators. It provides a low-level FUSE 3 frontend, a formatter and a
read-only checker. It uses [batch GC](rfcs/0028-shorafs-batch-gc.md) to
recover space during idle periods and under write pressure. Keep the only copy of every important file elsewhere.

The [native RAID version](native-v9.md) is independent of the filesystem.
For new sparse HC620-sized arrays select `--format 9` at array creation
and `--format 3` when formatting the filesystem. Existing arrays and
filesystems keep their versions on ordinary mounts.

[RFC 0048](rfcs/0048-shorafs-snapshots.md) proposes read-only filesystem
snapshots and file clones. Only the ownership model runs in the test
suite. The mount does not support either operation.

[Format 4](rfcs/0049-shorafs-version-history.md#library-implementation)
supports [version history](#version-history) on native v9. An administrator can sample and
read old versions and keep a file or a directory with its descendants.
Deleted names and contents can remain readable. GC can discard cached
data. A read across lost bytes fails. A keep requires complete data,
survives point expiry and counts as used space until released.
Use the ordinary write path. Format 4 refuses append batching,
pipelining, file and stripe staging, the external cache tier, bounded
readers, write-back log binding, growth and upgrade.

## Format 3 write log

[Bind a log](shorafs-operations.md#write-log) on native v9, then add
`--write-log FILE` for each leg in order to `mount` or `check`.
Read-only and writable opens replay the committed suffix. Sync commits
on every leg. See the [foreground measurements](shorafs-foreground.md).
Keep the log legs through restart. A single leg can
lose acknowledged writes on device failure regardless of RAID level.
Ordinary unmount joins the worker, commits outstanding writes and
leaves the log bound. It can interrupt a grouped overwrite with
no queued native dependency. Add `--drain-log` at writable mount
to install the remaining changes on disk at clean unmount. It uses
the worker's grouped turns without retention or pacing. Between turns
it reports remaining dirty pages and records to stderr every five
seconds while draining.
For damaged native replicas, unmount and use
[`shora fs log-repair`](shorafs-operations.md#write-log) with the original log legs.

[Writes over 64 KiB](rfcs/0047-durable-write-back-log.md#large-writes)
normally append whole pages to the array. The log holds references
and any partial edge pages. Request size is negotiated up to 1 MiB. With
`--kernel-cache`, consecutive smaller buffered appends can share a
native batch of [up to 8 MiB](shorafs-logged.md#timed-streams).
Small overwrites stay in the log. During remap or behind at least
64 dirty pages, aligned appends can use up to 8 MiB of inline frames.
Behind dirty pages the limit rises to 16 MiB if the native queue
fills, the worker is flushing or 8 MiB was already dirty before the
burst. Both limits are capped at 1/32 of the ring.
At the hard reference limit, aligned appends can continue inline
behind this backlog. Preflight covers every frame and mandatory copy.
A sync covering new references waits for the array flush before
committing on every leg. This can include a sync on another file.

Dirty bytes include pages held only in the log. A [separate image
cache](shorafs-logged.md#memory-at-the-frame-limit) keeps recently used
pages. A miss reads the log and checks the image against the recorded
CRC32C. A failed read or checksum retries the other leg if available.
If no copy verifies, the session fails. Recovery still checks every
configured leg on a writable open.

With automatic RAM caching, writable mounts can reuse [installed
pages](shorafs-parallel-reads.md#installed-pages) for parallel aligned
4 KiB reads. Try RAM, then a verified copy still in the log ring.
On failure read the current file normally. Larger reads keep the
native scan path. Cache drop clears both indexes for the file.
`shorafs cache stats FILE` and the exit report count RAM hits
(`log_installed_hits`), log hits (`log_installed_log_hits`), absent
keys (`log_installed_misses`) and stale or unverifiable candidates
(`log_installed_rejected`).

The [worker](rfcs/0047-durable-write-back-log.md#mounted-service)
handles the recovery checkpoint and remap before installing log data.
Cap the first installation of a recovered dirty log at 1,024 pages.
[Grouped installation](shorafs-logged.md#grouped-installation)
can combine up to 16,384 inline pages in one 64 MiB pack, including
aligned overwrites, appends, up to 8,192 new regular files and
attribute records at unchanged size.
Other inline turns take up to 1,024 records, or up to 2,560
with at least 16 MiB dirty and no inline append burst. Each turn
replays at most 128 MiB of direct overwrites including hidden versions.
New bindings use version 5 heads and frames for both alignments.
Drain and detach older formats with their writer.
A bound filesystem uses context 6 when anchored and context 7 while it has
[slot deltas](rfcs/0053-shorafs-slot-deltas.md).
After an overwrite batch starts a suffix, every edit appends to it.
Reopen reads the base and suffix into a shared table. Budget 64 bytes
per logical slot plus directories and modified chunks. Drain and
collection can leave the suffix in place. The worker rebuilds the
dense tree in verified slices when the next ticket would exceed
the arena or table limits. It can start earlier on an idle, empty log.
Offline detach finishes the conversion
even with no dirty log bytes.

The first pending write schedules a log commit
after 29 s, even for hot pages. Use fsync for a durability guarantee.
At 64 cold pages the worker looks for a quiet interval or a wide
batch. It runs alongside light streams and [spaces turns](shorafs-random-writes.md#hdd-load)
during seeks once half the observed room is gone.
Cold pages become due at 30 s, hot pages at 60 s idle or
30 minutes total. On a group-capable mount, a single close rewrite
counts toward the cold trigger. Repeated rewrites can join a waiting
pack after 10 s without another write. Pressure can force earlier placement.
The [admission clock](shorafs-random-writes.md#admission) spaces
writes only near the last turn of credits. Reads and barriers skip
this delay. Size the [file arena](shorafs-random-writes.md#file-arena-for-a-log)
with the log. Drain before downgrading a large log to a writer
limited to 1,048,576 frames.

Requests continue during background HDD checkpoints. The reference
window counts superseded versions. Below 2 GiB of usable ring it
covers the ring size or 128 MiB, whichever is larger. Larger rings
[charge spans and checksum states](rfcs/0047-durable-write-back-log.md#large-writes).
A [stream](shorafs-logged.md#streams-after-small-files) can defer
namespace installation until 200 ms idle. The worker can still install
mappings under pressure while retaining hot pages.
While inline data is pending, direct writes leave room in this window
for later requests. Retiring the inline prefix releases this allowance
even before the oldest reference retires.

A compact direct overwrite replacing dirty images can spend most of
this allowance immediately. While it advances, the worker waits up to
200 ms for the next overlap if all inline pages lie on the same file
ahead of the stream or within 16 MiB behind it. This can delay cold
placement past 30 s. Commit deadlines, sweeps and pressure still apply.
The log retains charges for hidden images until verified retirement.
Allow space on the volume for these charges, new data and GC.
Up to 16 MiB of direct writes can queue behind a funded pack in the
same zone. Refused direct writes retry in order of arrival. Any other
request short of credits yields to funded requests and
retries after each turn. A full ring can require several turns to
release a segment. Large reads, native barriers, large ZERO_RANGE or GC
can still stall the queue. Concurrent writes already queued at sync
can share a log commit. During foreground log I/O the shared receiver
can admit funded inline writes for the next commit. See the
[latency model](shorafs-logged.md#mounted-worker-latency) and
[packet timings](shorafs-logged.md#mounted-request-path-over-pipes).
Use `shorafs cache stats FILE` for live counters, also printed on exit.
`log_min_free_append_pages` counts 4 KiB pages on the zoned volume
after reservations. Check ring bytes, frames and file slots separately.
Set `SHORA_LOG_TRACE=1` for turn sizes, triggers, remaining credits
and individual pacing and refusal waits on stderr.
Dirty, retained (hot) and pinned bytes count whole inline pages.
Occupied bytes include pending records and the held floor segment
prefix. Batch, page, copy, background batch and space retry counts
cover this mount. Dirty pins are unavailable,
so `log_pinned_bytes` is zero. Existing `cache pin` selects clean RAM
copies only. Content changes invalidate them.

Use the normal FUSE cache, worker and request statistics options.
With multiple workers and no FUSE read-ahead, a writable log mount
[unlocks for cold 4 KiB fills](shorafs-parallel-reads.md#write-log-mounts)
even on the first miss. Whole inline pages also allow unlocked reads
on read-only log mounts. Use `--no-parallel-reads` for serialized reads.
Staging, external tiers, native cache tuning, `--retain-read-hints`,
bounded reads, member statistics and the admin socket are unavailable
with the log.

## Build and run

On Linux with xmake, pkg-config, the libfuse3 development package and a working
FUSE mount environment, build the optional frontend and native CLI together.

```sh
xmake f -P . -m release --shorafs=y
xmake -P . shora
xmake -P . shorafs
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

A failed array mutation fences the mount. Requests report EIO, including
failures of internal transfer bounds. File ranges past the signed offset
limit report EFBIG. Unmount exits with failure after a poisoned write.
Discard both staging files and reassemble from the members. Only writes
covered by a successful durability barrier are guaranteed to survive.

Build `shorafs_dispatch` as well for the failure sweep. It uses fresh
regular files and four FUSE workers. The second command needs a working
FUSE mount environment.

```sh
python3 tests/integration/shorafs-poison.py "$bin"
python3 tests/integration/shorafs-poison.py "$bin" --mounted
```

## Version history

Use native v9. Allocate at least four logical zones for keeps. On a
fresh volume, run `shorafs mkfs files --format 4 MEMBERS...`. Add
`--history-seconds N` at mkfs to change the one-hour period. Mount
normally. Deleted contents and names can remain readable. Protect
access to the member files as well as the mount.

A writable mount samples changed state once per interval. A manual
point starts a new interval. A keep of the current version leaves
the timer alone. A point covers requests received and applied by
the daemon. Sync dirty mappings and flush application buffers first
if their contents must be included. There is no history directory.

Run the mount and history commands as UID 0 for administrator access.
The usual FUSE mount-owner restriction still applies. The daemon checks
the caller on every history ioctl, including reads of files they own.
Use the mount root for MOUNT and an absolute path inside the volume.
POINT and KEEP are decimal IDs from the corresponding commands.

```sh
shorafs history point MOUNT
shorafs history points MOUNT
shorafs history list MOUNT POINT /work
shorafs history stat MOUNT POINT /work/file
shorafs history read MOUNT POINT /work/file 0 4096
shorafs history missing MOUNT POINT /work/file
shorafs history keep MOUNT POINT /work/file
shorafs history keep MOUNT now /work
shorafs history keeps MOUNT
shorafs history copy MOUNT keep:KEEP /work/file NEW_FILE
shorafs history release MOUNT KEEP
```

Use either a point or `keep:KEEP` for list, stat, read, missing and
copy. For an unmounted volume replace MOUNT with `--offline files`
and append the members, as in `shorafs history points --offline files
MEMBERS...`. Offline and read-only mounts refuse point, keep and release.

Reports use one JSON object per line. Names and paths are hexadecimal
bytes. Read writes raw bytes at the requested offset and length.
Discard its output on error. Copy publishes a new private file after
reading and syncing all bytes, then syncs its directory. An existing
destination is never replaced. Missing verifies the file and reports
lost byte ranges with an exclusive end and cause. A read across a
gap fails with EIO. An expired point or released keep gives ESTALE.

A directory keep freezes membership and contents. The root cannot be
kept. Promotion checks every file and fails as a unit on loss. Only
release removes the guarantee. `df` includes displaced kept data once.
`shorafs cache stats FILE` reports `live`, `kept_history`, their sum
`used` and `reclaimable_history` in bytes. Filesystem status reports
the same fields with a `_bytes` suffix. Cached points expire under
metadata pressure and their data can be lost on a zone reset. Keeps
need space for their manifests, displaced data and evacuation.

## Linux HM-SMR and Optane

Use `--linux` only with a preassembled set of labelled whole native
members. All members must be idle. The adapter claims the block devices
exclusively, checks geometry and opens their metadata and zoned views.
It does not label devices or create a RAID array. Use a dedicated
disposable volume. Keep all cache paths outside the mount.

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
  [Grouped allocation](rfcs/0038-shorafs-staging-groups.md) keeps
  64 KiB groups available for bursts. The unmount record counts
  single-page replacements reusing a dirty entry in `fast_replacements`
  and scratch write requests in `slot_writes`.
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
  Small packed writes contribute to a [512 KiB sample](shorafs-t1-service.md)
  across successful publications, excluding idle time and failed attempts.
  Under pressure, [smaller zones](evidence/s6-gc-small/README.md) can
  start a fully funded evacuation with less than 8 MiB to reclaim. This
  can shorten sync at the cost of more frequent foreground waits.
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

## Native read budgets

On a writable or read-only mount, each of these options takes one
positive decimal byte count in multiples of 4096. The unmount JSON
reports the configured values in bytes. Setting any of them also
requests the report on a read-only mount.

| Mount option | Default | Maximum | JSON field |
|---|---:|---:|---|
| `--stripe-cache-bytes` | 64 MiB | 1 GiB | `stripe_cache_bytes` |
| `--read-inflight-bytes` | 64 MiB | 256 MiB | `read_inflight_bytes` |
| `--readahead-window` | 8 MiB | 64 MiB | `readahead_window` |

The cache holds verified sealed shards. A budget below one stripe unit
disables it. The forward window uses at most half the cache, shared
between streams. RAID10 can also read a separate span on the other copy.
The in-flight limit controls admission of speculative reads. Demand can
exceed it. File caches, index pages and the FUSE `--read-ahead` window
have separate budgets. With parallel reads, writable logged RAID10 can
temporarily add up to 512 MiB of verified shards for
[fragmented scans](shorafs-parallel-reads.md#fragmented-scans).
The native window and in-flight limits still apply.

On concurrent members, a sustained single RAID10 scan can
[queue two paired refills](shorafs-read-sequence.md#queued-refills).
A read waits for a refill covering its range. Other streams and
layouts keep synchronous read-ahead. `--no-stripe-cache` disables
both native caching and read-ahead. It conflicts with these options.
On writable Format 3 and 4 mounts, a demand for one checksum
interval up to 64 KiB can leave all its verified shards in this cache
for the next page.
This also applies after a [parallel fill](shorafs-parallel-reads.md).

This mount uses the lab RAID10 read budgets.

```sh
"$bin/shorafs" mount files "$mnt" --stripe-cache-bytes 1073741824 \
    --read-inflight-bytes 268435456 --readahead-window 8388608 "${members[@]}"
```

## RAID staging and dispatch

See [small synchronous writes](shorafs-barriers.md) for the member
commands, barrier counts and measurements on ordinary v9 mounts. See
[RAID10 with both stages](shorafs-stage-io.md) for the SSD transfers,
HDD dependencies and read counts. A single indexed write draining the
file stage at sync can use the RAM tail directly.

A separate `--stripe-stage NEW_FILE BYTES` on a write-back mount stages
partial stripes in the native RAID layer. It can run alone or alongside
`--stage` for file overwrites. Use a new, distinct file for each, separate
from any clean tier. Reserve at least 8 KiB in multiples of 4 KiB, plus
the file header. Direct I/O and preallocation are required. For example,
on an existing writable test volume with file-backed members:

```sh
"$bin/shorafs" mount files "$mnt" --stripe-stage "$ssd/raid-new" 67108864 \
    --stage "$ssd/files-new" 134217728 "${members[@]}"
```

Complete stripes go directly to members. An outstanding tail can be
committed to the protected HDD journal. Discard both scratch files after
unmount. Never reattach them for recovery. Success of a file sync requires
recovery from the HDD members alone. The unmount JSON reports file
staging separately from RAID staging. Compare `stripe_staged_bytes`,
`stripe_bypass_bytes`, slot I/O, peak and final usage, pressure and timed
drains, contention, corruption and device errors. See the
[RAID protocol](rfcs/0040-raid-stripe-staging.md).

The default request loop has one worker. Opt in with `--workers 4` and
test a bounded sequential read window with `--read-ahead 65536`.
With multiple workers and no FUSE `--read-ahead`, ordinary writable
Format 3 and 4 mounts can [overlap queued 4 KiB misses](shorafs-parallel-reads.md)
in the stripe cache. Use `--no-parallel-reads` to disable this or
`--parallel-reads` to include isolated requests. The latter selects
32 workers unless an explicit `--workers` count is supplied.
[Request statistics](shorafs-request-stats.md)
measure the unlocked interval separately. On Format 3 RAID10,
[`--nearby-mirror-reads`](native-read-choice.md) can choose between
two idle members using their last issued read positions.
On Format 3 with native v9 RAID6 and the stripe cache enabled,
[`--join-raid6-reads`](s6-raid6-read-order.md) can join adjacent runs
when full stripes arrive out of order. Both layout options default to off.
[Frontend tests](shorafs-frontend.md) distinguish concurrent dispatch
from serialization of filesystem transactions. Multiple workers on a
writable bound volume share a [logged receive loop](shorafs-workers.md).
Use `--classic-loop` for the original libfuse pool.
With multiple classic workers, `--clone-fd` asks libfuse for a
separate device descriptor per worker. Omit it for the shared descriptor.
On libfuse 3.18 or newer,
[`--fuse-uring-depth 4`](shorafs-fuse-uring.md) requests an alternate
transport and reports actual ring use by operation. Use `--read-only` without
external caches for the [first mount after moving a set](whole-array-portability.md).
On a read-only mount, file and directory `fsync` check that the session
is live and succeed without publishing a transaction. There are no dirty
writes in that session. This does not flush any other writer.

Format 3 and 4 mounts validate the namespace, extent ownership and checksum
proofs before serving requests. Both read-only and writable mounts verify
file contents on access, including kept versions in Format 4. If redundancy
cannot recover damaged data, reading the affected range returns `EIO`.
Use `shorafs check` for a full scan before use.

### Locating damage

Without a write log or pending rebuild, `shorafs check` and `shora fs fsck` first
scrub the whole array. On damage they write JSON to standard error, then run the usual
filesystem check. The exit status still reflects that check. A readable file
can have a damaged replica. See [mounted scrub](shorafs-operations.md#mounted-jobs)
for the same report on a live volume. The [offline checks](shorafs-open.md#offline-checks)
read replicas in physical runs and diagnose individual pages.

### Checking or mounting a large Format 3 namespace read-only

```sh
shorafs check files --bounded a b c d
shorafs mount files /mnt/view --read-only --bounded --workers 4 a b c d
```

Use [`--bounded`](shorafs-bounded.md) for an occasional read when keeping all
inode and name records in memory would be expensive. The check reads all
live data. The mount verifies file data on demand and requires
`--read-only` explicitly. Omit file cache settings, external caches,
read-ahead and write scheduling. Native page and stripe caches have
separate budgets. The daemon reports `bounded` as 1 at unmount.

Directory entries follow descending inode order. A seek back across
directory pages can restart the scan, and each name lookup can read the
whole chain. For a full metadata inventory prefer [`shora fs list`](shorafs-operations.md#low-memory-inventory-and-range-export).
The default mount keeps the normal in-memory namespace and name order.

### Writable append groups

Two independent controls for writable Format 3 require `--pipeline-writes`.
[`--append-window-mib 4`](shorafs-append-groups.md) collects contiguous
appends in a 2 to 8 MiB window. Adding
[`--align-append-window`](shorafs-append-groups.md#ending-a-window-on-a-zone-or-stripe-boundary)
can end a group early at a request boundary. It requires an explicit
window and reports `align_append_window` when enabled. Grouping is off
by default. The daemon reports `append_window_bytes` only with a window.
Check `append_batches` and `append_bytes` to see how much data used grouping.

On writable Format 3 mounts over native v9, `--linux --pipeline-writes`
enables [deferred member CLOSE](shorafs-band-close.md) by default.
Use `--no-defer-band-close` for the previous schedule. File members
default to immediate CLOSE. An explicit `--defer-band-close` works on
either adapter and requires a writable Format 3 pipeline on native v9.
Check sync for delayed CLOSE errors.

### Checkpoints and GC

On a writable mount in write-back mode, `--checkpoint-page-target N`
requests a checkpoint at an existing commit boundary if any deferred
index would write at least N nonempty CoW pages. This also applies to
contiguous changes. It leaves the commit timer and the on-disk dirty
page limits unchanged. A single batch can overshoot the target, and
the hard limits and journal can still force earlier checkpoints.
The [overlay study](s6-overlay-limit.md) separates the creation
budget from this runtime setting. The daemon reports
`checkpoint_page_target` only if configured.

For Format 3 with `--pipeline-writes` and at least 16 MiB of file
staging, [`--gc-audit-nodes N`](shorafs-maintenance.md#resumable-reference-checks)
lets background GC yield while checking live references before a
reset. Valid budgets range from 256 through 65,536. A required
foreground placement may still finish the scan synchronously.
Both scheduling options are disabled by default.

## Files and space

The default is [format 2](rfcs/0026-shorafs-extents.md). For new
filesystems, `shorafs mkfs ID --format 3 MEMBERS...` opts into
[format 3](rfcs/0041-shorafs-format3.md). Format 1 is
[read-only](rfcs/0025-shorafs-prototype.md). Copy files from format 1
to a fresh volume. Never run mkfs over an existing filesystem.

For an existing format 2 test volume, back up its contents and stop
all users. Run the following offline, adding `--linux` before any
options on physical members. Growth is optional. Pick a larger page
count only if enough contiguous metadata space follows this index.

```sh
"$bin/shorafs" check files "${members[@]}"
"$bin/shorafs" grow files --metadata-pages 1024 "${members[@]}"
"$bin/shorafs" upgrade files "${members[@]}"
"$bin/shorafs" check files "${members[@]}"
```

Growth is available to formats 2 and 3 at the end of the arena and
does not enlarge the RAID volume. Upgrade builds shadow records while
the old graph remains reachable. It needs spare slots for that graph.
A final root change activates format 3. After interruption check the
reported format and rerun the command. There is no in-place downgrade.
An ordinary mount never converts the format.

Formats 3 and 4 use an on-disk extent tree, runs of up to 8 MiB and checksums
at 64 KiB intervals for new long runs. On arrays with a stripe unit
that is a multiple of 64 KiB, these intervals follow physical shards.
An extent can start with a short interval, without padding the write.
See the [extent record](rfcs/0041-shorafs-format3.md). Lookups load tree paths on
demand. Mount scans metadata for ownership, ordering and overlaps.
The ordinary [overlap check](shorafs-tree.md#physical-overlap-on-large-volumes)
reuses an 8 MiB maximum bitmap and tracks address order at eight bytes
per zone for volumes larger than 256 GiB. Logged open checks
[physical runs and gaps](shorafs-logged.md#logged-open-profile) in one pass.
The namespace, free-slot bitmap and zone accounting still grow with
their respective sizes. The [inode attributes](shorafs-attributes.md)
include UID, GID, mode and three timestamps. Attribute and checksum
slots cost additional metadata. The following slot examples and
1 MiB run limit apply to format 2.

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
  to four zones. Except on Format 4, volumes of at least 20 zones may
  lend up to half the last zone if a different victim still fits in one contiguous
  tail. With the pipeline enabled, a partially filled source can
  qualify if all its live and unwritten sectors together fit in
  half a zone.
  Keep additional free space for the largest pending append.
  A large write can still fail with ENOSPC. The three-zone example above
  has no protected reserve.

## Cache and collection

### Linux kernel cache

For new names, see the [small-file costs and benchmark](shorafs-small-files.md).
Name caching helps repeated lookups. A first lookup of a distinct name can still miss.

Add `--kernel-cache` before the members to try one-second name and
attribute caching and retain regular file pages across opens. With
`--write-log` on a writable mount, one stream per directory can reuse
kernel directory pages. Rewinding starts a fresh view.

```sh
shorafs mount files "$mnt" --kernel-cache --workers 4 "${members[@]}"
```

The default still uses zero timeouts and direct FUSE I/O. The option
relies on the volume lease and a single namespace writer. Linux handles
`O_DIRECT` and shared mappings. Ordinary writes still reach the daemon
before completion. FUSE writeback caching stays off. For mapped writes,
sync the mapped file itself before relying on a directory barrier.
See [coherence and limits](shorafs-posix.md#kernel-cache).

For concurrent O_DIRECT overwrites of one file on a writable bound mount,
[`--parallel-direct-writes`](shorafs-workers.md#direct-opens) requires
`--kernel-cache` and OPEN. This mode excludes live buffered handles on
the same inode and shared mappings of direct handles.

For frequent reopens on writable formats 3 and 4, try `--kernel-cache --no-open`
without `--read-ahead`. On Linux with NO_OPEN_SUPPORT a warm open, read
and close can then stay in the kernel. Unlink can cost an extra orphan
edit. Reopened files use a barrier for successful fallocate and ordinary
writes for range copy destinations. New files keep their CREATE handles
and the usual range operations.

Budget separately for reclaimable kernel pages, dentries and inodes.
The same bytes can also occupy the daemon's file, read-ahead and stripe
caches. `--cache-bytes`, `--bounded` and the cache ioctls only control
daemon memory. A kernel hit bypasses the daemon's request counters,
relatime update, liveness check and media verification. Cached data can
hide a failure. Check sync errors and remount after daemon failure.

### Daemon caches

The foreground mount enables a 16 MiB clean read cache. Recently repeated
reads admit 4 KiB pages. Use `--cache-bytes N` for another RAM budget
in bytes, `--cache-bytes 0` to disable caching, or `--manual-only` to
disable automatic admission. Put mount options before the member paths.
To add a disposable clean tier, check the byte counts with
`shora cache-file-plan SLOTS`. Create a dedicated regular file
outside the mount with `shora cache-file-create NEW_PATH SLOTS`, then
pass `--tier PATH`. Mount never formats the tier. An unavailable tier
can be omitted on the next mount. The RAM and external read caches hold only clean data.

Both commands report `payload_bytes` for usable cache data, `media_bytes`
for the record cache including its own headers and `file_bytes` for the
regular file including the two device headers. Compare `stat` length
with `file_bytes`. Sparse allocation can initially consume less disk
space. Each staging file has only the two device headers in addition
to its requested capacity.

The default policy promotes a verified page on a repeat access. With
[`--tier-random`](shorafs-tier-random.md), an isolated single-page read can fill an unused or
retired slot on its first access. Multi-page reads bypass this policy.
It requires automatic admission, at least one RAM page and a working
`--tier` at mount. The option can be combined with `--tier-direct`.
With writable Format 3 and file staging,
[`--tier-recent-writes`](shorafs-recent-writes.md) can also admit
recently published random 4 KiB overwrites for later reads.
Removing the tier after unmount never invalidates the HDD copy.
The daemon reports `tier_hits` and `tier_misses` for actual external
lookups. A cold page with no trusted proof bypasses that lookup, so the
sum is smaller than the number of file reads in a cold run.

Both `mount` and `check` accept [`--index-cache-pages N`](shorafs-v9-index-cache.md).
The limit applies independently to the file index and native checksums.
Ordinary opens default to 64 decoded pages each from the recovery walk.
[Logged opens](shorafs-parallel-reads.md#write-log-mounts) default to
131,072 file pages from filesystem open and 8,192 checksum pages from
assembly. An explicit value from 1 through 65,536 sets both. This RAM
budget is independent of file pages, stripe read-ahead and Optane.
Format 3 can also hold [verified records during open](shorafs-open.md).
That temporary allocation ends when the filesystem walk returns.

On a writable Format 3 mount, [`--split-cache-bytes 67108864`](s6-split-cache.md)
reserves up to 64 MiB of volatile per-page checksums. Small overwrites can
use them to split an existing extent after matching its on-disk checkpoint.
The option accepts 4 KiB through 1 GiB. Omit it to keep this cache disabled.

Use an existing regular file on the mounted volume. In the second terminal,
set `file` to its path and put `shorafs` on PATH. This example assumes
at least 8 KiB of file data.

```sh
shorafs cache prefetch "$file" 0 8192
shorafs cache pin "$file" 4096 4096
shorafs cache stats "$file"
shorafs cache tier "$file"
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

`shorafs cache tier FILE` returns a read-only snapshot for the whole mount.
Use any readable regular file on that mount, preferably a separate marker
file if a benchmark is exercising a sequential read-ahead stream. No range
arguments are accepted. Opening and closing the marker reads no file data.
The ioctl samples the counters under the mount guard without forcing a
sync or loading the tier. The equivalent C++ call is `fs.tier_stats()`.

| JSON field | Meaning |
| --- | --- |
| `enabled`, `slots` | Boolean device availability and configured number of 8 KiB record slots. No tier returns false and all zeros. A failed tier retains its last counts and capacity. |
| `hits`, `misses` | All actual record probes, including manual warm-up and any multi-page lookups. Cold reads lacking a trusted checksum can bypass probing. |
| `writes` | Completed record fills, including manual selections. |
| `errors`, `corrupt` | Tier failures and invalid records observed during probes. |
| `eligible` | Automatic demand reads within one 4 KiB page that missed RAM and reached the enabled tier policy, including cold reads with no checksum. |
| `eligible_hits` | The subset of those reads served from a verified external record. |

Classification uses the original filesystem request before EOF clipping
or splitting around dirty pages. Short reads inside one page count. Reads
crossing a page boundary, manual prefetch or pin, RAM or dirty-stage hits,
read-ahead window hits, and internal reads to align a write do not count.
A request that discovers an I/O failure counts once. Later reads bypass the
disabled device. In manual-only mode both eligibility counters stay zero.

Take snapshots immediately before and after each workload on the same
mount. The external hit fraction among eligible requests is
`Δeligible_hits / Δeligible`. If the denominator is zero, report the
fraction as unavailable. The raw probe count `hits + misses` omits
proofless misses. Record verification and warm-up as separate intervals
to keep their reads out of the measured delta. Other readers on this
mount also contribute. Dropping cached data preserves counters. A remount
starts a new series. An older daemon rejects the new ioctl. A failed
query leaves the cache state unknown.

The other commands return JSON with mount-wide cache capacity, resident and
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

The reset count tracks durable logical releases. Writable format 2 and 3 mounts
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

See the [Linux operation and errno table](shorafs-posix.md) for sparse
seeks, hole punching, zero ranges, short range copies, atomic name
exchange and unsupported operations.

- No symbolic links or xattrs. An inode stores one name, so hard links
  are outside the current formats. `link` returns EPERM and `st_nlink`
  is 1 for every named file. Tools that treat a failed link as a request
  to copy keep working. See the [Git workload test](shorafs-git.md).
- Formats 1 and 2 report the mounting user's IDs, directory mode 0700
  and file mode 0600. Formats 3 and 4 persist these attributes.
- On writable format 3 and 4 mounts, unlink and rename switch the name at once
  even while the old file is open. Existing handles keep the old file,
  with a link count of 0. Its space returns after the last close and the
  kernel's last lookup reference. After a crash the file has no name and
  the next writable mount frees it. A read-only mount hides it and leaves
  its space allocated. An `O_PATH` descriptor alone keeps a replaced file.
  With zero-message opens it also keeps an unlinked file. An ordinary
  open racing with unlink and re-creation of the same name can fail with
  ESTALE after the kernel's one retry. Replacement by rename does not
  have this window. Builds that predate this rule reject a volume
  still holding such a file. On format 2 both operations return EBUSY
  while the old file is open. The [regression](../tests/integration/shorafs-unlink.py)
  covers concurrent opens and process loss.
- Ordinary mounts share [paged listing snapshots](shorafs-directory.md)
  until the namespace changes. Each [logged handle](shorafs-logged.md#pending-files)
  saves the original successor of each changed range and a restart key
  every 64 entries read. A long-lived handle can retain every old name.
  Formats 1 and 2 keep all extent records in RAM.
- Direct FUSE I/O is the default. Ordinary writes may be volatile.
  Use file fsync, rename, then fsync the affected directories for durable
  replacement. A [file or directory sync](shorafs-sync.md) covers all
  earlier changes, including staged updates to other files. Several
  updates can share an extent transaction. A crash can
  preserve only parts of unsynced writes. The checker reads all mapped data
  and never repairs media. Format 3 and 4 mounts defer data verification
  to reads. Older formats also read mapped data during mount.
- The native RAID engine runs in the application. FUSE provides the kernel
  filesystem interface. The separate ublk lab exports block devices.

## Verification

Run `python3 tests/integration/shorafs-open.py "$bin"` to test fragmented
remounts and RAID10 data loss on file members. Add `--dispatch` with
`shorafs_dispatch` built to run the same cases over pipes without a mount.

Run the common suites with the release binaries in `bin`. The history
fixture also needs `shora_test_history`. It uses a private mount
namespace with the invoking user mapped to UID 0.

```sh
set -e
t=tests/integration
for f in 3 4; do
    python3 "$t/shorafs.py" "$bin" --format "$f"
    for suite in posix attributes kernel-cache; do
        python3 "$t/shorafs-$suite.py" --bin-dir "$bin" --format "$f"
    done
    python3 "$t/shorafs-ops.py" "$bin" --format "$f"
    python3 "$t/shorafs-unlink.py" --bin "$bin" --format "$f"
    python3 "$t/shorafs-sync.py" "$bin" --format "$f"
    python3 "$t/shorafs-git.py" "$bin/shora" "$bin/shorafs" --format "$f"
done
unshare --map-root-user --mount --propagation private \
    python3 "$t/shorafs-version-history.py" "$bin"
```

For a bound mirrored log run the eight common commands above with
`f=3` and `--logged` on each. The offline operations test also checks
refusals against byte snapshots. With `shora_test_logged_session` built,
run `python3 tests/integration/shorafs-log-scrub.py "$bin" --mounted`
for native repair before and after drain. Omit `--mounted` to use the
session helper throughout. With `shorafs_dispatch` built, run
`python3 tests/integration/shorafs-log-overlay.py "$bin" --mounted`
to list a changing directory while a member checkpoint waits.
Run `python3 tests/integration/shorafs-log-readdir.py "$bin" --mounted`
for cache request counts, concurrent listings and directory cookies.
Run `python3 tests/integration/shorafs-log-service.py "$bin" --mounted`
for the 32-worker probe on a fresh mount with one 4 GiB log.
For libfuse packets without a mount, run

```sh
python3 tests/integration/shorafs-reads.py "$bin" --logged --dispatch
python3 tests/integration/shorafs-kernel-cache.py --bin-dir "$bin" --logged --dispatch
python3 tests/integration/shorafs-log-scrub.py "$bin" --dispatch
python3 tests/integration/shorafs-log-dispatch.py "$bin"
python3 tests/integration/shorafs-log-dispatch.py "$bin" --bench
python3 tests/integration/shorafs-log-overlay.py "$bin"
python3 tests/integration/shorafs-log-service.py "$bin"
python3 tests/integration/shorafs-log-service.py "$bin" --bench
python3 tests/integration/shorafs-log-fuzz.py "$bin"
python3 tests/integration/shorafs-log-fuzz.py "$bin" --grouped --runs 6 --jobs 2 --steps 75 --seconds 2400
```

The grouped run starts each trace with two random page permutations.
Sample the installation counters at member barriers, require a batch
over 16 MiB and kill the daemon during the second round. Seeds 1 to 6
cover RAID10, RAID5 and RAID6 at both log alignments. Mix namespace
changes with collection, scrub, repair and remounts in shuffled order.
Force a fold with a smaller suffix limit. Time synchronous writes,
direct references and reads during its slices, then compare all files.

For slot deltas use the `shora_tests` filters `write log slot deltas`,
`write log fold cuts` and `write log large cuts RAID10 deltas`.
Repeat the last with RAID5 and RAID6. The fold test interrupts a
mixed edit, a direct checkpoint between fold slices, a carried image,
collection, repair and offline detach.
For a mounted check of the dirty suffix and the detached file run
`python3 tests/integration/shorafs-log-stream.py "$bin" --mib 4096 --rewrite 4096 --group-stop`.

The default fuzz run sends concurrent requests to a small logged volume
and compares every reply with a model of the tree. It fills some of the
volumes, kills the daemon and requires the replayed tree to equal some
prefix of the request order that includes everything a sync has
acknowledged. It also detaches, checks and rebinds the log. A longer
run on a memory disk is much faster:

```sh
TMPDIR=/dev/shm python3 tests/integration/shorafs-log-fuzz.py "$bin" \
    --seed 1000 --runs 2000 --steps 1500 --jobs 4 --seconds 1200 --out .
```

Some configurations add a delay to each device barrier through
`SHORAFS_TEST_DELAY` (microseconds). Otherwise a memory disk finishes an
installation before any request can overlap it. A failure leaves its
trace in `--out`. `--replay TRACE` repeats it and `--reduce TRACE` looks
for a shorter one. Concurrent requests can take another order in each
run, so a trace need not fail every time.

Split the packet tests with `--case` and one of `namespace`,
`background_commit`, `groups`, `overlap`, `crashes`, `credits`, `segment`,
`pressure` or `layouts`. The `credits` case holds a member barrier through
three zone crossings, then waits one checkpoint for slots. The `segment`
case needs two checkpoints to release a log segment. For CPU per
write and queued load see the [buffered checks](shorafs-logged.md#buffered-writes).

With FUSE, run `python3 tests/integration/shorafs-logged.py "$bin" --extents`
for two interleaved sparse files, truncate, regrowth, process loss,
replay and detach. Run `python3 tests/integration/shorafs-logged.py "$bin" --space`
for 18,000 files created before and after binding. It reports the first
zone crossing and the slowest append, fills to statfs and checks detach.
Use `python3 tests/integration/shorafs-logged.py "$bin" --backlog` for
four log capacities of scattered writes, SIGKILL, replay and detach.
Use `python3 tests/integration/shorafs-logged.py "$bin" --stream` for
direct and buffered writes followed by a stream with concurrent 4 KiB
overwrites and O_DSYNC, daemon loss, replay, drain and detach.
The logged RAID10 case in `shorafs.py` also exercises four synchronous
writers through rename, truncation, daemon loss and remount.

[Random sequences](shorafs-model.md) of all operations with power cuts
compare every format with an independent model.

Without a mount, use `--offline` on the history fixture for the
read-only CLI and checker. Use `--dispatch` on the history and kernel
cache tests with the `shorafs_dispatch` target for libfuse over pipes.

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

## Collection and foreground request timing

[Admission checks](rfcs/0039-shorafs-admission.md) let staged writes
and bypass windows advance collection before they use the last
contiguous tail. The worker, foreground placement and explicit sync
can all incur GC work. The mounted request loop remains serial.

`shorafs mount ... --trace-requests ...` emits one buffered line on
standard output for each successful write and sync callback, including
directory sync. Redirect it to a local file outside the mount. A full
pipe can delay replies. The option is off by default. Each row gives

```text
IO tid W|S entered_ns acquired_ns done_ns gc_us fallbacks turns drain_ns barrier_ns
```

The three timestamps use the Linux monotonic clock. They mark callback
entry, acquisition of the maintenance lock and the end of service just
before logging and replying. The other values are per-request deltas
under that lock. GC time includes foreground relocation, GC barriers
and logical resets. A sync drain can include GC, so the two durations
overlap. The final barrier is the sync's array flush. On a logged mount it
covers the callback's own group wait and log sync. Work that runs
on the worker while a request is waiting is outside the foreground
counters. Buffered lines may be lost on termination. Trace rows alone
cannot recover the kernel or client portions of queueing. The
[concurrent benchmark](../benchmarks/README.md#concurrent-hc620-overwrites)
joins each row to the client thread and syscall interval.
