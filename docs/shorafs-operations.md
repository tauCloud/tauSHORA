# shoraFS operations

All commands here are experimental. Keep an independent backup. Supply the
members of one native array in any order, using either emulator files or
labelled Linux HM-SMR devices. Use paths to the original members. Cache files
are never members. Stop mounts and exports before using offline operations.
The member adapters take shared locks for inspection and exclusive locks
for changes.

## Physical media first

```sh
shora fs media a b c d
shora fs media --repair a b c d
```

This pass covers the whole native array, including other volumes on it.
It checks certificates, journal coverage, reachable map and index pages,
tail replicas, write pointers and sealed data and parity shards. It can
read every occupied band. Review the read-only results before using
`--repair`. All members are required for repair. An ambiguous history or a
stripe beyond the redundancy budget blocks writes. Repairs can copy entire
zones. A failure during publication may leave some repairs committed.
Reassemble and inspect the array again before continuing.

A successful repair reports the original error counts, repaired zones and
replicas, with `verified` and `clean` both true. A clean no-op reports
`verified: false`. Do not resume writable use with unresolved errors.
After the physical pass, check each filesystem separately. Recovery cannot
distinguish destruction of every trace of a commit from a commit that never
took place. See [RFC 0043](rfcs/0043-native-repair.md) and the
[media fault tests](../tests/array/native_audit_test.cpp).

## Write log

[Offline bind and detach](rfcs/0047-durable-write-back-log.md#hdd-fence-stage-2)
require Format 3 on a healthy native v9 array in the write-back build.
**Binding blocks ordinary assembly of the entire array** until detach.
This includes other volumes, read-only mounts, raw access, fsck,
growth, ordinary media repair and replacement.
Use `--write-log FILE` once per leg in binding order, also with
`--read-only` and `check`. The mount requires the complete log roster.

```sh
shora fs log-create log-a 33554432
shora fs log-create log-b 33554432
shora fs log-bind data log-a log-b a b c d
shorafs mount data mnt --write-log log-a --write-log log-b --drain-log a b c d
# After unmount
shorafs check data --write-log log-a --write-log log-b a b c d
shora fs log-detach data log-a log-b a b c d
shora fs fsck data a b c d
```

Use separate storage. The size is in bytes, excluding two 4096-byte
adapter labels, with a media minimum of 24576. Regular files default
to sparse and buffered. `shora fs log-create --preallocate log-a BYTES`
allocates, writes and flushes all blocks before bind. Use `--log-direct`
at mount or check for direct file I/O on Linux. This requires all file
legs to report compatible [direct I/O alignment](https://man7.org/linux/man-pages/man2/statx.2.html)
and no holes. Keep written extents stable. Filesystem metadata commits
are still possible. See [file timings](shorafs-foreground.md).

On Linux, `shora fs log-create --block DEVICE BYTES` **writes labels**
to a dedicated block device or partition. Use only blank, unmounted
storage reserved for the log. Give the actual device node, a multiple
of 4096 bytes and space for both labels in addition. Initialization
requires an exclusive open, aligned device and zeros throughout that
range. Supply the same path in place of the file for all later commands.
Block legs always use direct I/O and enforce physical alignment.
The adapter has only been tested on simulated geometry.

A writable mount also needs room for an unaligned 4 KiB request and
its reserved copy. The small ring test uses 131072 bytes. For one leg
pass `--single log-a` to bind, repair and detach, and `--write-log log-a` to
mount and check.
There is no log-device redundancy in that mode. The adapters check
identities and locks. The operator must ensure physical independence,
disjoint storage and exclusive access across hosts.

Bind and logged `check` report `log_block` in bytes. Bind selects 512
only if every leg reports 512-byte physical blocks. Unknown backing
storage gets 4096. To override detection put `--log-block 512` or
`--log-block 4096` immediately after the volume ID at bind. Forcing
512 on storage that rewrites 4 KiB can damage an earlier synced frame
on power loss. A leg's transfer alignment still applies.

Bind reports the [file arena estimate](shorafs-random-writes.md#file-arena-for-a-log)
for distinct 4 KiB overwrites at the current base. A hint means file
slots could start pacing before the log. Allow extra room for growth.
Drain and detach before changing the arena. Use a matching client for
`shorafs cache stats FILE` to inspect [worker and credit counters](shorafs-random-writes.md#measuring-a-mount).

Finish all jobs, sync, unmount and stop other users first. Both
transitions check the native media and the filesystem. After an
interruption keep the array offline and repeat the same command with
the same log files in the same order. Complete bind before detach.
Ordinary unmount leaves the committed suffix on the log. To empty it,
mount writable with `--drain-log` and unmount cleanly. Repeat after an
interruption. Both modes stay bound. Detach requires agreement across
legs and a complete HDD base. There is no force option.
Detach leaves the files intact. Use fresh files for a new binding.

Use `shora fs log-detach data --profile log-a log-b a b c d` to
print elapsed seconds to stderr after each stage. For one leg put
`--profile` before `--single`. Repeated replica and stripe checks
follow the fold and the first ordinary publication. A clean log
still requires the [whole audit](durability.md#bound-log-verification).

If detach reports damaged native media, stop all users and supply the
same log files in binding order and every array member.

```sh
shora fs log-repair data log-a log-b a b c d
shorafs check data --write-log log-a --write-log log-b a b c d
```

This [repairing scrub](durability.md#bound-log-verification) checks the
whole native array, the bound filesystem and the committed log. It can
run with a backlog. It leaves the log intact and the array bound.
If any damaged object lacks a verified source, repair stops before writes.
Check the exit status and `resolved`, `repaired_metadata`, `repaired_shards` and
`repaired_zones` in the JSON report. After interruption repeat the same
command. Drain any remaining backlog before detach. A damaged log or
incomplete log heads require separate recovery.

The [process regression](../tests/integration/shorafs-logged.py) needs
the test helper, CLI and frontend in the same binary directory.
It checks refusal while bound and compares an ordinary mount after
drain and detach. Use `--offline` to skip the ordinary mounts.

```sh
python3 tests/integration/shorafs-logged.py "$bin"
```

## Low-memory inventory and range export

For Format 3, `fs list` and `fs read` use the
[bounded reader](shorafs-bounded.md) on an offline, read-only assembly.
They validate the live filesystem before producing output. They use the
member paths directly, bypass mounted permission checks and require the
same member access as other offline administration. Leave the set offline
and unchanged between listing and export. An inode number identifies a
file within that filesystem. Never substitute another volume or history.

```sh
shora fs list data a b c d
shora fs read data 42 0 1048576 a b c d > export.part
```

The first command emits one JSON object per line, beginning with inode 1
(the root), followed by non-root inodes in descending order. Use `parent`
to rebuild the hierarchy. Names may contain non-UTF-8 bytes or newlines,
so `name_hex` encodes the exact bytes. For example, Python's
`bytes.fromhex(row["name_hex"])` recovers the name. Do not interpret names
as host paths. `size` and `allocated` are bytes. The numeric `mode` carries
permission bits, `directory` gives the type and timestamps are Unix
nanoseconds. Reading this inventory leaves access times unchanged.

The second command writes exactly the requested number of bytes starting
at the given offset of a regular file, here 1 MiB from inode 42. It fills
holes with zeroes and rejects ranges beyond EOF before streaming in chunks
of at most 1 MiB. A zero-length request at EOF is valid. Check the exit
status before using output. A late I/O failure can leave a partial stream.
Use a new output path on separate storage. Redirection truncates an existing
file before the program runs.

These operations require no disk-format change. The validator makes
additional passes and an indexed name lookup is unavailable. For frequent
queries and writes, ordinary mounts still keep the namespace in memory.

## Offline status and filesystem check

Before an offline filesystem change, the native opener checks checkpoint
history, expected journal copies and residual headers at the first unused
log positions. This applies to `shora fs grow` including its plan,
`shora fs fsck --repair`, and standalone `shorafs mkfs`, `grow` and
`upgrade`. The writable open repeats the checks under exclusive leases
before recovery can fold any transaction into a checkpoint. A damaged
replica or uncertain suffix stops the operation. Use `shora fs media`
to diagnose it. Ordinary status and read-only filesystem checks can
still examine a degraded set. A clean filesystem report alone does
not establish a clean media history.

```sh
shora fs status data a b c d
shorafs check data a b c d
shora fs fsck data a b c d
shora fs fsck data --repair a b c d
```

`status` opens the committed namespace and reports geometry, native and
filesystem versions, membership, active jobs and allocation in JSON. Capacity
excludes unwritable zone tails. Live bytes count allocated file data. Written
bytes also include discarded data awaiting collection. Reserve is the current
GC estimate. Use `native-inspect` to examine a volume if its filesystem
metadata prevents opening the namespace.

`shorafs check` verifies the filesystem and reads all mapped file data,
including retained history on Format 4. Use it for a full check after
moving or recovering a set. A read-only mount of Format 3 or 4 checks
metadata at startup and verifies file contents as they are read.

`fsck` scans all reachable records and file contents. Its JSON includes the
transaction, inode and extent counts, and the first findings. A nonzero exit
means the check could not certify the volume as clean. A failure opening
members or assembling the array can occur before any JSON is available.
An incomplete scan invalidates every planned change. A complete scan can
still have outstanding repairs. A clean logical result on surviving members
does not certify every physical copy.

With `--repair`, the command first checks read-only. A clean volume stays
read-only throughout. For an actionable plan it requires the full, idle
roster, obtains exclusive access, checks the array incarnation and checkpoint,
then repeats the scan. It applies just the unambiguous changes in one
transaction and verifies the result on a fresh read-only assembly. See
[RFC 0044](rfcs/0044-shorafs-fsck.md) for the allowed fields and limits.
After an interrupted operation, check again before retrying. Never discard
an unreadable member to make a check pass.

The [process regression](../tests/integration/shorafs-ops.py) verifies
reordered and degraded read-only assembly, lock exclusion, argument handling
and byte-identical no-op checks. The [fault tests](../tests/fs/fsck_test.cpp)
exercise damaged records, journal loss and interrupted publication.

With FUSE available, run the [history regression](../tests/integration/shorafs-history.py)
against disposable file members. It stops a writer after fsync, checks
valid replay, then damages one and both copies of the last RAID5 group.
It compares all four members after the refusals. After restoring one
known-good copy in the fixture, it verifies explicit media repair,
growth and a reverse-order, read-only remount.

```sh
python3 tests/integration/shorafs-history.py "$bin"
```

## Growing a volume

```sh
shora fs grow data --zones 128 --metadata-pages 8192 a b c d
shora fs grow data --zones 128 --metadata-pages 8192 --apply a b c d
```

Review the JSON plan before applying. Both values are **absolute**. Zero
or an omitted dimension keeps its current value. At least one dimension
must be specified. The first command only inspects the volume. The second
commits the plan and reopens the members to verify the new geometry.
A retry at the same size performs no write. Shorthand additions, shrink
and degraded growth are unsupported.

The allocator can claim unowned empty zones and extend the pool up to the
native geometry limit. Metadata needs an aligned, zero-filled continuation
of the last index on all members. Use another volume or a separate array
if a later index prevents extending this one. Existing files, other volumes
and the filesystem format are preserved. See the
[commit protocol](rfcs/0046-shorafs-growth.md) and
[interrupted growth cases](evidence/s5-shorafs-growth.log).

## Mounted jobs

Use an owned directory with mode 0700 outside the mount. The optional
administrator socket accepts local connections with the mount owner's
effective UID. Start the mount in the foreground.

```sh
umask 077
control=$(mktemp -d)
printf '%s\n' "$control/admin"
shorafs mount data /mnt/example --admin "$control/admin" --workers 4 a b c d
```

In a second terminal set `socket` to the absolute path printed above.

```sh
shora fs admin "$socket" status
shora fs admin "$socket" sync
shora fs admin "$socket" scrub
shora fs admin "$socket" scrub-report
shora fs admin "$socket" pause
shora fs admin "$socket" resume
shora fs admin "$socket" cancel
```

Status includes the job kind, pause and enrollment state, current logical
zone, copy progress, write admission, failure flag, dirty staging and
capacity. Inspect status before changing a job. Only a running or paused
scrub can be cancelled. Scrub validates the **whole array**. A normal
mount advances any existing unpaused job even without a socket. A read-only
mount can inspect progress. The client sends a command once. After a timeout,
inspect state before deciding whether a retry is appropriate.

`status` and the unmount report include `read_repair` with queue depth,
limit, rewrite KiB/s per member (default 16384) and one row per member.
`findings` counts observations including retries. `queued`, `repaired`,
`dropped` and `unrepairable` track work by zone. The counters start at
assembly. Read repair runs independently of the operator job.

Check a `failing` member and replace it if necessary. The
[read error limit](durability.md#media-damage) suspends band repair.
To clear slot zero, run `shora fs admin "$socket" clear-failing 0`.
Write-log mounts have no control socket. Drain and detach the log, then
clear the flag on an ordinary mount.
Unmounted, check `shora native-inspect a b c d` and use
`shora native-clear-failing 0 a b c d`. Run a repairing scrub after
clearing all affected slots to cover discarded work.

After `status` returns `idle`, save `scrub-report` before unmount. The
[report](durability.md#what-normal-reads-check-and-what-scrub-checks) includes
up to 64 intersections with live file extents on this volume. Each range names
the finding, inode and byte interval `[first, end)`. Decode `path_hex` as raw
path bytes when present. Parity covers a whole stripe. `ranges_omitted` counts
additional matches. `files_complete` is false when findings were omitted or
metadata prevented attribution. Resolving owners walks the current namespace
under the mount lock on request. Overwrites or GC can remove earlier owners.
Media findings alone leave the mount writable.

`scrub` only reports. Use `shora fs admin "$socket" scrub-repair 16384`
on a writable mount to repair sealed bands and [metadata copies](durability.md#repairing-metadata-copies).
The positive argument limits band rewrites in KiB/s per member. Status
shows `job` as `scrub` and `repair_kib_per_second` retains the limit across
pause and restart. Check `resolved`, `repaired_zones` and `repaired_metadata`
in `scrub-report`. A degraded assembly needs [offline repair](#physical-media-first).

The [mounted regression](../tests/integration/shorafs-scrub.py) runs with
`python3 tests/integration/shorafs-scrub.py "$bin"` on disposable file members.

Mounted growth uses the same arguments and absolute targets as offline
growth. The worker serializes the plan or publication with filesystem I/O.
Finish other jobs first. `statvfs` reports capacity in 4 KiB units and
subtracts the collector's current reserve from reclaimable free space.
Reclamation, pending writes and metadata space affect immediate admission.

```sh
shora fs admin "$socket" grow --zones 128 --metadata-pages 8192
shora fs admin "$socket" grow --zones 128 --metadata-pages 8192 --apply
```

For a planned member replacement, confirm the zero-based slot in the
persisted `roster` array returned by `status` and provide an **unused, labelled, empty** replacement
matching the geometry. This changes membership for all volumes. Keep the
retiring device attached through unmount.

```sh
shora fs admin "$socket" replace 0 /absolute/path/to/spare
shora fs admin "$socket" status
```

After enrollment, subsequent mounts must use the new roster. The job
drains writes and gates new mutations through enrollment. A writer waiting
more than five seconds for that transition can receive `EBUSY`. Normal
reads and writes interleave with bounded data-copy steps. Pause persists
across unmount. A scrub, replacement or growth command can take longer
than a copy step. If an I/O error poisons the mount, stop it and reassemble.
For an already missing member, first use offline `native-replace` with the
survivors and new member. Never attempt physical hot removal as part of
these checks. See [RFC 0045](rfcs/0045-shorafs-jobs.md) and the
[software tests](evidence/s5c-mounted-jobs.md).

The [mounted regression](shorafs-jobs.md) covers pause, restart, slot changes,
foreground writes and capacity reporting on RAID10, RAID5 and RAID6.
