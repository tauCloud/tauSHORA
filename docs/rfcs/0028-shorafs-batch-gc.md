# 0028 · shoraFS batch collection and idle maintenance

This replaces the placement and reclamation policy in [RFC 0027](0027-shorafs-gc.md).
Format 2 and the file cache identities remain unchanged. Only a writable
filesystem holding the native volume lease can reclaim space.

## Space and temperature

Track padded live sectors per logical zone and allocated bytes per filesystem.
Reconstruct both from reachable extents at mount. Charge and uncharge runs
only after successful publication, including splits, truncation, unlink,
replacement and each relocation pack. Independently traverse the complete
extent graph before a batch of resets and reject any accounting mismatch.

Use an 8,192-entry direct-mapped history of (inode, 64 KiB logical region,
write sequence, repeated). A write overlapping mapped data goes to the hot
stream if any tracked region was written in the previous 128 successful
writes. A repeat extends that region's window to 512 writes. Old overwrites,
appends and writes to holes go to the cold stream. A large write samples at
most the final 8,192 regions. Cache collisions and remounts forget heat.
These hints have no bearing on read validity. Under pressure or tight
device limits both streams can use the same tail.

The reserve target in zones depends on the logical zone count N and the
number F of whole zones that would fit in unallocated bytes. For an incoming
append, deduct its padded size before computing F.

- Fewer than four zones have no protected reserve.
- Otherwise target `max(1, min(4, floor(N / 10), floor(F / 2)))`.
  Try one collection pass under pressure before relaxing the extra
  reservation to one zone. Report the current target in bytes capped by
  remaining physical append space. The target can grow again after deletion.
- With at least 20 zones and no ordinary placement, a single append of
  at most 1 MiB may use part of the largest remaining tail. Keep at least
  half a zone contiguous and prove that a **different full zone** already
  has few enough live sectors to fit there after the append. The check
  cannot count any reference the incoming write would invalidate. A full
  source cannot acquire new appends, and each subsequent loan repeats the
  proof under serialization. The next successful evacuation restores an
  empty zone. The live-data budget still leaves a full zone for CoW.
- A write can still return ENOSPC for metadata pressure, lack of contiguous
  evacuation space or an append exceeding the live-data budget.

## One publication for a group of releases

The [collector](../../src/fs/gc.cpp) selects up to four zones per pass.
Wholly dead zones rank first. Other candidates rank by reclaimable sectors.
A sorted directory of tails reserves the tightest fit for each source.
Destinations cannot become victims and vice versa. Sources may share a
destination. Skip additional live victims with less than half the first
victim's benefit. A single high-density victim may need the whole reserve.

Group extents by destination and recent activity of their first region,
then by source LBA. Verify the generation, range and checksum of each
source. Pack complete extents into up to 1 MiB, preserving visible length,
slots, links and content versions. Install each successful pack in memory
immediately. A cut may leave a mixture of individually published packs.

Once all selected sources have zero references, the [native batch operation](../../src/array/stripe_io.cpp)
drains outstanding work and takes the exclusive administration section.
Validate the volume lease, bounds, uniqueness, generation headroom and
absence of a busy remap for every target before editing any zone.

1. Advance logical generations and release live band ownership. The
   previous durable owners still protect the physical data.
2. Capture pending index updates and all logical releases together.
   Mapping changes already captured by an earlier commit remain valid.
   The native data barrier precedes journal publication or checkpoint
   fallback. This also covers pending unlinks and wholly dead zones.
3. Only after durable publication can the allocator claim released bands
   for physical reset. A commit failure poisons the array. After a cut,
   normal recovery reconstructs ownership and reclaims unowned bands.
   See [RFC 0023](0023-write-back-journal-and-async-io.md) for B1, J1 and J3.

This amortizes journal, drain and reclaim scanning costs. Physical resets
of different bands still proceed individually. The exclusive section can
delay other volumes on the array.

## Scheduling

The optional [maintenance owner](../../include/tau/shora/fs/maintenance.hpp)
serializes foreground access and one background thread. FUSE and the
steady benchmark use it. Every foreground operation must hold the guard
returned by `acquire()`. Stop and join the worker before releasing the
filesystem. A read-only mount never starts the thread.

After a 25 ms interval without a foreground acquisition, check a changed
filesystem for garbage and append headroom at or below the reserve plus
one quarter zone. Attempt one batch, then yield for another interval.
Stop probing unchanged state if there is no work. A resource conflict
or ENOSPC waits for a new edit. Other worker exceptions surface on the
next foreground acquisition. Requests arriving during a pass can still
wait for the whole pass. Under continuous pressure the foreground allocator
performs necessary evacuation. Manual `collect()` limits work to one source,
`collect_batch(n)` accepts one through four and `maintain()` applies the
watermark for owners with their own scheduling loop.

See the [measurements and fault matrix](../shorafs-gc.md).
