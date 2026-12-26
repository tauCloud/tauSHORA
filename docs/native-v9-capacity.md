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
These local storage timings exclude data stripes, the zone map, journal
replay and any filesystem. A full native volume with all of those
structures populated still needs a separate recovery test.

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
