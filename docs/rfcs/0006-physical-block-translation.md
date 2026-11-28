# RFC 0006: bounded conventional translation over native data zones

Status: implemented, fault-tested and exercised with ext4/XFS in the disposable VM.
This RFC describes experimental on-disk format version 1.
[RFC 0017](0017-native-owned-paged-block-maps.md) adds opt-in version-2 paged HDD
maps while preserving the record encoding and the older format. It uses native schema 3 without changing that schema.

`BlockVolume` shares a NativeArray handle and exclusively leases its named native
volume, which must be empty when formatted. [RFC 0008](0008-shared-native-and-block-exports.md)
describes ownership and paired exports. It presents 4096-byte conventional blocks and accepts random writes,
reads, discard, zeroing, flush and explicit collection. No external cache is
needed. All data and map-reconstruction information reside in protected native
data zones, including partial-stripe records on the members' conventional region.

The first native zone contains one framed format header binding volume name,
logical capacity, physical sector size, record size and native zone geometry.
It is finished after publication and never reclaimed. At least three further
zones form a sequential segment ring. Each fixed-size record contains one native
sector of framed metadata followed by 4096 data bytes. Metadata includes a
monotonic sequence, logical block address, discard flag and data CRC32C. A discard
record has a zero payload. Native redundancy and generation isolation protect
both metadata and data. Records never cross a logical native zone boundary.

Writes batch up to 128 KiB of application data into native append transactions.
Every completed append has native full-stripe/tail durability before its entries
become visible in the in-memory map. Requests crossing segments may publish a
prefix on failure; no whole-request atomicity is promised. Acknowledged requests
survive restart and the RAID layout's permitted member loss. An uncertain mutation
poisons the handle; continuing writes requires reassembly. Degraded reads are
supported; writes currently require all members.

Recovery scans native committed pointers in bounded batches and rebuilds a
direct map, selecting each logical address's highest sequence. Unknown or malformed
records fail closed. There is no authoritative sidecar or cache. Mapping RAM is
bounded by an explicit maximum of 1,048,576 logical blocks (4 GiB); this is not
yet a scalable paged map. Recovery time grows with retained log data. A volume's
native extent count and geometry must match its immutable header; live translated
volume growth is not implemented.

Admission reserves one entire data zone and limits advertised block count to half
the remaining record slots. Tombstones count as live entries, so the bound also
holds after every logical address has been discarded. A repeated discard of an
unwritten/already-discarded block needs no new record. Allocation consumes partial
segments first, retains an empty segment when possible, and runs GC when required.

GC selects a segment with obsolete records and enough free slots elsewhere to
copy its live entries. Copies receive new durable sequence numbers, including
tombstones. Only after every live entry has moved does GC reset the victim through
NativeArray. Interrupted copying leaves valid versions in either location; an
interrupted reset exposes the old or reset native generation. Reassembly discovers
the current versions and can collect again without a separately trusted progress
file. It can resume even when an interrupted copy consumed the last empty segment.
The original synchronous implementation has been replaced by the bounded scan/
copy quanta in [RFC 0015](0015-incremental-block-gc.md). Foreground allocation can
proceed outside the active victim while protecting its copy reserve. The VM
frontend retains deferred writes and serves disjoint reads between quanta. Strict
total native I/O and worst-case latency budgets remain work.

The `block-*` CLI uses member files. The VM-only ublk frontend's `--block` mode
exports a conventional 4096-byte device with discard/write-zeroes and durable
write semantics. Its marker and QEMU checks are the same as the native frontend.
Filesystem tests must put both data and metadata on that device. This does not
qualify physical HM-SMR drives or make the existing checkpoint-only Engine cache
and destage prototype part of this physical translation path.

Acceptance covers independent random-write/discard oracles, repeated recovery,
all permitted member-loss combinations during injected overwrite/discard/GC
failures, continued writes after interrupted collection, separate-process member
file tests, and ext4/XFS through the ordinary ublk export. See the implementation
and VM validation records for completed runs and remaining gates.
