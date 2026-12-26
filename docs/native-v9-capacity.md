# Native RAID v9 capacity on HC620 geometry

**All four layouts reached 51,628 logical zones.** Each reopened with the
last zone full and the last stripe intact. The [capacity regression](../tests/array/v9_capacity_test.cpp)
uses the native allocator, writer, checksum tree, journal and assembly code.
The [sparse adapters](../tests/support/v9.hpp) run in memory. Physical HC620
qualification, 95% whole-drive occupancy and attended power loss remain open.

## Geometry and boundaries

Each of four members has 51,632 sequential 256 MiB zones, 4 KiB sectors and
134,144 MiB of conventional metadata space (CMR). Four spare bands withhold
1 GiB of sequential space per member. The test uses 64 KiB per member per
stripe, a 128 MiB journal per member and a 16,384-page checksum overlay.
The capacity column below counts data after parity and redundancy. RAID5
has 768 MiB of writable space per 1 GiB logical zone. Its address padding
does not contribute to usable capacity. Filesystem reservations and optional
indexes are outside this measurement.

The test grows one pool and its volume through 940, 941, 1,025 and 51,628
zones. It verifies distinct sealed data and partial tails at indices 0,
939, 940, 1,023, 1,024 and 51,627. A final FUA extends the high tail after
a checkpoint. Assembly with cold caches must recover the extension from HDD
images alone. A second writable assembly rotates the checkpoint, followed by
another read-only check. The first out-of-bounds zone, a growth request
that would spend the spare reserve, an overflowing growth request and an
undersized CMR allocation must all fail before member mutation. A separate
v8 array still replays data at 940 zones and rejects growth to 941.

The optional last-zone test issues real native appends through all 4,096
stripes of zone 51,627. It seals the pre-existing tail, fills the gap with
zeroes, writes a distinct final stripe with FUA and rejects another append.
It then checkpoints and reopens to check the first bytes, the final stripe,
the checksum entry count and the full-zone write pointer. This exercises
the highest usable logical checksum key. Physical placement is independent.
A separate adapter check writes the first and last sector of physical
zone 51,631, advancing the simulated pointer across the unused middle.

## Results

The [six runs](evidence/native-v9-capacity.log) used Clang 18.1.3 with
`-O2` on Linux x86-64 under WSL2. Each mode ran three times in a fresh
process per trial. Times are medians on a shared host and include simulator
overhead. Setup covers creation through the last FUA, growth and assertions.
Cold assembly covers reading the certified root, map pages, indexes and
journal up to the read-only open returning. The last column times a separate
writable reopen, last-zone fill, checkpoint, read-only reopen and checks.

| Layout | Usable TiB | Reserved CMR MiB/member | Touched CMR MiB total | Cold reads MiB total | Setup ms | Cold ms | Last zone MiB | Fill and verify ms |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| RAID0 | 50.418 | 13847.22 | 8.988 | 19.473 | 268.4 | 172.5 | 1024 | 1569.7 |
| RAID10 | 25.209 | 13591.22 | 9.039 | 16.473 | 170.9 | 187.2 | 512 | 1209.9 |
| RAID5 | 37.813 | 13719.22 | 9.000 | 17.973 | 158.3 | 108.9 | 768 | 2050.7 |
| RAID6 | 25.209 | 13591.22 | 9.043 | 16.473 | 115.3 | 111.8 | 512 | 1786.2 |

- Reserved CMR measures the span through the last arena on one member,
  including the certificate banks, tails, checksums, journal, map pages
  and alignment. Touched CMR counts distinct durable 4 KiB pages across
  all four members before the dense fill. All cold reads were from CMR.
  The byte counters exclude zone reports and later file or volume reads.
- The root budget was 41,399 bytes on RAID0 and 45,495 bytes on redundant
  layouts within the 192 KiB certificate payload limit. The map budget was
  10,334,096 bytes. The checksum arena reserved 3,373,350 pages. The sparse
  sample used 20 pages and a 421,672-byte allocator bitmap.
- Process peak RSS reached 69,436 KiB in the sparse series and 144,088 KiB
  with last-zone fills. This includes the simulator, all four layouts run in
  sequence and verification buffers. The simulator shares equal-length
  zero buffers while retaining each volatile command and its fault point.
  It leaves durable zero pages sparse. Neither RSS value predicts memory
  usage with all zones populated.

## Complete ownership and reset replay

The [v9 map benchmark](../benchmarks/native-v9-fullmap.cpp) exercises
three separate native arrays per layout. The [run log](evidence/native-v9-fullmap.log)
covers four-member RAID0, RAID10, RAID5 and RAID6. Each uses 256 MiB zones,
4 KiB sectors, 64 KiB stripe units, a 32 MiB journal per member and inline
writes with staging disabled. A cold open discards the writer, native caches
and member adapters, then assembles the surviving sparse images read-only.
Open time includes native recovery. Process peak RSS includes the builder,
the simulator and previous phases. These are single software trials.

1. **51,628 owners.** Each logical zone has its own volume with a unique
   128-byte ID. The certified map spans 9,138,521 bytes in 2,285 pages.
   The writer seals one stripe in each of 128 evenly spaced zones, including
   both endpoints. The checker reads every volume and observes its resolved
   logical zone through the existing read hook. This catches a swapped
   mapping even between empty zones. It checks all pointers and band
   assignments. Corrupting the preferred copy of the last owner's page
   exercises replica fallback. Corrupting every copy prevents assembly.
2. **51,628 generation changes.** A single leased volume has three sealed
   stripes. Resetting every zone in reverse order produces one transaction
   spanning four journal groups. A torn first or last member FUA before
   acknowledgement can recover either complete generation. Mixed generations
   fail the test. After acknowledgement every zone must advance exactly once,
   release its band and expose no old data. The test interrupts the recovery
   checkpoint, retries and verifies the folded map after another cold open.
3. **All 51,628 bands assigned.** On each of four full-size sparse
   geometries the allocator used 51,628 distinct bands and left four
   empty spares. Each zone receives one complete tagged stripe. FINISH
   advances all but zone zero to the end without filling the remaining
   sectors. Zone zero receives a 4 KiB FUA tail after checkpoint. Recovery
   checks every stripe, the journal tail, the band map, all member pointers
   and the empty spares. Redundant layouts repeat the checks with member
   zero absent.

The [full-domain runs](evidence/native-v9-fullbands.log) used `bc46d05`
on one pinned CPU. Each pair below shows healthy assembly followed by
assembly without member zero. Verification time includes assembly.

| Layout | Assign and seal (s) | Cold open (s) | Verify (s) | Peak process KiB |
|---|---:|---:|---:|---:|
| RAID0 | 352.81 | 1.63 | 6.27 | 2,732,740 |
| RAID10 | 355.08 | 2.03 / 1.94 | 6.18 / 5.98 | 2,747,716 |
| RAID5 | 311.86 | 10.80 / 2.44 | 21.47 / 7.83 | 2,420,840 |
| RAID6 | 380.74 | 1.58 / 1.60 | 4.67 / 6.20 | 2,756,324 |

Other processes shared the host, including during the slower healthy
RAID5 open. Each condition has one observation. These times do not
establish a performance difference between healthy and degraded modes.
The test uses 51,628 sealed stripe checksums. The separate dense test
below exercises 211,468,288 checksums. Physical byte occupancy stays low
in the band test.

Build with `xmake f -m release --benchmarks=y` and
`xmake shora_native_v9_fullmap`. The two counts independently select the
map domain and allocation domain. Both add four physical zones.
The allocation trial repeatedly scans the band table during reclamation.
Increasing the second count substantially increases runtime and memory.

```sh
xmake run shora_native_v9_fullmap 37 13
xmake run shora_native_v9_fullmap 51628 1025
xmake run shora_native_v9_fullmap 51628 8192 raid10
xmake run shora_native_v9_fullmap 51628 51628 raid6
```

### Reclaim cost as more bands fill

Reclaim now combines the inventories into one temporary vector with
one presence flag and an open-member mask per physical band. Linux
contributes each member's tracked state under its inventory lock.
The vector expires after the pass. A reset still requires an exclusive
claim and a fresh check of every member while the band is pinned.

On v9 a previously confirmed FINISH can skip taking another pin when
the band, generation and membership epoch still match under the zone
lock. Otherwise reclaim pins and rechecks before issuing FINISH. A
[ten-member regression](../tests/array/v9_map_test.cpp) interrupts the
physical operation after logical commit, restarts, checks every pointer
and reuses the band for another generation. The highest member bit also
has to close an open zone and reset a stale unowned band.

| RAID10 bands assigned | Trials per version | Original fill (s) | Combined inventory and FINISH check (s) |
|---:|---:|---:|---:|
| 1,025 | 3 | 0.589 | 0.177 |
| 8,192 | 1 | 69.56 | 3.79 |

The [development measurements](evidence/native-v9-reclaim.log) include
the intermediate version, per-run timings and the failing assertion on
the original code. Times are medians for 1,025 bands and single samples
for 8,192 bands. The simulated members share a host. The allocator
still scans the band table on each pass, so the cumulative work of a
complete fill still grows quadratically with the number of bands.

## Dense checksum index

A separate [file-backed experiment](../benchmarks/native-v9-checksums.cpp)
tests the checksum arena at the same 51,628-zone limit. It calibrates
the sizes and encoding against a real stripe written by a simulated
native v9 RAID10 array, then generates deterministic values for every
stripe. Four temporary files store replicas of the index. The production
paged index, deferred captures, verified page writes and certificate
store publish new roots. The last update changes both endpoints after
all keys are occupied. A new process opens the files read-only, walks
the reachable pages, reconstructs the allocator and checks values. It
requests file-cache eviction via `POSIX_FADV_DONTNEED`. The OS may keep
some pages resident.

The [first full-size run](evidence/native-v9-checksums.log) used the
index implementation at `d1e534b`. It filled 211,468,288 entries in
658.19 s across 207 checkpoints. The largest dirty set was 16,323 pages
against a 16,384-page budget. Recovery read 3,356,641 pages in 278.70 s
with 64 cached pages, a 421,672-byte allocator bitmap and a peak RSS
of 8,324 KiB. The value check covered 12 boundary and 256 seeded probes.

A second run of the [same benchmark](evidence/native-v9-checksums.log)
with `--all` checked **all 211,468,288 values**. It filled the tree in
583.95 s and again used 207 checkpoints with 16,323 dirty pages at peak.
The cold open took 332.20 s for 3,356,641 page reads. Peak RSS in the
opening process at that point was 8,588 KiB. The separate sequential
comparison of every key with its deterministic value took 1,907.76 s.
All values matched, including the two rewritten endpoints. Peak RSS
including the builder was 206,708 KiB. The four temporary files were
removed after the run.

These local storage timings exclude data stripes, the zone map, journal
replay and any filesystem. The [dense native RAID10 run](native-v9-dense.md)
combines a full map and checksum index with journal replay and a real
final FUA append on simulated members. That run checks the key count and
268 stripe samples. It generates the earlier user data on demand.

[Regression tests](../tests/meta/paged_index_deferred_test.cpp) rotate
the roots of a smaller dense index and verify every value after a torn
page and an uncertified replacement. A single corrupt replica allows
a read but fails strict scrub. Losing every copy of a reachable page
prevents open.

## Reproduce

Build the tests in release mode. Use the same filter for the default and
full last-zone cases. The standalone measurements above ran only this
test entry point, so unrelated tests did not contribute to peak RSS.

```sh
xmake f -m release --tests=y
xmake shora_tests
xmake run shora_tests "native v9 capacity"
TAU_SHORA_V9_DENSE_LAST=1 xmake run shora_tests "native v9 capacity"
```

To reproduce the metadata test, use an existing scratch directory with
at least 52 GiB free. The helper creates a private subdirectory and
removes its four files on normal exit. A 64-zone smoke test needs
much less space. Use `--all` for exhaustive value checks above 64 zones.

```sh
xmake f -m release --tests=y --benchmarks=y
xmake shora_native_v9_checksums
xmake run shora_native_v9_checksums "$SCRATCH" 64
xmake run shora_native_v9_checksums "$SCRATCH" 51628 --all
xmake run shora_tests "paged index deferred"
```
