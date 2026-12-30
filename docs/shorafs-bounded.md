# Low-memory offline access to Format 3

For a one-pass inventory or occasional file export, a caller can hold a
`shora_fs::bounded_reader`. It uses the existing exclusive volume lease and
performs a full live-data check before returning any records. No scratch
storage, persistent index, file count limit or format change is required.
The reader uses `shora_fs::mode::bounded_check`. A read-only mount with
`--bounded` uses `bounded_read_only` to run the same metadata checks and
verify file contents on demand.
Ordinary mounts, checks and repairs retain their existing namespace maps.

Use [`shora fs list` and `shora fs read`](shorafs-operations.md#low-memory-inventory-and-range-export)
to stream metadata and file ranges directly from an offline set.

## Reader contract

Keep the native array alive until destruction and serialize all operations.
Open the array read-only for offline use. The reader rejects Format 1 and
Format 2. It cannot publish or repair anything.

* `visit(fn)` delivers the non-root entries in descending inode order.
  An entry is borrowed for the duration of one callback. Copy it if needed.
  A callback can read from the same reader or abort by throwing. Keep the
  reader alive until the callback returns. Its destructor releases the lease.
* `stat(ino)` and `lookup(name, parent)` return owned optional values. The
  root is available via `stat(shora_fs::root)`. A name search can require
  a complete scan. A lookup under a missing parent or regular file fails.
* `read(ino, offset, length)` checks a regular file and returns owned bytes.
  Holes read as zeros. The call clips at EOF before enforcing
  `bounded_reader::max_read` (16 MiB). Stream larger files in chunks.
  Discard incomplete exports on error. Archive names as data, using a
  reversible encoding for arbitrary bytes.

## Paged directories

In either bounded mode, use `open_directory`, `read_directory` and
`close_directory` in place of the whole-directory `list` call. Each open
handle owns its position in the immutable inode chain and up to 64 child
slot numbers. The volume shares one decoded page. Names are returned in
descending inode order after `.` and `..`. An offset counts returned entries.
A short reply can resume in the same page. After another handle evicts it,
the saved slot numbers let the reader reconstruct only that page. Seeking
back across a page boundary can require a scan from the head of the chain.
An interrupted scan leaves the old cursor usable.

The fixed-size page and sparse anchors bound the namespace retained by
the mount. Open handles still have a per-handle cost. Avoid building a
full list in a client that needs streaming access. The API rejects file
cache configuration and mutations in this mode.

### Directory cursor measurements

Build `shora_fs_bounded` and run
`MALLOC_ARENA_MAX=1 xmake run shora_fs_bounded --directories`.
The [nine captures](../benchmarks/results/s4-bounded-directories.csv)
share a checkpointed four-member memory RAID10 image with 65,536
255-byte names and one payload file. Each case opens a new read-only
view in a child process. Every handle requests the first page, then
one handle reads the directory from offset zero with the others idle.
The walk checks every child's name, inode and type and checks for
unexpected writes. It excludes priming and FUSE overhead.

| Open handles | Positions (B) | After first page (B) | After close (B) |
|---:|---:|---:|---:|
| 1 | 2,816 | 23,056 | 2,464 |
| 8 | 2,816 | 23,056 | 2,464 |
| 512 | 181,616 | 201,856 | 2,464 |

These are glibc heap deltas relative to the mounted view. Existing
allocator space can hide small changes. The 65,539 entries include
`.` and `..`. Taking up to 66, 14 or 1 entries per call required 1,026,
5,122 and 65,540 calls, including the empty reply. All nine walks
recorded 14,548 index reads and 1,818,696 hits. The short replies
did not add index reads in this single-handle traversal. Alternating
handles on different pages can evict the shared decoded page.

## Verification and working space

1. The normal inode decoder walks the committed chain in strictly descending
   inode order. The existing slot claims, attribute and name links, extent
   structure, checksum proofs and live counts are all checked.
   Only `bounded_check` also reads every live extent during open.
   [Physical overlap validation](shorafs-tree.md#physical-overlap-on-large-volumes)
   reuses a bitmap of up to 8 MiB. Above 256 GiB, eight bytes per zone
   track address order. Each additional window with unresolved claims
   replays the inode chain independently.
2. At most 4,096 sorted inode-to-slot anchors remain after open. On overflow
   the reader keeps every second anchor and doubles the stride. The stride
   counts live records, so deleted numbers can leave arbitrary gaps.
   The vector reserves 64 KiB on this ABI for nonempty volumes.
3. Once slot ownership has been checked, the reader reuses the slot bitmap.
   The inode and mandatory attribute slots are distinct. Their bits mark
   visiting and connected directories. Each parent must be a directory.
   A second walk marks a chain connected only after reaching the root or an
   already verified suffix. This uses no stack proportional to path depth.
   The bitmap uses eight bytes per 64 slots up to the high-water mark,
   at most 48 MiB at the current metadata limit, and is released after open.
4. Each name pass keeps the smallest remaining 8,192 exact parent/name keys
   and a cursor. There can be one extra key during insertion. After the
   window fills, its largest key can only decrease. Therefore no instance
   of a final window key could have been discarded during that pass. An
   equal key is checked even at the upper boundary. A key larger than the
   final window is reconsidered in a later pass. The last pass must bring
   the count to the number of live records. No fingerprint decides equality.

For N non-root inodes the name pass count is ceil(N / 8192), each pass
visiting N records. Parent checks can each read up to a stride of inode
records per edge. At one million entries names alone need 123 passes.
An inode lookup reads up to a stride of records. Reporting allocated bytes
also traverses the selected extent tree. This makes the reader expensive
for random name lookups or millions of files. Fixed namespace working space
does not bound all process memory. Native caches, zone geometry, payload
verification, output buffers, the caller's retained results and allocator
overhead have separate costs. See [the namespace study](shorafs-namespace.md)
for the resident map path.

## Four-member simulated RAID10

Build and run `shora_fs_bounded` on Linux with glibc. One example uses
the following commands from an existing xmake release configuration.

```sh
xmake f -m release --benchmarks=y --tests=y
xmake -b shora_fs_bounded
MALLOC_ARENA_MAX=1 xmake run shora_fs_bounded
python3 benchmarks/test_shorafs_namespace.py
```

[Captured rows](../benchmarks/results/s4-bounded.csv) use GCC 13.3, C++20,
-O2, glibc 2.39, one CPU, synchronous simulated devices, 64 cached index
pages and no stripe cache. Each row has a 4 KiB payload file in addition
to the stated empty files. The nested workload adds 16,384 directories in
the largest case. Each pair opens the same image in separate child processes
and verifies the recovered manifest before printing. The reader compares
every entry via visit, samples stat, lookup and read, and verifies the
payload. The ordinary check additionally verifies per-file lookup, stat,
list and read. The timed open excludes those post-open checks.
The missing-name column times one negative lookup following open.

| Shape | Empty files | Check retained bytes | Reader retained bytes | Check open ms | Reader open ms | Reader negative lookup ms | Name passes |
|---|---:|---:|---:|---:|---:|---:|---:|
| Short | 1,024 | 351,008 | 106,272 | 1.1 | 1.5 | 0.5 | 1 |
| Long | 1,024 | 629,760 | 107,936 | 3.9 | 6.2 | 2.5 | 1 |
| Nested | 1,024 | 428,976 | 106,112 | 1.6 | 2.6 | 0.9 | 1 |
| Short | 8,192 | 2,532,992 | 106,880 | 8.9 | 19.1 | 5.3 | 2 |
| Long | 8,192 | 4,779,856 | 107,488 | 34.7 | 69.9 | 20.0 | 2 |
| Nested | 8,192 | 3,156,496 | 106,976 | 12.9 | 29.5 | 6.4 | 2 |
| Short | 65,536 | 19,994,640 | 106,240 | 88.4 | 477.0 | 45.2 | 9 |
| Long | 65,536 | 38,013,840 | 107,040 | 345.7 | 1,964.0 | 166.7 | 9 |
| Nested | 65,536 | 25,063,680 | 106,784 | 116.4 | 1,080.1 | 53.7 | 11 |

Retained bytes are the glibc mallinfo2 heap delta between pre-open and
post-open samples. Temporary name windows and bitmaps have been released
at the latter sample. The CSV separately reports process VmRSS and VmHWM,
which include simulated media, the manifest and the array. Reuse of
resident pages can hide heap changes in RSS. In the largest long-name
pair the reader and check had similar process peak RSS at mount.
These timings are illustrative single samples from memory-backed devices.
Real disks may make repeated scans far more expensive.

An independent [Clang 18 release run](../benchmarks/results/s4-bounded-clang.csv)
on one CPU also completed all 20 checks. With 65,536 long names the heap
delta went from 38,011,792 to 105,024 bytes. The two opens took 416 ms and
2.07 s and the two negative lookups took 4.75 µs and 177 ms. Compare modes
within one capture. The two builds differ and shared host activity varied.

## Towards general-purpose mounts

A disposable checked paged index can cut repeated scans without changing
the filesystem format. Build inode-to-slot and parent/name-to-inode indexes
under the validated root and bind them to a lease and transaction. Missing
or untrusted scratch pages must fall back to the committed chain even on
negative lookups. For writable mounts first provide predecessor, successor,
parent and verified GC scans. Prepare derived updates before publication,
switch only after success, discard stale roots on failure, and preserve the
independent final GC audit. Writable coordination and mutable FUSE directory
views still require separate work.
