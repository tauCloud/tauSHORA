# 0025 · shoraFS transaction and recovery prototype

Status: historical format 1. [Format 2](0026-shorafs-extents.md) supersedes it.
Current builds can check and mount this format read-only.
No stable format, production mount or physical durability claim. The
[attended power test](../hc620-power.md) remains a release gate. The
[S2 decision](../hc620-cmr.md) excludes a separate CMR small-write tier.

## One publication authority

A single writer leases an empty native volume. Its embedded deferred
radix index is named `fs/ID`. A serialized transaction changes the index
context (the directory and inode table) and the affected block references
together. Both are part of the native array's journal delta and, on
checkpoint, its protected CoW root. Never recover a directory independently
of its index. See [RFC 0023](0023-write-back-journal-and-async-io.md).

1. Format creates an empty index and then installs the initial context and
   flushes. Empty context alone is an incomplete format. Only an explicit
   format retry on a clean, matching empty index can finish it.
2. Writes copy partial blocks, zero any extension and append new 4 KiB
   blocks in the volume. A single indexed write installs the extent map
   and the new context at the same native linearization point as its data.
   For a transaction spanning multiple appends, flush the appended data
   before staging the index delta. An interrupted append may consume space
   without exposing a file. Recovery always uses the array write pointers.
3. Rename replaces the two names in one context update. Removing the last
   name clears its mappings in that same transaction. Slot reuse uses a new
   inode number. No transaction reuses a physical data block or resets a
   zone. S4 reclamation must first relocate all live references, durably
   publish the replacement root and drain old readers before resetting.
4. File fsync and directory fsync both flush the native array. A successful
   call covers every earlier operation on this mount. A plain successful
   write may be lost. Any uncertain publication error requires reassembly.
   No cache outside the HDD array contributes a durability acknowledgement.
5. Cold assembly first replays the array journal. Verify the bounded table,
   generation, allocation bounds, absence of duplicate physical references,
   entry count, payload checksums and zero padding. A read-only check does
   not repair, republish or adopt unreferenced bytes. Refuse inconsistencies.

## Experimental format 1

All integers are little endian. The framed index context contains a length
prefixed string `shoraFS`, u32 version 1, volume ID string, u64 transaction,
u64 next inode and u32 file count. Each entry has u32 slot, u64 inode,
u64 size and name string. Slot order is increasing. Inodes start at 2.
Up to 32 slots each hold up to 256 dense 4 KiB blocks. Names are single
components of 1–255 bytes. Root inode 1 is implicit. The 384-page index
uses key `slot * 256 + file_block`. A 32-byte payload contains the volume
LBA in native sectors (u64), logical zone generation (u64), inode (u64),
file block (u32) and CRC32C of the entire padded block (u32).
SMR data is immutable. A full filesystem needs a new volume until GC exists.

## Test vector

The initial root of volume `vol` at transaction 1, next inode 2, with no
files, is 58 bytes including the standard frame. Its CRC32C over the first
54 bytes is `88732723`. The complete hex encoding is

```text
53554154010000002a0000000700000073686f726146530100000003000000766f6c010000000000000002000000000000000000000023277388
```
