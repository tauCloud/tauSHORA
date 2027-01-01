# Directory handles and stable readdir cookies

Opening 16 handles on the same directory with 65,536 long names used
81.59 KiB of additional heap in this simulation. The old eager snapshots
needed 496 MiB. The [mount study](shorafs-namespace.md) measures the
separate cost of the full inode and directory indexes, which remain
resident. This change affects open directories and emptiness checks.

## What an ordinary handle sees

A handle keeps the entry order at open time. Offset zero begins with
`.` and `..`. Later offsets are the number of entries already consumed.
A short reply advances only for complete records that fit. Seeking to
a prior cookie reads the same inode, type and name, even if a different
inode now uses that name. Moving a directory preserves the old parent
in existing handles. New handles see the new parent.

By default the [FUSE frontend](../apps/shorafs/main.cpp) sends just
the name, inode, type and cookie. [Kernel caching](shorafs-posix.md#kernel-cache)
also allows READDIRPLUS with live attributes. On writable logged
mounts with that option, offset zero starts a new view. The C++ list
API continues to return a full owning copy.

The [cursor implementation](../src/fs/directory.cpp) runs under the
same owner lock as namespace operations. The first open walks the
ordered index once. Every 64 children it records the address of the
first file. Handles for the same unchanged directory and parent share
a view. Reading locates that anchor in the [current name index](shorafs-namespace.md#packed-name-pages)
and copies a page into caller-owned storage, reused within one FUSE
reply. No borrowed string or cursor escapes to a caller.

* The first keys of a view partition its original order. Inserting or
  removing a key can affect only the page starting at the greatest
  first key less than or equal to that key. An insertion before the
  first page leaves every original starting point and count intact.
* Before publication, save the affected page for every live version
  of that parent. Remove the borrowed file pointer only after the copy
  succeeds. The saved first name continues to delimit its interval.
  For a rename, protect both the source and destination before any
  pending append drains. A failed preparation can leave an equivalent
  saved page and prevent reuse of that view by new handles.
* Splits and merges move pointers within the name index. The inode map
  owns the files and keeps their addresses stable. The namespace hooks
  in [shora_fs.cpp](../src/fs/shora_fs.cpp) preserve affected pages
  before deleting a file or changing its key. A future inode index must
  preserve this invariant or save the borrowed pages first.
* Closing the last handle frees the view. Directory handles never
  persist on disk. Rmdir and rename check for one child directly.

**The snapshots have no fixed memory bound.** Each distinct open view
retains a page index proportional to its original child count. Edits
that touch every page can copy the entire original set of names. Old
versions pinned by concurrent readers add up. Edits must examine all
open handles for each affected parent. Open and readdir still hold the
filesystem guard.

## Simulated comparison

The [benchmark](../benchmarks/shorafs-directory.cpp) compares the old
vector per handle and the new cursor in the same executable. Each
policy assembles a fresh copy of a checkpointed four-member v9 RAID10
simulation. Format 3 uses 24,576 metadata pages and eight logical
4 MiB zones. The root contains the stated number of empty files and
one 4 KiB payload. Long names are 255 bytes. Handles overlap and calls
are serialized. Each full scan checks names, inode numbers, types and
order against a reference listing held before measurement.

The table shows additional heap after opening the indicated number
of handles in KiB. The [raw samples](../benchmarks/results/s4-directory-cursors.csv)
use glibc mallinfo2 allocated plus mapped bytes. They exclude the
existing mount, simulated media and reference listing by subtraction.

| Names | Empty files | Eager 1 | Eager 16 | Cursor 1 | Cursor 8 | Cursor 16 |
|---|---:|---:|---:|---:|---:|---:|
| Short | 1,024 | 224.02 | 3,585.19 | 1.31 | 1.62 | 2.25 |
| Long | 1,024 | 496.03 | 7,937.27 | 1.31 | 1.70 | 2.44 |
| Short | 8,192 | 1,792.02 | 28,673.19 | 10.06 | 10.22 | 10.84 |
| Long | 8,192 | 3,968.02 | 63,490.09 | 10.58 | 10.77 | 11.47 |
| Short | 65,536 | 14,340.00 | 229,441.19 | 80.06 | 80.22 | 80.84 |
| Long | 65,536 | 31,745.16 | 507,906.70 | 80.34 | 80.97 | 81.59 |

After one scan the benchmark unlinks and recreates 64 evenly spaced
entries, syncs and rescans every original handle. With 65,536 long
names, closing all cursors freed 1.33 MiB after those edits. The heap
remaining above baseline includes normal metadata and simulator work.
The CSV records cumulative open time and separate phase times in
microseconds. In that case opening and scanning all 16 handles took
462 ms eagerly and 183 ms with cursors. The subsequent scan alone
took 52 ms eagerly and 174 ms with cursors. Repeated enumeration
pays for walking the ordered index and copying page data.

These are single in-process observations on a shared Linux x86-64
host with glibc 2.39, GCC 13.3, -O2 and one malloc arena. They exclude
the kernel, FUSE transport and real device latency. Build with glibc
2.33 or newer. The integration script additionally needs FUSE.

```sh
xmake f -m release --tests=y --benchmarks=y --shorafs=y
xmake -b shora_tests
xmake -b shora_fs_directory
xmake -b shora
xmake -b shorafs
xmake run shora_tests 'shoraFS directory cursors'
MALLOC_ARENA_MAX=1 build/linux/x86_64/release/shora_fs_directory > directory.csv
python3 tests/integration/shorafs-attributes.py --bin-dir build/linux/x86_64/release
```

The [unit tests](../tests/fs/directory_test.cpp) cover Format 2 and 3,
partial reads, rewinds, page boundaries, simultaneous handles, moved
and replaced directories, inode reuse checks and cold recovery after
injected media errors, torn writes and interrupted writes.

The [mounted regression](../tests/integration/shorafs-attributes.py)
opened two handles on a directory of 260 names of 255 bytes each in
an offline Linux QEMU guest. It consumed one entry per handle, then
renamed over another entry, replaced a file with a directory and reused
a name. Both old handles returned the original sequence and inode
numbers. A fresh open saw the replacements. The attribute, cold remount
and v8/v9 history checks also passed in that guest.
