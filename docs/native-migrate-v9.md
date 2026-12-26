# Offline native v8 to v9 migration

`shora native-migrate-v9` copies one complete, healthy, file-backed native
array to a new array in a separate directory. The source remains available
for rollback. The command accepts regular emulator files only. It rejects
pool-bound groups, unknown application indexes, a missing or duplicate
member, active maintenance, a pending rebuild and an input version other
than v8. A supported source can contain raw native volumes, translated
block volumes and shoraFS volumes. A filesystem keeps its existing format.

## Procedure

1. Freeze all source writers. Sync and cleanly unmount each volume. Wait
   for all exporters to exit successfully and leave the source offline.
   Provide all members of that one array. Choose a trusted local Linux
   directory with enough free space for the copied data, metadata,
   write-pointer records and subsequent writes. The filesystem must support
   sparse files, directory sync and `renameat2(RENAME_NOREPLACE)`.
2. Supply a **new directory name** under that parent. The CLI creates the
   directory and all destination members. It never adopts a pre-existing
   directory, including an empty one. Example for four simulated members

   ```sh
   shora native-migrate-v9 /work/converted /old/d2 /old/d0 /old/d3 /old/d1
   ```

3. Check for a successful exit and a JSON report with `format_version`
   equal to 9. Inspect the result before directing any clients to it.
   Replace `files` with the shoraFS volume ID. The mount runs in the
   foreground and requires a pre-existing empty mount point.

   ```sh
   set -- /work/converted/member-*
   shora native-inspect "$@"
   shora native-scrub "$@"
   shorafs check files "$@"
   shorafs mount files /mnt/check --read-only "$@"
   ```

4. Verify the files and attributes, unmount and wait for clean daemon
   exit before mounting writable. Preserve the old array as a frozen
   snapshot. Writes made to the new array after cutover are absent from
   the snapshot. Never mix the two sets, even when the pool names agree.

## What is transferred

Both source inspection and destination verification check checkpoint
history, journal coverage and the expected replica counts before
replay. An intact final group can be replayed after an unclean exit.
A damaged last group can leave no later transaction to expose a gap.
Migration checks for a residual header at the first unused position
of each expected journal member. It stops on an ambiguous suffix or
a damaged copy, even if a surviving copy could satisfy normal reads.
This check reuses the journal scan and needs no extra data scrub.

The source is opened using shared read-only file locks. The tool scrubs
the recovered native array and validates recognized filesystem and block
indexes through their respective readers. It creates new member IDs and
a new array incarnation, retaining the pool name, RAID layout, rotation,
stripe unit, logical zone geometry, volume IDs and exact ownership lists.
It reserves space for the v9 map and the larger checksum domain. The
emulator file length may increase. The native writer validates space
requirements before the copy can be published.

Logical generations are seeded on empty destination zones so shoraFS
extent references remain valid. The tool copies valid data through native
reads and sequential writes, including unowned zones, sealed stripes and
partial tails. Early FINISH copies just the valid prefix and restores the
finished state. Volatile opens appear closed or empty after recovery.
Physical bands, checksum pages, log positions and checkpoint roots are
allocated afresh. Application index leaves are enumerated through the
recovered radix tree, including journal overlays. Only live key/value
pairs and context are inserted in the new indexes.

After flush and close, the tool opens the new set read-only without
external caches or stripe read caching. It scrubs the array and rechecks
application indexes. It compares every valid byte, zone generation, state,
write pointer, volume mapping and application index entry against the
locked source. The report counts valid logical bytes and application
entries. Empty space and generated RAID checksums are excluded.

## Failure and retry

If the history check fails, keep the set offline and run the read-only
[media check](shorafs-operations.md) on the original members. Migrate
only after resolving the damage and verifying a clean report. A lost
final group may be impossible to reconstruct. Completely erased
records with no surviving evidence can be indistinguishable from unused
space. Keep an independent record of acknowledged data when testing
media loss.

A private directory called `.shora-v9-<uuid>` holds the in-progress
members. The tool syncs that directory after verification, publishes it
with a single no-replace rename and syncs its parent. No step writes
the source. An ordinary pre-publication error attempts to discard only
this run's temporary files. A process cut may leave a private directory.
Keep it offline and never include those files in an assembly. If the
requested destination name is absent, fix the cause and repeat the same
command. The retry starts from the original source in a fresh directory.

If the requested destination exists after interruption or parent sync
failure, leave it untouched and validate it separately. A retry will
refuse to overwrite it. The command never switches active clients.

## Regression coverage

Run the [CLI regression](../tests/integration/native-migrate-v9.py)
against a build with both binaries. The second invocation requires FUSE.

```sh
python3 tests/integration/native-migrate-v9.py "$bin" --capacity
python3 tests/integration/native-migrate-v9.py "$bin" --mounted
```

The [native unit test](../tests/array/v9_migration_test.cpp) covers early
FINISH with short and empty prefixes, capacity below zone length,
nonzero generations, volatile opens, interleaved volume ownership and
unowned data. The CLI regression covers all four layouts including
rotating RAID5. It compares complete source files before and after a
destination update. It tests a missing member, duplicate ID, existing
destination and v9 input, plus an interrupted private file creation
and damaged sealed shard on RAID10 followed by a successful retry.
The mounted pass also checks a sparse file past 4 GiB, a nested
directory, inode attributes, a subsequent write and a read-only remount.
The [journal regression](../tests/array/v9_migration_test.cpp) leaves
a 1,536-byte RAID5 FUA append outside the checkpoint. It verifies a
healthy replay, damages one and then both final-group headers, checks
that rejection preserves the evidence and creates no destination files,
and retries after restoring one good copy and explicitly repairing the set.

The capacity case migrates an eight-zone RAID10 volume on four sparse
1,032-zone members. It grows to 1,028 logical zones, retains four spare
bands, rejects one more zone and checks distinct payloads in zones 0
and 1,027 after reassembly. These tests use disposable regular files.
Physical migration and power loss require separate validation.

The [integration logs](evidence/native-migrate-v9.log) record the host
capacity pass and the Linux 7.0.0-44 QEMU FUSE pass with the same binaries.
All four mounted migrations verified 556,544 logical bytes each, plus
12 application entries on format 2 and 18 on format 3. RAID0 and RAID5
used format 2. RAID10 and RAID6 used format 3. The guest script predates
the optional capacity case and its extra host log line. The mounted
checks are identical.
