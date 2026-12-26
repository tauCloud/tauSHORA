# Four-member native v9 dense recovery fixtures

Build `shora_native_v9_dense` with benchmarks enabled. In a private
scratch directory run the binary with a logical zone count and an
optional layout. The default remains RAID10.

```text
shora_native_v9_dense 3
shora_native_v9_dense 64 raid0
shora_native_v9_dense 320 raid5
shora_native_v9_dense 1 raid6
```

All layouts use 4 KiB sectors, 256 MiB physical bands, 64 KiB units
and 4,096 stripe keys per zone. Each key stores four CRC32C values
in physical member order, followed by 16 zero bytes.

| Layout | Payload per stripe | Writable per zone | Address stride | Missing slots during replay | Missing slots rejected |
| --- | ---: | ---: | ---: | --- | --- |
| RAID0 | 256 KiB | 1 GiB | 1 GiB | None | 0 |
| RAID10 | 128 KiB | 512 MiB | 512 MiB | 1 | 0 and 2 |
| RAID5 | 192 KiB | 768 MiB | 1 GiB | 1 | 0 and 1 |
| RAID6 | 128 KiB | 512 MiB | 512 MiB | 1 and 2 | 0, 1 and 2 |

Slots above are zero-based. RAID5 uses the native rotating placement,
moving each logical shard right by the stripe number modulo four
within its zone. The checksum key space is dense across the 256 MiB
address gap. RAID6 stores data in slots 0 and 1 and P and Q in
slots 2 and 3. RAID10 mirrors slots 0 and 1 onto 2 and 3.

## Independent checks

The main fixture uses four sparse temporary metadata files and four
files for the final stripe. Earlier physical data units are generated
on demand. Their first four bytes are a little-endian tag. Each
remaining byte is 0x5d. For data lane `d` the tag is
`2 * key + d` on RAID10, preserving the original fixture. On the
other layouts the tag is `4 * key + d` rotated left by `8 * d`
bits as a 32-bit word. Each generated parity unit is represented by
its prefix and repeated fill byte. The fixture computes P by XOR
and RAID6 Q as the first data byte XOR twice the second data byte
in the native field. A CRC difference table covers all five pattern
bytes, including the repeated fill.

A separate production v9 array writes 384 complete stripes across
three 128-stripe zones. After cold assembly the benchmark compares
the checksum payloads, all 1,536 physical member units, logical bytes,
zone generations, write pointers and full-zone boundaries. Each
sample on the larger fixture compares the synthetic patterns against
the full production encoder and reads the volume through the native
path. The last stripe is written using FUA, replayed from the journal
and checked directly on all four members after the journal is folded.

Each layout must refuse assembly beyond its failure budget. The
recovery test persists only 512 bytes of a checkpoint write before
reporting an error. The next read-only open omits the slots shown
above and injects corrupt reads of a map page and checksum root on
member 0. RAID0 keeps all members for recovery. The test separately
rejects loss of every copy of either page. The final cold read phase
checks verified data reconstruction through the redundancy limit,
then rejection with one more bad unit. For RAID6 this includes loss
of both data units of stripe zero, requiring both P and Q.

## Reading the index after losing members

Recovery sorts up to 65,536 leaves by slot and groups nearby pages into
reads of at most 1 MiB. Earlier builds assigned each run to one of the
original member slots. A missing slot forced a separate replica lookup
for every page in the run. The new selection distributes runs over
present replicas in the certified slot order, independent of discovery
order. A short read or I/O error still retries individual pages. Each
page must pass the normal decoder. One corrupt leaf retries that leaf
alone. Strict scrub continues to visit every copy.

The [batched metadata I/O regression](../tests/meta/paged_index_test.cpp)
populates 640 leaves over three windows on four-member RAID6. It removes
slot 0, then slots 0 and 2, and assembles the survivors in reverse order.
The clean runs allow individual reads for internal nodes only. The test
also injects a failed transfer, a one-byte short read and corrupt copies,
compares all 640 keys and rejects loss of the last valid replica.

## Scope of the software runs

The [matrix log](evidence/native-v9-dense-layouts.log) covers 1, 3, 64
and 320 zones for each layout. The three-zone RAID10 case omits the
layout argument. Up to 64 zones every checksum value is checked. The
320-zone case spans two COW captures and checks the complete page
walk, counts, zone map, owners and 268 boundary or seeded stripe
probes. Timings include shared host I/O and are only for tracking
test cost. This matrix does not measure full-drive write throughput
or physical power loss.

## Full geometry on all four layouts

On December 26, 2026 all four variants at `7ceb55d` reached **51,628
simultaneously assigned bands** on 51,632 physical zones per member.
Every layout used 530 map pages and 3,356,641 reachable checksum
index pages for 211,468,288 keys. The fixture seeded all but the final
key over 206 checkpoints. Native FUA supplied the last stripe.
The runs used no external cache.

Every replay below followed the 512-byte interrupted write into a
12,288-byte checkpoint request. Each damaged read-only assembly
recovered through another metadata replica and preserved the checkpoint
sequence. A writable open folded the replay. A fresh read-only open
confirmed epoch 210. All four rejected corruption of every copy of the
tested map page or index page and the excess member loss listed above.

| Layout and log | Missing at replay | Attempted index page reads during replay | Replay open s | Replay peak KiB | Final cold open s |
|---|---:|---:|---:|---:|---:|
| [RAID0](evidence/native-v9-dense-four/raid0.log) | 0 | 3,356,647 | 288.553 | 44,880 | 256.201 |
| [RAID10](evidence/native-v9-dense-four/raid10.log) | 1 | 3,369,761 | 311.098 | 43,052 | 341.493 |
| [RAID5](evidence/native-v9-dense-four/raid5.log) | 1 | 3,369,761 | 255.987 | 42,944 | 270.528 |
| [RAID6](evidence/native-v9-dense-four/raid6.log) | 2 | 3,395,988 | 228.165 | 41,104 | 249.031 |
| [Earlier RAID6](evidence/native-v9-dense-four/control.log) | 2 | 4,635,636 | 182.039 | 39,784 | 263.887 |

The RAID6 control used the same fixture on `36bca58`. Distributing
read batches over present members reduced attempted page reads by
26.7%. The later replay took longer on this shared host. A page count
includes retries and a single command can attempt multiple pages.
Each open has a separate process high-water mark. The heaviest seed
process reached 211,512 KiB. These runs exercised an entire reachable
metadata graph and **268 sampled data stripes** at each checked open.
The [standalone checksum test](native-v9-capacity.md#dense-checksum-index)
compared every value in a separate full index.

Run each layout separately, with roughly 54 GiB free for temporary
files in the working directory. The [archive regression](../benchmarks/test_native_v9_dense.py)
needs only the five logs.

```sh
for layout in raid0 raid10 raid5 raid6; do
    shora_native_v9_dense 51628 "$layout" || exit 1
done
python3 -m unittest discover -s benchmarks -p test_native_v9_dense.py
```
