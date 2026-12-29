# Native RAID v9 and shoraFS format 3

**The [four-HC620 RAID10 run](s6-full-v9.md) assigned 51,628 logical
zones and wrote 23.949 TiB of live data.** This occupied 95% of the
usable volume. The separate [capacity simulations](native-v9-capacity.md) fill and
verify the last logical zone in each layout. They leave most other
zones empty. The [implementation](rfcs/0042-native-map-pages.md) targets
native zoned volumes, including shoraFS. It does not provide a full-drive
4 KiB translated block map.

| Four members | Writable MiB per zone | Usable TiB before filesystem reservations | First invalid logical zone |
|---|---:|---:|---:|
| RAID0 | 1,024 | 50.418 | 51,628 |
| RAID10 | 512 | 25.209 | 51,628 |
| RAID5 | 768 | 37.813 | 51,628 |
| RAID6 | 512 | 25.209 | 51,628 |

These numbers assume 51,632 sequential zones per member, 256 MiB per
zone, four reserved bands, 4 KiB sectors and 64 KiB stripe units. For
RAID5 use the zone length to calculate the next start and the smaller
capacity to calculate writable bytes. Every layout keeps four spares
when the persisted physical zone count exceeds 1,024. Allocation may
assign a low physical band to a high logical zone.

## Versions and migration

New arrays default to v8. New filesystems default to format 2.
The two format options are independent. Ordinary assembly and mount
preserve both versions. For a disposable example using four **new**
emulator files in an empty directory, set `bin` to the absolute path
of a build with `--shorafs=y`.

```bash
set -eu
set -- a b c d
for member do
    "$bin/shora" native-member-create "$member" 1 1032 768 4096
done
"$bin/shora" native-array-create raid10 example 1028 --format 9 --stripe-unit-kib 64 "$@"
"$bin/shora" native-volume-create files 1028 "$@"
"$bin/shorafs" mkfs files --format 3 "$@"
"$bin/shora" native-inspect "$@"
"$bin/shorafs" check files "$@"
```

The optional sector size follows the conventional reservation in MiB.
The emulator defaults to 512-byte sectors. It accepts up to 256 GiB of
conventional space and a 32 TiB file including both regions. The host
filesystem must support the resulting sparse file length. Zero checks
skip only reported holes and verify allocated extents. Unsupported hole
queries use bounded reads.

Read `format_version`, `logical_zone_limit`, `reserved_spares` and
`metadata_bytes` from `native-inspect`. The last value counts the
conventional prefix reserved per member by the array, including its
checkpoint store. `checkpoint_budget` checks both the directory root
and the paged image. A geometry ceiling alone cannot establish available
metadata space. `native-grow-pool` and `native-grow-volume` take
increments. Release filesystem leases before extending a volume.
Growing [filesystem metadata](rfcs/0041-shorafs-format3.md) requires
an adjacent free conventional range.

For a healthy v8 file array follow the [offline copy procedure](native-migrate-v9.md).
It requires a new destination and leaves the source unchanged. Live
conversion, physical-member copying and pool-bound migration remain
unsupported. The [cross-version test](../tests/integration/native-v9.py)
uses a previous v8-only executable to write and reread v8 arrays and
checks that the old reader rejects v9.

## Checksum dirty pages

For a new v9 array, `native-array-create` and
`native-array-create-rotating` accept `--checksum-dirty-pages N` with
`--format 9`. With no option the request remains 4,096 pages. The
array reserves extra conventional space for the checksum tree at
creation. `native-inspect` reports the persisted limit in
`checksum_dirty_pages`. Mounting or growing the array cannot change
this reservation. The clean-page cache is a separate setting.

The limit must fit two complete paths including the root reserve.
The CLI rejects values below four or above 16,384. The required lower
bound increases with tree depth. The formatter also caps the request
at the size of the full tree including its path reserve. Once the
array has application indexes the checksum tree can use at most
12,288 of the 16,384 shared dirty pages.

The [32 GiB comparison](s6-overlay-limit.md) used
`--checksum-dirty-pages 8192` as the higher setting on RAID10 and
RAID6. The larger reserve cost 16 MiB per member. Each pass avoided
one foreground checkpoint. More unsynced bytes could be lost at a
cut, and replay immediately after sync did more work. Set application
sync boundaries for the amount of work that may be lost.

## Verification

* [Persistent emulator files](../tests/integration/native-v9.py) exercise
  four layouts, rotating RAID5, format selection, growth, overflow,
  object lifetime across processes, permuted paths and reading a full
  stripe plus its tail from the last zone. The `--full` run uses the
  default 1 GiB journal on this geometry. The [in-memory capacity
  measurements](native-v9-capacity.md) specify a different journal and
  dirty budget. Do not compare their startup times directly.
* [Format 3](../tests/fs/v9_test.cpp) starts with a populated 940-zone
  volume, expands both the volume and its metadata and checks old and new
  bytes after restart. A separate fresh full-size filesystem reuses a
  persisted unreferenced prefix in zone 51,627. It places an 8 MiB
  contiguous extent and data at a sparse file offset of 2^48 + 4,093,
  verifies attributes and contents after removing both caches, relocates
  live data with GC and checks the reclaimed zone. An overlapping extent
  with matching bytes and recomputed slot CRC must be refused.
* [Recovery faults](../tests/array/v9_recovery_test.cpp) cover page and
  root publication, log acknowledgement, stale or torn copies, pointer
  drift, interrupted growth, collection and rebuild. The model checks
  committed prefixes after restart. The [tail](../tests/array/v9_tail_test.cpp)
  and [rebuild](../tests/array/v9_rebuild_test.cpp) tests add exhausted
  tail slots, log overflow, interrupted two-member replacement on RAID6
  and reads after losing the other two members.
* [Linux VM tests](../tests/integration/linux-zoned.py) run the v8/format 2
  and v9/format 3 combinations on four memory-backed Linux zoned devices.
  They exercise direct file staging and the clean tier, plus RAID staging
  on v9. They kill the process after fsync and another volatile overwrite,
  remove caches, reverse member order and verify the acknowledged bytes.

See the [integrated log](evidence/native-v9.log) for per-build results.
To reproduce the nonprivileged tests from the repository root with
`bin` set as above, run

```bash
"$bin/shora_tests" v9
TAU_SHORA_V9_DENSE_LAST=1 "$bin/shora_tests" "native v9 capacity"
python3 tests/integration/native-v9.py "$bin"
python3 tests/integration/native-v9.py "$bin" --full
python3 tests/integration/native-migrate-v9.py "$bin" --capacity
```

The full file test needs sparse files about 12.74 TiB each. Each member
writes about 403 MiB of pointer records plus metadata and payload.
Use `--previous /path/to/v8-only/shora` on the CLI test to check both
reader directions. Run the Linux tests only inside the designated VM.

Combining `--full` and `--previous` checks two different boundaries.
On a small member the old adapter can read the device header and must
reject the v9 checkpoint version. On a 12.74 TiB member, the 1 TiB file
limit in `34a4886f4` stops the old adapter at the device header. The test
checks that refusal on the blank members and again after v9 creation and
growth. The current CLI still has to reopen the grown volume, write and
read its last logical zone and reject out-of-bounds requests.
The [four-layout replay](evidence/native-v9-previous-full.log) used
the v8-only CLI from `34a4886f4` and the v9 CLI from `e46e0d1`. It
also confirmed that the old reader saw both the original v8 payload
and the data appended by the new writer.

## Outstanding limits

* Recovery still materializes the complete zone map and traverses all
  reachable radix pages. At most 16,384 fresh dirty nodes are shared by
  the array's indexes. Captures, replay, clean caches, namespace and zone
  state need additional memory. A [dense RAID10 recovery](native-v9-dense.md)
  with 211,468,288 checksum entries took 306 s for the final healthy open
  on local files. Physical disks and additional filesystem indexes can
  change this cost substantially.
* At most 1,024 nonempty partial tails can be live at this scale. Closing
  or finishing a zone early retains its tail. A full-stripe completion
  releases the tail after installation, which FLUSH can force. Reset also
  releases it. Full-stripe writes into empty zones need no tail slot.
* The earlier [NAS run](shorafs-admission.md) measured a 95% occupied
  **20 GiB** v8/format 2 volume with 512 MiB of file staging. The
  [full-volume v9 test](s6-full-v9.md) uses RAID10, Format 3 and
  both file and RAID staging. Other layouts, cache saturation, physical
  transfer between hosts and an attended power interruption still need
  separate full-scale measurements.
