# shoraFS on Linux

This is a code audit of the [low-level FUSE operations](../apps/shorafs/main.cpp)
and [filesystem library](../src/fs). It covers calls used by applications
and the kinds of checks in the generic group of xfstests. The repository's
[fstests smoke test](../tests/integration/fstests-smoke.sh) runs other
filesystems over ublk. It does not exercise this mount.

The table assumes a writable Format 3 mount, an accessible path and a
live array. Format 2 also supports range operations and exchange. Format 1
is read-only. Linux can reject a request before the daemon sees it, for
example with EROFS on a read-only mount or EACCES on traversal. Errors
below are positive errno names. A successful call has no errno to check.
The last column says whether implementing the operation requires a new
filesystem format.

| Operation | Current behaviour | Errors and limits | Format change |
|---|---|---|---|
| symlink, readlink | Only regular files and directories exist. | EPERM on creation, EINVAL reading a regular file as a link | Yes |
| link | Each inode has one name. Named files have link count 1. An open unlinked Format 3 file has count 0. Directory count is fixed at 2. | EPERM for another name, EEXIST for an occupied name | Yes |
| mknod | Regular files use the create policy without opening a handle. No FIFOs, sockets or devices. | EEXIST, EOPNOTSUPP for special nodes. Linux can deny devices with EPERM. | No for regular files, yes for special nodes |
| get, set, list and remove xattr | No handlers. Linux FUSE translates ENOSYS to EOPNOTSUPP. No stored ACLs or capabilities. | EOPNOTSUPP, subject to kernel namespace checks | Yes |
| fallocate mode 0, KEEP_SIZE, UNSHARE_RANGE | No reservation for future CoW writes. A write needs both new append space and metadata. | EOPNOTSUPP | Yes for persistent reservations |
| PUNCH_HOLE with KEEP_SIZE | Remove complete pages, preserve bytes outside the range and keep the length. A range past EOF has no effect. | EOPNOTSUPP without KEEP_SIZE. An edge rewrite or split can cost space and fail with ENOSPC. | No |
| ZERO_RANGE, with or without KEEP_SIZE | Allocate and write zeros in one edit. Without KEEP_SIZE the file can grow. | EOPNOTSUPP above 8 MiB or for KEEP_SIZE beyond EOF, ENOSPC on allocation | No within these limits. Hidden allocations need a format change. |
| COLLAPSE_RANGE, INSERT_RANGE, other fallocate modes | No movement of the following extent keys. | EOPNOTSUPP. Negative offsets and nonpositive lengths give EINVAL. | No for shifting ranges |
| SEEK_DATA, SEEK_HOLE | Consult extent lengths, dirty pages and the pending write window. Allocated zeros count as data. A data run can end at EOF. | ENXIO starting at or past EOF or with no following data. Invalid whence gives EINVAL. | No |
| copy_file_range | Copy at most 1 MiB per reply, clipped at source EOF. Retry a short copy. Holes can become allocated zeros. No shared extents. | Zero bytes at EOF, EINVAL for overlap or nonzero flags, EBADF for an append destination in Linux, ENOSPC on allocation | No |
| renameat2, flags 0 or NOREPLACE | Replace a file or empty directory, or require an unused destination. Open victims retain their inode on Format 3. | ENOENT, EEXIST with NOREPLACE, EISDIR, ENOTDIR, ENOTEMPTY, EINVAL for cycles, EBUSY for an open Format 2 victim | No |
| RENAME_EXCHANGE | Both names must exist. Exchange can cross parents and swap a file with a nonempty directory. Open handles follow their inodes. | ENOENT for a missing name, EINVAL for a cycle or incompatible flags | No |
| RENAME_WHITEOUT | No whiteout inode kind. | EOPNOTSUPP from the daemon. Linux can reject flags or privileges with EINVAL or EPERM. | Yes |
| O_TMPFILE | No low-level tmpfile callback in the supplied libfuse 3.14. Use a private named temporary file. | Expect EOPNOTSUPP on Linux with tmpfile support. Older kernels can return EISDIR. | No for an anonymous Format 3 file |
| mmap, MAP_SHARED | With `--kernel-cache`, Linux maps regular file pages, including read-only mappings. | Expect ENODEV on the default direct FUSE handles. Faults beyond EOF can raise SIGBUS. | No |
| mmap, MAP_PRIVATE | Linux handles private faults and private changes. Changes do not write the file. | Subject to kernel direct I/O support. A fault beyond EOF can raise SIGBUS. | No |
| O_DIRECT | With `--kernel-cache`, Linux coordinates direct requests with the inode's page cache. The default uses direct FUSE requests for every open. Daemon caches and staging can still apply. | Normal read and write errors. No implied sync. | No |
| fcntl record locks and flock | No remote lock handlers. The kernel arbitrates local advisory locks for this mount. | EAGAIN or EACCES for conflicting nonblocking record locks, EWOULDBLOCK for flock | No |
| statfs | 4096-byte units. Free space includes reclaimable dead data. Available space subtracts the current GC reserve. A logged mount also deducts [outstanding page charges](durability.md#bound-log-space) beyond visible data. Free inode count estimates short empty files from unused metadata slots after writeback credits. | A later allocation can still fail with ENOSPC. The total inode count varies as extents and long names consume slots. | No |
| utimensat, futimens | Format 3 stores signed nanoseconds, including pre-epoch times. NOW uses the daemon clock and omitted fields stay unchanged. Explicit changes drain earlier writes to the file. | EINVAL outside the signed range, EOPNOTSUPP for timestamp changes on Format 2 | No on Format 3 |
| Sticky directories | Format 3 keeps the sticky bit. Linux checks ownership and privileges under default_permissions. The mount is private to the mounting user. | EPERM or EACCES for denied removal or rename | No on Format 3 |
| set-ID on write and chown | Format 3 clears both bits on regular-file content edits and owner or group updates, even for privileged writers. Buffered data shows the cleared bits before publication. | Ordinary write errors, EPERM for denied chown | No on Format 3 |
| Component and size limits | Names use 1–255 bytes. File sizes extend to 2^63 − 1 bytes. Linux also enforces path and process limits. | ENAMETOOLONG for oversized components, EFBIG for overflowing writes and range ends, EINVAL for negative sizes | No to enforce |
| Sparse files | Seek past EOF then write, or extend with truncate. Holes read as zeros. Block counts use 512-byte units and exclude unmapped pages. | ENOSPC for data, metadata or an edit too large for the journal | No |
| readdir during mutation | Ordinal cookies include dot entries. Writable logged mounts with `--kernel-cache` start a new view at offset zero. Other handles keep their opening view. The bounded read-only mount uses descending inode order. | EINVAL for a negative offset | No |
| fsync, fdatasync, directory fsync | An ordinary writable session drains both write windows and flushes the array. With `--write-log`, commit the visible prefix on every leg. Read-only sync checks liveness. No per-descriptor error queue. Close is not a barrier. | ENOSPC on a failed drain, EIO on corruption, device or poisoned-array failure, EBUSY on a resource conflict | No |

## Kernel cache

`--kernel-cache` uses [Linux FUSE write-through I/O](https://docs.kernel.org/filesystems/fuse/fuse-io.html).
Positive and negative lookups and stable attributes have a one-second
timeout. The following rules rely on all namespace and content edits
going through this mount.

On a read-only mount the first OPEN can return ENOSYS when Linux offers
NO_OPEN_SUPPORT. [Linux](https://github.com/torvalds/linux/blob/v6.18/fs/fuse/file.c)
then keeps pages, uses handle zero and omits subsequent OPEN and RELEASE.
The immutable namespace holds the data for the mount lifetime. No unlink
or reclamation can run, so read-only mounts need no daemon lookup counts.
`--read-ahead` still needs distinct file handles.
NO_OPENDIR_SUPPORT works independently. The daemon keeps one read-only
directory view or bounded cursor and resumes by cookie after a switch.
Without either capability the corresponding handles work as before.

On writable Format 3, add `--no-open` to `--kernel-cache` to use the same
OPEN shortcut for readers and writers. This needs NO_OPEN_SUPPORT and
no `--read-ahead`. Otherwise writable mounts keep OPEN and RELEASE.
Format 2 needs open counts to refuse removal. Writable directories
keep OPENDIR and RELEASEDIR. Returning ENOSYS would give every stream
handle zero and both cache flags on [6.18](https://github.com/torvalds/linux/blob/v6.18/fs/fuse/file.c#L128-L170)
and [7.3](https://github.com/torvalds/linux/blob/v7.3/fs/fuse/file.c#L134-L185).

With a writable log, one handle per nonempty directory can use
FOPEN_CACHE_DIR. Other handles keep the pages with FOPEN_KEEP_CACHE
but use private views. The daemon tracks the owner and cache state
until directory removal or unmount. An empty directory can have a
long-lived sync handle without taking the cache. A cache hit can hide
the start of a pass, so even the owner saves a view at open. READDIR
and READDIRPLUS at zero replace it. Nonzero cookies, including seekdir
and fallback after page reclaim, resume the saved view.

[6.18](https://github.com/torvalds/linux/blob/v6.18/fs/fuse/readdir.c#L445-L600)
and [7.3](https://github.com/torvalds/linux/blob/v7.3/fs/fuse/readdir.c#L496-L653)
check version and mtime at zero only for a complete cache. An unfinished
prefix can survive close and accept a different suffix at the same ordinal.
Before the first edit with an active owner, the daemon invalidates the
clean directory pages, including those of a moved directory for `..`.
If the notification fails, the edit returns EIO.
[Iteration](https://github.com/torvalds/linux/blob/v7.3/fs/readdir.c#L87-L120)
holds the shared inode lock. [Create](https://github.com/torvalds/linux/blob/v6.18/fs/namei.c#L3891-L3895)
and [rename](https://github.com/torvalds/linux/blob/v7.3/fs/namei.c#L6142-L6168)
exclude it. A removed directory returns ENOENT. With no owner the next
cache opener omits KEEP_CACHE once, dropping the pages on
[6.18](https://github.com/torvalds/linux/blob/v6.18/fs/fuse/dir.c#L1688-L1716)
and [7.3](https://github.com/torvalds/linux/blob/v7.3/fs/fuse/dir.c#L1900-L1928).
A missing first page prevents reuse. An incomplete cache can keep
missing until Linux resets it or evicts the inode.

[Linux](https://github.com/torvalds/linux/blob/v6.18/fs/fuse/dir.c)
counts LOOKUP, CREATE and MKNOD entries. A live non-dot
[READDIRPLUS](https://github.com/torvalds/linux/blob/v6.18/fs/fuse/readdir.c)
entry adds another lookup even for a cached inode. Failed installs
return the unused reference. An open file pins the inode, a
[mapping](https://github.com/torvalds/linux/blob/v6.18/mm/vma.c) pins
the file, and [process exit](https://github.com/torvalds/linux/blob/v6.18/kernel/exit.c)
drops both kinds of reference even on SIGKILL.
[Eviction](https://github.com/torvalds/linux/blob/v6.18/fs/fuse/inode.c)
queues FORGET for the remaining count. The daemon installs counts in
[file_refs](../apps/shorafs/file_refs.hpp) before replying and rolls
back failed replies.

Ordinary handles pin open victims through both RELEASE and final FORGET.
With zero-message opens, unlink and replacement retain the victim until
the final lookup drops. Even a closed cached file can need a separate
orphan edit. A batch of FORGETs can reclaim up to 16 files per edit.
Unmount drops all references. The next writable mount retries cleanup.
CREATE still supplies a handle. [Linux 6.6](https://github.com/torvalds/linux/blob/v6.6/fs/fuse/file.c#L100-L150)
can suppress its RELEASE after the first OPEN returns ENOSYS.
[Linux 6.18](https://github.com/torvalds/linux/blob/v6.18/fs/fuse/file.c#L96-L159)
tracks RELEASE per file. Neither case needs a daemon open count.

WRITE carries synchronous flags. With handle zero, mapped writeback and
successful FALLOCATE requests sync conservatively. COPY_FILE_RANGE to
handle zero returns EOPNOTSUPP so [Linux](https://github.com/torvalds/linux/blob/v6.18/fs/fuse/file.c#L2881-L2892)
falls back to writes with flags. This costs a rejected request plus
WRITEs and any source cache misses. A source page hit can skip relatime.
Copies and allocations through the original CREATE handle still use
its sync flags.

For a warm name, attributes and pages, expect no requests with
zero-message opens and OPEN and RELEASE with ordinary handles.
A new name can need LOOKUP before CREATE, WRITE and possibly RELEASE.
A missing FLUSH handler already returns ENOSYS. Linux remembers this after one
probe per connection. FOPEN_NOFLUSH would also skip kernel writeback
error checks. [GETXATTR](https://codebrowser.dev/linux/linux/fs/fuse/xattr.c.html)
also stops after ENOSYS, including probes for `security.capability`.
`default_permissions` keeps ACCESS checks in Linux.

| Change | Coherence rule |
|---|---|
| Create, mknod, mkdir, unlink, rmdir, rename, replacement and exchange | [Linux](https://github.com/torvalds/linux/blob/v6.18/fs/fuse/dir.c) updates dentries and expires parent attributes and affected ctimes. Unlink and replacement drop the victim's link count. Format 3 open victims retain their pages and report zero links. |
| Directory snapshots | Adaptive READDIRPLUS returns live attributes only for matching inode, parent and name. Dot entries and stale snapshot names keep their cookies and carry node ID zero. Only returned live children gain lookup references. A directory cache hit refreshes neither names nor attributes in the lookup cache. Bounded read-only mounts use plain READDIR to avoid a cold stat per name. |
| Reuse | Metadata slots are reusable. Inode numbers increase with overflow checking, so generation 1 is sufficient within a connection. A remount starts with empty kernel caches. |
| Reads and listings | Format 3 retains relatime on daemon reads, including read-ahead, and listings. Linux expires atime on these requests. A page hit alone cannot advance it. Read-only mounts never update it. |
| chmod, chown, utimens, truncate and O_TRUNC | SETATTR replies carry the resulting mode, size and timestamps. Atomic truncate in OPEN is disabled. Linux truncates the page cache. Regular files with set-ID bits get zero attribute lifetime on writable mounts because content edits can clear both bits. |
| Write, append, punch, zero and range copy | [Linux](https://github.com/torvalds/linux/blob/v6.18/fs/fuse/file.c) updates or removes the affected pages and expires size, blocks, mtime and ctime. The daemon uses the kernel's write offset, including for append. Keeping pages across opens also leaves `O_DIRECT` on the kernel's coordinated direct I/O path. |
| Staging and append publication | While either window contains data for an inode, all its attribute replies have zero lifetime. A background drain, another file's write, an ioctl, administration or sync can change blocks and timestamps without changing visible bytes. GC and replacement of array members preserve logical content and attributes. |
| Control ioctls | Pin and prefetch can drain data. Unpin, drop and statistics act on daemon caches and counters. Drop leaves kernel pages intact. Manual GC follows the same relocation rules as the worker. |
| Copy source atime and mapped page writes | A separate thread expires only the affected inode's attributes before returning the byte count. It holds no request lock. The request loop never waits for it. A missing inode needs no invalidation. Other notification errors are logged and the timeout bounds stale attributes. |

The cached open interface also permits writable shared mappings. A store
can remain in Linux until page writeback. File timestamps and set-ID
clearing follow delivery to the daemon. Use `msync(MS_SYNC)` and check
`fsync` on the mapped file before an unrelated file or directory sync.
Avoid overlapping mapped writes with range operations. Linux can discard
concurrent edits at a partial copy boundary.

FUSE writeback caching stays disabled. It can acknowledge ordinary writes
before the daemon sees them, give Linux ownership of size and timestamps,
move append placement to the kernel and defer errors to flush or sync.
A directory sync cannot drain dirty kernel pages on every file. The
existing daemon barrier alone would give no such guarantee.

## Publication and recovery

[Range replacement](../src/fs/extents.cpp) uses the same data and index
ordering as write and truncate. A punch can shorten a left extent without
exposing its padding. A retained suffix starts on a page boundary, so the
edit may write one page with the affected bytes cleared. Both edges, the
gap, block accounting and [content attributes](shorafs-attributes.md)
belong to one mapping change. A zero range also uses one mapping change.
A range copy reads the source and takes the ordinary write path, including
its volatile windows. A sequence of short copies can survive as a prefix.
The source access time is separate.

[Exchange](../src/fs/shora_fs.cpp) checks both parent chains and preserves
open directory views. It reuses the two sets of name slots and publishes
both inodes and both parent timestamps together. Pending data stays with
its inode. A range request on a synchronous handle waits for the same
barrier as a synchronous write. For durable replacement, sync the new file,
rename it and sync the affected directories. Check each result. See the
[durability contract](durability.md).

Inserting or collapsing a range could require changing every following
extent and its logical checksum boundaries. Such a change can exceed one
index transaction.
An anonymous Format 3 file could use the existing orphan records if the
frontend gained a tmpfile request and a way to publish the first name.

## Possible later format

* Give symlinks a separate inode kind and a bounded byte length. Store short
  targets inline and longer targets in checksummed continuation slots with
  an inode owner and a next link. Preserve relative paths verbatim. Publish
  the complete target and parent entry together. Let Linux resolve links.
* Give each inode, including the root, an optional pointer to a sorted
  collection of namespace, name and value records. Bound name, value and
  total bytes per inode. Check ownership, duplicates, lengths and cycles.
  Enforce namespace permissions and CREATE and REPLACE conditions before
  publishing a replacement collection with ctime. Capability removal would
  need to commit with the corresponding data or ownership change.
* Hard links need independent directory entries referencing a stable inode
  and a checked link count. Special nodes need a type and, for devices, a
  device number. A whiteout would use a character device with number 0,0.
* Preallocation would need a ledger of unwritten ranges, including ranges
  beyond EOF, with space for both the append and the mapping edit. Account
  for these reservations during placement and GC. Consume or release them
  in the same transaction as the write, truncate or removal.

An offline upgrade could build new records beside the old graph, validate
them and switch roots once. Include all reachable slots in mount, checker,
bounded traversal and reclamation accounting.

## Checks

The [cache regression](../tests/integration/shorafs-kernel-cache.py) runs
with one and four workers on disposable file-backed RAID10 members.
The optional dispatch target uses libfuse custom I/O over pipes
and needs no mount. `--unlink-cost` times the same packets through final
reclaim with FORGET before or after UNLINK, excluding creation and sync.
The mounted test needs the environment below.
It counts incoming opcodes with `--fuse-debug` on Linux with both
zero-message capabilities, checks mapped and direct I/O across edits by
another process, checks orphan lifetimes across close, munmap and client
SIGKILL, kills the daemon after sync and checks both remounts.
Run the [16 KiB comparison](../benchmarks/shorafs-small-files.py) separately
without debugging. It uses private temporary directories and no fsync.
For read-only comparisons, use `--existing --files N` with two directories
each containing only N regular 16 KiB files. This skips creation and unlink.

```sh
bin=local/bld/linux/x86_64/release
xmake -P . -j 6 shorafs_dispatch
python3 tests/integration/shorafs-kernel-cache.py --bin-dir "$bin" --dispatch
python3 tests/integration/shorafs-kernel-cache.py --bin-dir "$bin" --unlink-cost
python3 tests/integration/shorafs-kernel-cache.py --bin-dir "$bin"
python3 benchmarks/shorafs-small-files.py "$mnt" "$reference"
```

Run the [native tests](../tests/fs/posix_test.cpp) and
[Linux checks](../tests/integration/shorafs-posix.py) from the repository
root. The baseline creates and removes its own subdirectory. The mounted
run maps the invoking user to root in a new user and private mount namespace.
It needs unprivileged user namespaces, mount permission there, libfuse and
a usable /dev/fuse. It uses fresh file members, kills the daemon after
sync, checks the filesystem and reads it back with the bounded mount.

```sh
bin=bld/linux/x86_64/release
"$bin/shora_tests" "shoraFS POSIX"
python3 tests/integration/shorafs-posix.py --baseline .
python3 tests/integration/shorafs-posix.py --bin-dir "$bin"
```

The native POSIX case ran on simulated mirrors with Formats 2 and 3.
It checks dirty and published mappings, recovery with a member missing
and torn operations during a Format 3 punch, exchange and copy. The
local baseline ran on ext4. A separate libfuse 3.14 session dispatched
requests in memory. Before these changes the daemon returned ENOSYS
for sparse seeks, range allocation, range copy, mknod and symlink,
EOPNOTSUPP for exchange and ENOENT on an overlong lookup. It reported
zero inode counts.

There was no /dev/fuse. The mounted checks and xfstests were not run.
Kernel permission checks, locking, mmap, O_TMPFILE, kernel fallbacks
and the errors applications see through FUSE are code review expectations.
A single mapped user cannot test sticky denial between owners. Simulated
cuts and daemon termination cannot establish physical power-loss behaviour.
