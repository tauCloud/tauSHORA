# RFC 0046 — Grow a shoraFS volume, native pool and metadata arena together

## Scope and API

A request specifies **absolute** targets for the filesystem's data volume in
logical zones and its metadata arena in 4 KiB pages per member. Zero keeps
that dimension unchanged. A smaller positive target fails. Repeating a
completed request returns an unchanged plan without flushing or publishing.
This works with native v9 and shoraFS Format 3 and retains the older v8 and
Format 2 limits. Growth changes neither format nor the RAID layout.

```cpp
// Offline, open the array and shora_fs in check mode for a preview.
// To apply, open them writable in mount mode instead.
const auto preview = fs.plan_growth(2048, 4096);
const auto result = fs.grow(2048, 4096);
```

`shora_fs::growth_plan` reports current and target values for `pool_zones`,
`volume_zones`, `metadata_pages` and `capacity_bytes`. Capacity is the
volume's usable logical bytes before filesystem reservations. A plan
performs the checks without taking a reservation or draining pending
filesystem writes. Applying rechecks the current layout. Another volume
may have consumed free zones in the meantime. The apply result reports
the actual change. The existing `grow_metadata(pages)` uses this same
path and continues to require a positive argument.

While mounted, hold the foreground guard used by all filesystem operations
throughout growth. A caller using prepared reads must finish those reads
before admitting mutations, as for a write.

```cpp
auto guard = maintenance.acquire(); // fs_maintenance for this instance
const auto result = fs.grow(2048, 4096);
```

The filesystem keeps its lease. The native helper validates the lease
identity and owner under exclusive array admission. Ordinary unleased
volume growth and raw writes to leased extents remain blocked. Growth
temporarily pauses foreground operations and the GC worker. The pause
includes sync, checking the conventional extension and checkpoint I/O.

## Capacity and admission

- Require a healthy array with the member roster present, metadata ready
  and no pending replacement, maintenance or journal loss. Resolve
  required remaps before changing geometry. A healthy read-only assembly
  supports planning. Applying requires a writable filesystem and array.
- Append free logical zones in ascending order. Skip assigned zones and
  any raw zone with a mapped band, nonempty state or visible write pointer.
  Preserve the original ordinal of every volume extent. Grow the native
  pool only by the shortfall. Enforce the logical zone limit, physical
  spare reserve and the checkpoint budget including index roots and
  replacement space. The large v9 geometry leaves four physical bands.
- The metadata arena must be last to grow. Its contiguous extension must
  fit the conventional region and read as zero on every member. A later
  index blocks metadata growth only. The paged index checks the projected
  occupancy after overlay capture, space for new radix ancestors within
  the **old** arena and room for a CoW path in the new arena. Each page
  allows 24 filesystem slots with two native keys per slot. Slot capacity
  does not guarantee a particular file count.
- There is no member addition, shrink, index relocation, parity reshape
  or automatic metadata repair in this operation. At a full conventional
  boundary, data-only growth remains available if data space permits.

## Commit and recovery

1. Validate the request. Reserve the larger in-memory stream and live-byte
   vectors. Sync pending appends, staged writes and the old filesystem
   graph. A failed sync can leave ordinary writes durable at the old size.
2. Obtain exclusive native admission and recompute the plan. For an arena
   change, first publish dirty overlays at the old radix height. Prepare
   the larger pool and volume directory in memory.
3. With metadata growth, write and verify any new ancestor pages inside
   the old arena. The paged index root publisher certifies the new root,
   arena descriptor, pool geometry and volume directory together. A
   data-only change publishes the directory and pool directly. The
   proposed metadata extension remains zero until certification, so an
   abandoned attempt leaves it available for retry.
4. After certification extend the existing filesystem vectors with
   unknown streams and zero live counts, then install the larger slot
   limit. The caller keeps the same filesystem, inode objects, cache
   selection, GC accounting and lease. The original volume prefix still
   addresses every existing extent.

Before certification an exception restores the old dimensions in memory.
An ambiguous device failure can poison the native instance. Stop using
that instance and reassemble from the members. A poisoned array fences
foreground I/O, including read-ahead hits, pinned reads, staged overwrites
and buffered appends that could otherwise avoid a native request.
Recovery selects a complete old or expanded checkpoint. An acknowledged
resize requires the expanded one. Check read-only first, complete normal
member repair if required, then repeat the same absolute targets on a
healthy writable array. Never increment the requested size on retry.
Growth does not override the degraded-write prohibition.

## Validation

The `shoraFS growth` test uses software media and an actual maintenance
guard. It covers RAID0, RAID10, RAID5 and RAID6, legacy v8 with Format 2,
retained pins, staged and batched data, post-growth GC, adjacent owners,
unowned raw data, capacity failures, maintenance and degraded refusal.
A sparse RAID6 fixture grows from three to 51,628 logical zones with
HC620 geometry and verifies remount. This checks addressability. Physical
throughput and latency require a separate hardware run.

The small RAID6 recovery test injects failures at every scheduler event
in a combined grow plus a following checkpoint. It checks old or new
geometry, file bytes and inode attributes after cold assembly, then with
two members absent. It restores healthy membership as needed, retries,
checks idempotence, writes and reopens. The test rotates volatile-write
policies across cases. See [the software evidence](../evidence/s5-shorafs-growth.log).

The mounted RAID10 regression `failed_growth` pins a committed page,
then injects an I/O failure during native growth publication. After the
array requires reassembly, the write gate, pinned read, prefetch, staged
overwrite, buffered append and sync must return I/O errors. The dirty
count and file size remain unchanged. A read-only assembly with volatile
writes discarded must recover only the committed page.
