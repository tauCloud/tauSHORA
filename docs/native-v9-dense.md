# Dense native v9 recovery on sparse files

The [integrated benchmark](../benchmarks/native-v9-dense.cpp) exercises
a four-member RAID10 with one volume, 4 KiB sectors, 256 MiB physical
zones and 64 KiB units. Each logical zone holds 4,096 stripes of 128 KiB.
At 51,628 zones this gives 211,468,288 checksum entries. The model has
four spare bands at that size. The [four-layout extension](native-v9-dense-layouts.md)
adds independent placement checks, rotating RAID5 and dual-parity
recovery. The results below use the original RAID10 fixture.

## What is on disk

A production v9 formatter creates an empty array, one volume named
`all`, its embedded checksum index and the journal. Four regular files
hold the complete protected metadata. Four smaller files hold the
**last** stripe, actually submitted to the RAID writer with FUA.

To avoid writing tens of TiB, the benchmark constructs the preceding
stripes and metadata as a deterministic fixture.

* Logical zone `z` owns physical band `N - 1 - z`. The two mirrors
  of data lane `d` contain identical 64 KiB units. Their first four bytes
  hold `2 * key + d` in little endian. Each following byte is `0x5d`.
  The key is `4096 * z + stripe_in_zone`. Reads derive these bytes
  from physical position, independently of the stored checksums.
* A fixed-length CRC32C difference table computes both checksums per
  stripe. The public embedded paged index receives all keys except the
  last through deferred updates. Each bounded capture writes verified
  COW pages to all four members. The test updates the affected 37-byte
  map rows, checksum descriptor and journal epoch in the original empty
  image, alternates changed 4 KiB map slots and publishes the updated
  directory through the production checkpoint store. This fixture
  encoder is local to the benchmark.
* A separate small array writes 384 complete stripes using ordinary
  production appends. This checks the encoding, zone generation, write
  pointer, full-zone boundaries and cold readback against the model.
* The main array starts one stripe short. A new writable assembly
  appends the last stripe at the expected offset. Its checksum and
  zone delta remain in the journal. The test checks the prior root's
  count separately from the replayed count.

The exercise measures metadata recovery and sampled data integrity.
It excludes bulk media writes, mechanical latency, filesystem metadata,
a full data scrub and physical power loss.

## Failure and recovery coverage

Each phase starts in a new process. Faults target current reachable
pages, with independent counters proving injection.

1. Corrupt all copies of the first referenced map page during reads,
   then all copies of the checksum root page on a separate open.
   Both assemblies must fail.
2. Interrupt the writable recovery checkpoint by persisting only the
   first 512 bytes of one member's first auxiliary write and returning
   an I/O error. The last acknowledged stripe must remain readable.
3. Omit member 1 and corrupt the preferred metadata copies of the map
   and checksum root on member 0. Require read-only recovery via the
   remaining replicas and replay of the final stripe.
4. Reopen writable to fold the journal. Open again with all files
   read-only. Check every band, zone generation, write pointer, owner,
   checksum count and allocated page count. Corrupt one data mirror
   on reads and require verified fallback. Corrupt both, require a read
   error, then clear injection and recheck the data.
5. Each successful assembly checks 12 boundary probes and 256 seeded
   probes through the production volume reader, comparing the bytes
   and native CRCs. Up to 64 logical zones it also checks every checksum
   value. Larger cases walk every index page on recovery and sample
   values. The epoch and fully folded entry count are checked after
   the final read-only phase.

The final `cold` timer starts at checkpoint-store assembly after
opening the files and requesting `POSIX_FADV_DONTNEED`. The OS may
retain pages. Other opens also inspect the fixture map to identify
fault targets and the pre-replay entry count. The final cold open
defers that inspection until after the production reader finishes.
The benchmark disables the volatile data cache for all sample reads.

## Reproduce

Build with `xmake f -m release --benchmarks=y` and
`xmake shora_native_v9_dense`. Run the binary from a private scratch
directory on a filesystem supporting sparse files. The first argument
is a decimal zone count from 1 through 51,628. Omit the optional layout
for RAID10. Use 3 to check every key
and 320 to cross multiple captures. The [small runs](evidence/native-v9-dense-small.log)
include compiler, CPU limit, source hash and resource measurements.

The full-size run requires at least 54 GiB of available scratch space.
Allow for concurrent filesystem usage and substantial I/O. The four
metadata files each have a sparse apparent size of 131 GiB. The helper
uses a new private directory, exclusive regular-file creation and
no-follow opens. It removes the eight scratch files upon exit. An
external process kill can leave the private directory behind.

## Full geometry

The [51,628-zone run](evidence/native-v9-dense.log) used the same
[source snapshot](evidence/native-v9-dense-sources.sha256) as the small
cases. The manifest records the exact measurement build before the
benchmark's integer-width, optional-check and output formatting cleanup.
The integrated build repeated the 1, 3, 64 and 320 zone cases. Each
of the four metadata files in the full run held a
replica of all 3,356,641 reachable checksum pages. The final eight files occupied
55,022,297,088 bytes in total, measured by allocated blocks. Each successful
phase checked every owner and 268 stripe samples.

| Phase | Open seconds | Peak RSS at open, KiB |
| --- | ---: | ---: |
| Seeded writable assembly | 292.675 | 46,288 |
| Read-only degraded replay after interrupted recovery | 536.091 | 36,604 |
| Writable replay and checkpoint retry | 359.833 | 46,364 |
| Cold read-only assembly after fold | 306.043 | 43,784 |

The seed published 211,468,287 keys across 206 captures in 566.55 seconds.
The native writer then committed the last stripe with FUA. Recovery
persisted only 512 bytes of a 12,288-byte write before the injected
error. Degraded assembly recovered the last key via journal replay.
After the retry, the checkpoint itself held all 211,468,288 keys.
Both metadata fault cases and the two mirror corruption checks
produced the expected results. These times describe the local file
backend under shared host load.
