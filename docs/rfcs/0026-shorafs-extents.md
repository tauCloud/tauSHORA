# 0026 · shoraFS directories and extents

Experimental format 2 supersedes [format 1](0025-shorafs-prototype.md) on
new volumes. The native array format is unchanged. A format 1 volume
remains readable through check and a read-only mount. Copy files to a
fresh format 2 volume to migrate. No automatic or in-place conversion.

## Space and addressing

The exclusive volume lease, native journal and protected deferred radix
index in [RFC 0023](0023-write-back-journal-and-async-io.md) remain the
publication mechanism. The index name is `fs/ID`. At mkfs a volume with
P metadata pages gets 24P records. One 64-byte record occupies keys 2s
and 2s+1 for slot s. The key limit is 48P. Leaves contain 64 keys. The
remaining pages leave room for radix branches and copy-on-write updates.
The CLI accepts `--metadata-pages P` at format time. Valid P ranges from
32 to 16,777,216 subject to conventional space on every member. The
default takes one page per full 8 MiB of initial volume capacity with a
384-page minimum and the same upper bound. [RFC 0041](0041-shorafs-format3.md) adds
explicit growth for the last arena and migration to format 3.

Records are charged for actual names and mappings. A short empty file or
directory takes one slot. A sequential file takes one additional slot per
extent. Long names and fragmented writes consume more slots. The root is
implicit. There is no per-file reservation. Metadata or append space can
run out independently. The data path accepts signed 64-bit file lengths
and offsets up to INT64_MAX. No on-disk record is allocated for a hole.

## Encoding

All integers are little endian. The standard framed context consists of
the string shoraFS, u32 format 2, the volume ID string, u64 transaction,
u64 next inode, u32 inode head, u32 high water mark and u32 live slot count.
Strings use a u32 byte count. The empty root for volume vol at transaction
one has 66 bytes, including its frame and CRC32C.

```text
5355415401000000320000000700000073686f726146530200000003000000766f6c01000000000000000200000000000000ffffffff0000000000000000f99d7ce2
```

The null slot is UINT32_MAX. Each record has a 60-byte zero-padded payload
and a u32 CRC32C over the payload followed by the u32 slot number. Each
payload begins with u8 type and u64 owning inode.

| Type | Remaining fields in order |
|---|---|
| 1 regular, 2 directory | u64 file size, u64 parent, u32 next inode slot, u32 first extent slot, u32 first name continuation, u8 name length, up to 22 bytes of name |
| 3 name continuation | u32 next continuation, up to 47 additional name bytes |
| 4 extent | u64 logical byte offset, u64 visible length, u64 volume LBA in sectors, u64 logical zone generation, u32 data CRC32C, u32 next extent slot |

Root inode 1 is its own parent. Inodes start at 2 and increase monotonically.
The inode chain is in descending inode order. Names consist of 1–255 bytes
with no slash or NUL. Dot and dot-dot are synthesized at readdir. Directory
size is zero. Each non-root inode has exactly one name and parent. Directory
renames update the moved inode's parent, preserving all descendant identities.
Replacing a directory requires an empty target. Moves into a descendant
are rejected. Detaching a victim rewrites its incoming link or the root
head in the same edit as the new name.

## Data edits

An inode's extent chain is in increasing logical order. Both logical and
physical starts are 4 KiB aligned. Each record covers 1 byte to 1 MiB and
stays within one logical zone. The physical length rounds up to 4 KiB.
The data checksum covers all physical bytes. Only visible bytes can be
returned. Shrinking a file can leave an inaccessible suffix on the final
page. Sparse extension never exposes that suffix. Holes read as zeros.

A write preserves the two partial page edges, then appends aligned payloads
in at most 1 MiB pieces. It splices new records between retained prefixes
and suffixes. Adjacent logical and physical appends in one zone can share a
record up to the run limit. An aligned append extends the prior CRC without
rereading the prefix. The allocator skips full zones and consults the current
array write pointer before each transaction. Preflight alone cannot advance it.

For one append, the array installs the data and index update together.
For several, flush all appended data before staging one atomic index update.
A crash can consume append space without publishing a file. The publication
contains all changed records and the new context. A file or directory fsync
flushes the entire array. Acknowledged edits must survive replay. Plain writes
may be lost. Atomicity applies per filesystem request. Linux can split one
application write into several FUSE requests. Individual edits remain subject
to the native index batch and dirty-page budgets.

## Reuse and recovery

An edit reserves free slots locally until publication. It can reuse retired
slots within the same edit. The array journal and CoW pages keep previous
versions reachable for recovery. Removing a file or a long suffix detaches
the chain without a journal deletion for every extent. The mount reconstructs
free slots as the complement of the reachable graph below the high water
mark. Stale records there have no authority. Metadata slot reuse alone does not reclaim payloads.
The initial S3 implementation left the data zones intact. [RFC 0027](0027-shorafs-gc.md)
adds relocation and reset without changing the format.

After array replay, traverse the inode, name and extent chains iteratively.
Validate record checksums, types, padding, ownership, slot uniqueness, count,
inode order, parent connectivity, name uniqueness and file bounds. Reject
overlapping logical or physical ranges, wrong generations, unwritten LBAs
and data checksum errors. Mount and check both verify live payloads. Mount
memory scales with the namespace and extent count, plus the free slot list.
Open directory handles keep a listing snapshot. Large deployments need
bounded metadata caching and incremental checking before qualification.
