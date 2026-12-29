# shoraFS Format 3 inode attributes

A new filesystem uses persistent attributes with `shorafs mkfs ID --format 3 MEMBERS...`.
Format 1 and 2 mounts retain their existing synthetic ownership and permissions.
Format 2 recorded no owner. The CLI upgrade assigns all existing inodes the
effective UID and GID of the process performing the upgrade. The C++ migration
API defaults both IDs to 0 when no owner is supplied. Both paths use mode
0700 for directories, 0600 for regular files and zero timestamps. If an
interrupted migration is retried, the owner from the successful activation
applies. Moving an array between hosts preserves numeric IDs. Account names
are resolved by each host.

## On disk

The root context and each non-root inode carry the same 36-byte payload.
Integers use the filesystem's little-endian codec.

| Byte offset in payload | Type | Field |
|---|---|---|
| 0 | u32 | UID |
| 4 | u32 | GID |
| 8 | u32 | Mode, low 12 bits |
| 12 | i64 | Access time in Unix nanoseconds |
| 20 | i64 | Modification time in Unix nanoseconds |
| 28 | i64 | Status change time in Unix nanoseconds |

The inode kind determines the file type. Reject the reserved ID 0xffffffff,
mode bits outside 07777, invalid links and nonzero padding. For a non-root
inode the first name link selects an attribute record. The record contains
tag 7, inode number (u64), next name continuation or 0xffffffff (u32), the
payload, zero padding through byte 59 and the slot checksum. The root
payload is part of the framed index context.

The index transaction publishes a file's data mapping and content timestamps
together. A namespace transaction publishes the affected directory timestamps
with the link edits. A rename changes the inode's ctime and retains its
ownership, permissions, atime and mtime. An exchange updates both inode
ctimes and the affected directories in one transaction. Hole punching,
zeroing and range copies use the regular content edit policy on the
destination. GC relocation preserves all six fields.
The [durability rules](durability.md) apply to metadata. Use file
and directory fsync for durable changes.

## FUSE policy

* A fresh root belongs to the effective user and group that ran mkfs, mode
  0700. The FUSE mount keeps `default_permissions` enabled and remains private
  to the mounting user. Linux checks access, directory traversal, ownership
  and group privileges. There is no ACL or account database in shoraFS.
* Creation uses the caller's UID, GID and masked mode. Under a setgid
  directory children inherit its GID, and subdirectories inherit setgid.
  Regular-file writes, size changes and ownership changes clear set-ID bits.
  Stat, lookup and fresh directory listings show the cleared bits as soon
  as buffered data is visible. The mode and the data change together on
  disk when the write drains. A rename or atime update before that drain
  preserves the mode of the previously published contents.
  chmod, chown and utimens use the same setattr callback. A timestamp outside
  the signed nanosecond range fails with EINVAL. ctime is generated internally.
* Creation sets all three times. Data edits advance mtime and ctime at
  publication. Buffered writes can show their old timestamps until drain.
  An explicit attribute change drains earlier writes to the file first, so
  a delayed write cannot undo utimens or chmod. A combined FUSE setattr
  request commits size, extent tree and explicit attribute changes in one
  transaction.
* FUSE reads and directory listings apply relatime when atime is at or
  before mtime or ctime, or at least 24 hours old. A read-only check,
  prefetch, GC verification and the low-level C++ `read` do not advance
  atime. The C++ API is a trusted storage interface. Callers providing their
  own frontend must enforce access checks and call `touch_access` for user
  reads.

## Validation

The `shoraFS attributes` native test covers inode and parent times, signed
limits, mode and ID validation, staging and append ordering, live GC,
degraded recovery, malformed records with valid checksums, and injected
write failures around setattr, rename and sync. Run the mounted checks with
`python3 tests/integration/shorafs-attributes.py --bin-dir DIR` where DIR
contains `shora` and `shorafs`. They use disposable file members. A root
run exercises arbitrary chown and setgid inheritance. An unprivileged run
also checks write and chown denial. Both verify execute permission changes
and daemon termination followed by remount with reordered members.
