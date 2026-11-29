# RFC 0016: Protected HDD paged index

Status: implemented metadata primitive. The initial standalone source snapshot
is extended by [RFC 0017](0017-native-owned-paged-block-maps.md), which embeds it
in native checkpoints for version-2 block volumes. Native checksum tables and
legacy block mappings retain their previous limits; recovery still scans metadata
and retained records. This is an
experimental format, not an upgrade of an existing array's on-disk format.
Unreleased source snapshots do not promise index-format migration compatibility.

## Ownership and layout

In standalone mode, `PagedIndex` exclusively owns an independent `Store` and its
auxiliary conventional HDD area. Embedded mode borrows a native-owned arena and
publisher as described in RFC 0017. It maps unsigned keys below a persisted exclusive limit to fixed
32-byte values. A missing key differs from a present all-zero value. The
checkpoint contains the format/version, Store incarnation and membership epoch,
key limit, arena size,
entry count, tree height and root reference. No external cache, local configuration
or clean-shutdown record is needed to reopen it.

The arena uses 4096-byte immutable pages. A radix-64 tree consumes six key bits
per level; a leaf contains 64 values. At most eleven pages are needed for a
lookup in the supported 64-bit key domain. The exclusive limit is at most
`UINT64_MAX`, so key `UINT64_MAX` itself cannot be represented. Each internal
page contains 64 references plus a presence bitmap. Each reference binds the
physical arena slot, creation generation and checksum of the complete padded
page. Framed page contents bind the Store incarnation, slot, generation, tree
level and logical prefix. Child generations cannot exceed their parent generation.
Absent references and values have canonical representations.

Page bytes are fully replicated on all metadata members, including RAID5/RAID6
arrays; only the Store checkpoint uses its existing erasure coding. A normal
read can use any valid replica. Strict scrub bypasses the page cache and checks
every member; a missing or damaged replica is not silently reported as healthy.
The CRC scheme detects accidental corruption; it is not cryptographic protection
against a malicious member able to rewrite the entire authority chain.

Formatting requires an empty writable Store and scans the entire auxiliary area
on every member for zeroes before writing the initial root. It does not silently
adopt existing metadata outside the selected arena. The arena cannot share a
Store with native tail records in this standalone version.

## Atomic mutation and reclamation

One call accepts 1–64 distinct mutations. Input is range checked and sorted before
planning the changed tree paths. Unchanged subtrees retain their old references;
empty subtrees disappear. Planning reserves fresh page slots and builds all new
pages before issuing any writes. Invalid input, allocation failure, and an
insufficient COW reserve leave the old root unchanged and the writer usable.
A no-op batch publishes nothing.

The commit order is:

1. Write each new page to every member, flush those members, and verify exact
   readback from every member. Children precede parents.
2. Publish the new root and count through the existing Store transaction protocol.
3. Only after Store acknowledges publication, release retired slots for reuse.

Old reachable pages are never overwritten while the old root may be authoritative.
The Store publishes certificates to every member before acknowledgment, so every
allowed surviving member set can recover the acknowledged root. A crash during
publication can expose the old or new complete batch; it cannot expose half a
batch. Any exception after persistence begins fences the index for reads and
writes until reassembly, including an ambiguous final certificate write.

Reopening traverses only the selected root, checks paths, rejects duplicate page
references and verifies the entry count. It reconstructs the allocation bitmap
from reachable pages, making unpublished orphan pages reusable. It does not
trust an allocation hint or resurrect pages from an older root. Repeated
post-crash page reuse is part of the fault tests.

A committed tree retains at least `height + 1` spare pages for a single changed
path. Larger batches can require more space and are rejected atomically if their
whole COW plan cannot fit. This reserve does not promise that every insertion or
64-key batch will fit. The arena size is fixed at format time.

## Resource bounds and remaining costs

The page LRU is configurable from 1 to 4096 pages. The arena has at most 2^24
pages (64 GiB); its allocator bitmap uses at most 2 MiB. Allocation skips full
bitmap words and never creates a full logical-address map. The COW plan holds
at most 64 paths of eleven pages plus bounded traversal state. Page node objects
contain both possible payload representations, so cache RAM is larger than just
the on-disk payload of a leaf or branch; the API's page count is not an RSS limit.

A lookup needs at most eleven page loads; invalid/missing replicas can multiply
physical read attempts by the member count. A mutation writes at most one fresh
page per affected path node plus Store publication. Each page is flushed and
verified before proceeding. These bounds do not constitute a latency guarantee
or efficient batching claim. Opening and scrub still traverse the complete
reachable metadata tree; format scans the auxiliary area. The allocator and
recovery bitmap scale with provisioned arena pages, not logical key range.

The mutex serializes reads, cache mutations, commits and scrub. A concurrent
lookup cannot observe a partially published transaction. There is no asynchronous
or incremental scrub API for this primitive yet. Stats expose page attempts,
cache hits, page writes, resident page count, allocation bitmap bytes and live
pages; they exclude Store checkpoint and format I/O.

## Native consumer integration

[RFC 0017](0017-native-owned-paged-block-maps.md) implements native-owned arenas,
one native checkpoint publisher, block-map sequence context and bounded recovery
overlays. The updated index format binds an index UUID and arena offset as well
as the Store incarnation. Native member reconstruction verifies/copies reachable
index pages before publishing their new membership epoch. The original standalone
member-epoch fence remains in place until that explicit reconstruction completes.
Native checksum tables are not converted by this integration.

## Validation

The focused suite covers all three layouts, sparse keys near the domain limit,
zero versus absent values, member-replacement write fencing, one-page cold-cache
bounds, deterministic random
histories, concurrent reads during publication, invalid input and zero-write
ENOSPC rejection, repeated allocation wraparound, empty-root recovery, corrupt
replica fallback/strict scrub, and independent-process FileDevice recovery.

For a mixed put/delete batch and deletion of the entire tree, it injects
crash-before, crash-after, torn, dropped and I/O-error faults at every write/flush
boundary. It reopens durable bytes with every supported member-loss set, checks
whole-batch old/new visibility, prohibits degraded writes, repairs incomplete
Store publication, then performs more mutations and another restart. See the
implementation guide for the recorded source snapshot, counts and sanitizer runs.
