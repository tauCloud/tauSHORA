# shoraFS sync cost

Build [shora_fs_sync](../benchmarks/shorafs-sync.cpp) in release
write-back mode with `--benchmarks=y`. Run it without arguments.
Each CSV row covers one operation across four simulated members.
[Before and after totals](../benchmarks/results/shorafs-sync.csv) sum
rows by layout and operation. Divide by `operations` for means. Columns
without a before/after suffix were identical in both runs. Writes and
write bytes include data, journal replicas and checkpoint traffic.

Each workload starts on a fresh native v9 array with eight logical
zones, 256 MiB member zones, 64 KiB units and Format 3. A 4 MiB journal
per member makes checkpoints easier to reach. Setup, seeding and cold
readback after dropping volatile data are outside the samples. The
[HM-SMR model](../benchmarks/README.md#native-timing-model-rfc-0023-s1-3)
charges 100 µs per command, 8 ms per seek, 4.2 ms per FUA or dirty FLUSH
and 240 MiB/s transfer. Seeks, reports and virtual time are modeled.
There is no FUSE, CPU, scratch-device time or background maintenance.

- `create4` and `create64` write a new 4 or 64 KiB file, sync it and sync
  the directory. `rename` writes 4 KiB, renames and syncs the directory.
  `sync-rename` also syncs the file before rename as in
  [s6files.py](../benchmarks/hc620/s6files.py).
- `append` writes 4 KiB and syncs. One `append3` round admits three
  such writes in file order before three concurrent syncs take the
  guard. This is one possible worker schedule.
- `random8` overwrites eight 4 KiB pages then syncs. `mixed` alternates
  one 1 MiB stream write and one synced random overwrite. `mixed8`
  syncs after eight pairs. The stream syncs again at EOF. Offsets use
  MT19937 seeded with 620 modulo 256 on a 1 MiB file. Suffixes select
  1 MiB of file staging or 1 MiB of split cache, enabled before seeding.
- `checkpoint` writes a stripe and explicitly checkpoints. Next come
  a synced 4 KiB append (`after-checkpoint`) and an unchanged sync (`clean`).

## Member commands

Under the [durability contract](durability.md), file and directory sync
drain all earlier writes, including other files' volatile pages. The
first sync covers all three admitted appends. A clean array issues no
commands. A rename after a file sync changes the namespace and needs a
new commit. No sync can return early based on its inode alone.

- A partial stripe stays in the tail. J3 puts its patch and the mapping
  in the same transaction. J2 requires all replicas before success.
  Each transaction here fits one group. Adjacent groups already share
  one FUA per receiving member. RAID0 writes one copy, RAID10 a mirror
  pair, RAID5 two copies and RAID6 three.
- A full stripe writes every member. J1 requires a FLUSH of each dirty
  domain before journal FUA. A range FUA cannot replace this barrier.
  CLOSE releases open-zone resources. The model charges two REPORTs
  per CLOSE plus explicit zone queries in these workloads. Neither
  command grants durability.
- A checkpoint writes changed pages, including any changed tail in the
  alternate slot (T2), flushes, verifies and persists the certificate
  before ring reuse (J4). The model counts certificate writes and their
  FLUSHes separately. Shared data domains use the page barrier. Separate
  domains still flush first. Failure poisons the array.
- Overwrites can read old checksum intervals to split extents. The
  [split cache](s6-split-cache.md) can supply verified checksums.
  These reads and checkpoint verification both contribute to seeks.

Run `shora_tests "shoraFS sync"` for [counts and cuts](../tests/fs/sync_test.cpp).
With FUSE available, `python3 tests/integration/shorafs-sync.py BIN_DIRECTORY`
checks recovery after daemon loss on disposable files.

## Results

Compared with `4790881`, a shared checkpoint no longer leaves a dirty
mark for the next tail commit. Only the following totals changed.

| Workload | Layout | Operations | Commands before → after | FLUSH before → after | Virtual ms before → after |
|---|---|---:|---:|---:|---:|
| after-checkpoint | RAID0 | 1 | 5 → 1 | 4 → 0 | 12.433 → 12.333 |
| after-checkpoint | RAID10, RAID5 each | 1 | 6 → 2 | 4 → 0 | 12.433 → 12.333 |
| after-checkpoint | RAID6 | 1 | 7 → 3 | 4 → 0 | 12.433 → 12.333 |
| create64 | RAID10 | 64 | 806 → 802 | 136 → 132 | 1260.599 → 1260.499 |
| create64 | RAID6 | 64 | 869 → 865 | 136 → 132 | 1260.566 → 1260.466 |

On RAID10, 64 small creates used 128 journal FUAs and eight data
FLUSHes. Sync before rename doubled the FUAs. With warm split hints,
`random8` went from 32 member reads to zero and 344.631 to 93.397
virtual ms across eight batches. The same comparison for `mixed8`
was 15 to zero reads and 310.826 to 89.259 virtual ms. Both kept
the same barriers. Working set and CPU cost matter on a mount.

## Small files without fsync

Build [shora_fs_create](../benchmarks/shorafs-create.cpp) with the same
options. Run it on simulated RAID10 members or pass `--files` for temporary
regular files. CPU and wall times are means. Other columns are totals.
Member counts are simulation only. Journal FLUSH and FUA times can be
inside submit time. The loop excludes the following shared sync.

With 64 KiB units, eight 16 KiB writes seal a stripe. After the first
seal, admission used to count the growing tail repeatedly until commit.
It also kept charging patches consumed by seals. The [pressure estimate](durability.md)
now tracks live patches, shard checksums and distinct index keys.
Tail CRCs extend over new bytes only.

For 1,024 short names, compared with `1df0019`, automatic commits went
from 13 to zero, member FLUSHes from 52 to zero and journal FUAs from
26 to zero. Both runs issued 512 data writes, 20 member reports and no
checkpoints. The final sync issued four FLUSHes and two FUAs in both.
In three file-backed runs, journal FLUSH and FUA took 97–98% of the
old foreground time. Median wall time fell from 4,041 to 60 µs/file,
or 5,098 to 1,604 µs/file including sync. These depend on host storage.

| In-memory workload | Median CPU µs/file before → after, six runs |
|---|---:|
| Create and write 16 KiB | 52.7 → 32.9 |
| Including one shared sync | 53.0 → 46.8 |
| Create empty, first 1,000 | 3.4 → 2.2 |
| Add 9,000 to the same directory | 3.7 → 2.7 |
| Unlink written files | 2.9 → 2.6 |

Temporary counters in the combined loop found two native edits, five
slot encodes, 6.34 staged radix pages (including checksums), no page
encodes and two volume reports per file. Only one report scanned all
zones in the loop. CRC input fell from 93,269 to 47,624 bytes/file.
CPU timer samples in hardware CRC fell from 54/239 to 17/173.
Empty creation touched three pages and encoded two slots. A separate
first write to a precreated file encoded three slots. All four staging
and pipeline combinations bypassed buffering for this extension.

`python3 tests/integration/shorafs-create.py BIN_DIRECTORY --dispatch`
times CREATE, WRITE and RELEASE plus a separate 256-file tar tree over
libfuse pipes. Omit `--dispatch` for mounted extraction, directory sync,
daemon loss and cold readback. Both accept `--stage` and `--pipeline-writes`.
