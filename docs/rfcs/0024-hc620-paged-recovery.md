# RFC 0024 · HC620 capacity and bounded recovery

This executable S1.5-D design experiment predates the v9 writer.
See [RFC 0042](0042-native-map-pages.md) for the implemented format,
full-table recovery costs and remaining limits. The simulator's figures
below are design estimates.

## Address space and publication

Use 51,632 sequential zones per member, 256 MiB per zone, 4 KiB sectors,
64 KiB stripe units, four members and four reserved bands per member in
this profile. The logical zone count is 51,628. RAID0, RAID10, RAID5 and
RAID6 provide respectively 4, 2, 3 and 2 data units per stripe. A member
contributes 4,096 units per zone.

Keep the certified root small. Each of 820 pages has a 64-byte header and
63 64-byte rows. A row has four band numbers, generation, durable WP in
member sectors, copy cursor and owner. The root holds a directory of page
references (slot, generation, checksum), per-job type and epoch, immutable
geometry, allocation summaries, and at most 128 open or recovering zone
IDs. Limit this profile to one maintenance or replacement job. Completed
rows carry the job generation. A cursor can only follow verified, flushed
output. Reserve old and new copies through certificate publication. An
incomplete copy is unreachable. Reuse requires a certified free generation.
All full/empty transitions and job progress update the same root as
placement. Reject exhausted reserves before modifying any zone.

[The prototype](../../benchmarks/hc620/fullscale.py) simulates a cut between
page writes and root selection, then a certified restart and a full scan of
all rows. It models page CRC with zlib, immutable images and atomic root
selection. The production format would use CRC32C, incarnation and
membership checks, per-replica validation and the existing certificate
protocol. The Python dictionaries model media. Their heap usage is
excluded from the proposed implementation budget.

## Capacity and memory

Run `python3 benchmarks/hc620/fullscale.py` to reproduce. A four-member
checksum entry covers one stripe. With 64 entries or children per 4 KiB
page, checksums take 13,111.88 MiB per replica. Reserve 256 MiB for
checkpoint slots and partial tails, two 64 MiB journal segments, two zone
tables and 16,384 COW pages. The native total rounds up to 13,567 MiB
per member before optional indexes. The CMR prefix is 134,144 MiB.

| Layout | Native TiB | Dense 4 KiB map per replica, GiB |
|---|---:|---:|
| RAID0 | 50.418 | 819.49 |
| RAID10 | 25.209 | 409.75 |
| RAID5 | 37.813 | 614.62 |
| RAID6 | 25.209 | 409.75 |

Reject a full-volume translated map even with multiple arenas. A single
v8 arena also has a 2^24 page limit. Admit smaller translated volumes
against the total worst-case map size, including holes becoming populated,
tree paths, arena bitmaps and replacement reserves. Larger translations
need a separately specified extents or protected SMR metadata format.
A missing SSD must never prevent assembly.

One array shares a 16,384-page dirty budget across *all* indexes including
checksums, with 5 KiB per node including lookup overhead. Reserve another
80 MiB for in-flight capture or staging. Charge before staging and force
publication or throttle when the combined limit would be exceeded.
The 128 MiB clean index pool includes allocation summaries. Cache 32
zone pages and 64 KiB of directory state, 32 MiB of active tails,
1 GiB for stripes, 256 MiB each for reads and writes, 64 MiB for file
data, 64 MiB for replay and 32 MiB for scratch. Total pool budget is
2,016.19 MiB. Enforce quotas on allocated bytes including descriptors
and history. This is a proposed pool limit, separate from process RSS,
kernel and filesystem memory and the simulator's host memory.

## Recovery and timer

Read the root directory, the bounded log and only active paths before
serving requests. Inactive zone and index pages are verified on demand.
Persist allocator summaries in the same transaction, retain a generation
fence for old pages and scrub the complete reachable graph in the
background. Never infer a free slot from a missing page. Quarantine WP
ahead of the durable frontier until a verified relocation finishes.
A WP behind acknowledged data requires redundancy repair or refusal.

The measured simulator probe reads 128 active pages. The healthy single
copy budget for the directory, one replay segment and these pages is
64.5625 MiB. At an assumed 150 MiB/s plus 130 seeks at 12 ms this costs
about 1.99 s. Four complete retries cost up to four times those bytes.
These are I/O estimates. Device enumeration, REPORT ZONES, tail reads
(up to 32 MiB), degraded repair and OS timeouts are separate. No finite
wall-clock guarantee applies to a failed device.

Keep the 5 s commit policy and the existing hard bounds. Defer the
additional 30 s checkpoint timer. [The measured v8 reopen](../hc620-checkpoints.md)
increased from 42.79 to 111.37 s with more frequent publication. v8
walks every reachable index page. A periodic checkpoint alone cannot
bound that work. Revisit with equal dirty bytes, journal scans and
repeated cold restart times on a paged allocator.

## Transition

v8 readers must reject the new magic and version. Until a v9 allocator,
replica repair and cut tests exist, keep v8 limits. Migrate offline to
a distinct, empty destination. Freeze writers, flush, scrub, export the
volume identities, data and durable WPs, recreate and copy in stripe
order, then scrub, compare and reopen without cache before switching.
Keep the v8 source intact for rollback. Never reinterpret a v8 payload
in place or resume an old maintenance epoch on a different array.
