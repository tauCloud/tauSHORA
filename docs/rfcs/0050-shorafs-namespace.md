# RFC 0050 · On-demand shoraFS namespace

Proposed. Use filesystem version **6** on a new native format. Context
5 already denotes bound Format 3. Refuse old readers and log binding.
The [measurements](../shorafs-scale.md) show two full startup traversals
and 2.24 GiB retained at ten million short names. The goal is to open
after bounded replay and root checks, with no per-inode RAM requirement.

## One committed index

Keep the exclusive lease, serialized edits and deferred
[paged index](../../include/tau/shora/meta/paged_index.hpp) at
`fs/<volume>`. Use the [0041](0041-shorafs-format3.md) paired slots
for extents and proofs. Store namespace B+ tree nodes in **aligned
groups of 64 keys**, one radix leaf each. Add a checked whole-leaf
read under the index lock. Decoding 64 individual keys can cost 64
descents. Use 64 header bytes and 1,984 body bytes, little endian,
with a checked offset directory, canonical padding and no overflow keys.

* **I**, keyed by u64 inode, stores parent, exact name, type, size,
  allocated bytes, content version, attributes and extent root. Keep
  root 1 in the context. Allocate monotonically from next inode and
  fail before wrap. No chain links or predecessor edits.
* **N**, ordered by (parent u64, unsigned name bytes), stores inode
  and type. Use exact byte comparison including length, no normalization.
  Look up the parent, descend N, then cross-check I. An absent key in
  a verified interval is a miss. A missing referenced page or disagreement
  is an error. A cached negative result expires when the root changes.
  For getattr use I directly. A directory is empty if its
  lower bound has a different parent or is past the end.
* Internal entries store inclusive high key, u32 block, u32 subtree
  count and u32 child CRC. Bind each node to tree, level, logical block,
  birth transaction and contents. Check CRC from the parent or context,
  order, counts, interval, offsets, legal tags, IDs and name lengths on
  descent. Require at least two children per non-root internal node,
  split and redistribute by bytes, merge on underflow and collapse
  unary roots. Cap height at 32 and check counts before addition.
* The framed context includes identity, transaction, next inode, roots,
  allocation and retirement state, orphan and history roots, live counts
  and the root attributes. Store zone totals in a paged table updated
  with mappings. Load only the paths needed for admission or collection.

A simpler alternative keeps the current authoritative chain and builds
two compact sorted arrays on open. It saves the decoded file and string
objects. Even just an eight-byte ID and four-byte slot cost 120 MB for
ten million files, before names. It still reads every inode, must verify
hash collisions and needs a mutable overlay or rebuild. The existing
[bounded reader](../shorafs-bounded.md) also needs 1,221 full name passes
at that size. Neither meets the open-time goal.

## Recovery and reuse

Today [recover](../../src/meta/paged_index.cpp) visits even the leaves
to reconstruct the physical page bitmap. Give each embedded native
index two fixed bitmap banks outside its arena. At checkpoint write and
verify the inactive bank for the captured root, including new pages and
excluding pages retired by that capture. Bind bank address, size, count,
epoch, identity and checksum to that same certified root. Never overwrite
the selected bank before its successor is durable. At most 2 MiB per
bank at the current page limit. Check bounds, padding, popcount, root
bit and CoW reserve on open. Replay complete journal deltas against that
base. The overlay still owns no physical pages until capture. Refuse
bad banks or journal loss. Offline rebuild requires a full validated
walk. This change is needed for the checksum index too.

Within the filesystem use fixed-address allocation pages, one bit per
logical slot, with summaries for free slots and entirely free groups.
Exclude the allocator's own reserved range. Descend a checked summary,
verify the chosen bit and change both in the edit. A namespace block
owns 32 adjacent slots. Clear their keys on reclamation so that empty
radix branches disappear at checkpoint. Reserve headroom for splits,
allocator edits, orphan cleanup and one reclaim step. Never allocate
from a damaged path.

[Publication](../../src/fs/format.cpp) remains one change set and context.
Preflight dirty paths, journal, CoW and space before data submission.
A single append uses the indexed write. Multiple pieces flush before
one index apply. Include both sides of exchange, parent timestamps,
victim, allocation, accounting and undo in the same edit. Install RAM
changes only on success. Keep the existing sync, poison and recovery
rules. For work wider than one batch, stage unreachable objects under
a durable build descriptor in bounded transactions, sync, then switch
roots and detach the descriptor atomically. Resume discard of interrupted
builds after recovery. Refuse an oversized final switch before changing
visibility. No scratch file or unflushed append is a recovery source.

## Handles and history

Path-copy N to fresh logical blocks. A directory handle pins its root
and transaction, parent for `..` and first rank and count for the parent
range. Cookies count complete records including dot entries. Seek by
subtree counts, then walk with a bounded path stack. Never follow a
mutable sibling link. Store exact old names, types and IDs in leaves.
No old inode is needed for plain readdir. Return only complete entries
and resume after the last one delivered. New handles see the new root.
Initially disable readdirplus. A snapshot-only entry cannot grant a
live lookup reference.
Charge each handle against a fixed pool and refuse excess opens.

Queue **only replaced blocks**, with retirement transaction, in the
publishing edit. Shared subtrees remain live. Free a queued block only
when no older view can reach it. Using the oldest pinned transaction
as a conservative floor can exhaust disk space. Fail edits before
publication in that case. Pins vanish on crash. Drain in bounded,
restartable edits. I may update logical blocks directly. Native CoW
protects the previous physical root until certification. Cache keys
include index identity, tree, block and expected CRC, with transaction
invalidation on logical reuse. Copy out results before eviction.

Keep one named link per inode. Reject hard links. Check source and
destination, type, empty victim and both proposed parent chains under
the guard. Reject self moves, cycles or a missing/non-directory ancestor.
Bound traversal by the live count with constant memory. An open, lookup
or in-flight reference holds the ID, never a borrowed cache entry.
Budget the reference table and reserve space before replying to FUSE.
Unlink or replacement removes N immediately. If referenced, set parent
zero, add the ID to the orphan tree and keep all data charged until
last close and forget. Recover by draining that tree incrementally on
writable mounts. A removed directory view retains its original cookies.
Clean data pins affect eviction only. Preserve them across moves, retire
on content change or final reclaim. Dirty data and in-flight reads keep
their existing reservations and reset exclusion.

Keep [0049](0049-shorafs-version-history.md) cuts, next-inode watermarks,
first displacement, holes, missing ranges and frozen keep manifests.
Page points, manifests, before-images by (inode, death), and covering
undo intervals by inode, aligned block and death in the same index.
Save changed parents and the last visible image before orphaning.
Resolve the first covering death after the cut even when missing.
For a historical listing initially stream I and before-images merged by
ID, applying the watermark and hiding orphans. For byte-ordered output
retain one sorted window and rescan above its last key. Stream reports too.
Do not reconstruct the namespace in RAM. Expiration, release and pruning
must preserve all remaining selections. Charge kept data once. Old
directory handles do not protect history payload.

## Checks and costs

Fast open trusts **certified summaries produced by a correct writer**
within the [durability fault model](../durability.md). Validate every
traversed reference, allocation and owner before use, including AVL
bounds, proofs, generation and padded range below WP. Check data on
read. Stop mutation on inconsistent metadata. Latent damage off path
can now surface after open. A cache hit cannot establish media health.
Keep a separate exhaustive checker and strict all-copy scrub. Walk both
directions of I and N, all parent chains, orphans, builds, retired blocks,
history and free maps. Reconcile counts, unique slot and physical ownership
in bounded bitmap windows, and verify payloads. Before **every** zone
reset independently stream live, orphan and kept owners, verify zero
claims and no pending readers, then retain the existing durable release
ordering. Restart on a changed transaction. Never reset from totals alone.

Let D be pages per native path, H the maximum namespace height, A the
allocator height, L the number of ancestors and E the affected extent
count. Bounds below count cold logical page paths before replica retries,
one descent per whole node. Allocation-bit probes can add A paths per
object. With M members allow M attempts per page.

| Operation | Cold work before commit |
|---|---|
| Open | Selected bitmap banks, bounded journal replay and fixed root set, plus native zone recovery |
| Stat / lookup | H / 3H node reads including parent, fewer for root |
| Open directory / read k entries | 3H / at most (k + 1)H reads including arbitrary reseeks |
| Create | 2H reads for parent and absence, two I and one N updates |
| Rename or exchange | Two lookups and emptiness up to 7H, two parent walks up to 2LH, four I and four N updates |
| Unlink | Lookup and emptiness up to 4H, one N and two I updates, possible orphan insertion and displaced data |
| Read / retire | Up to 46 AVL nodes to a mapping and 11 proofs, up to 8 MiB data per extent. Retirement can visit all E mappings and their proofs |

Per update allow 2H reads (path and sibling), 3H + 1 replacements
and 2H retirements. Add A summary/bitmap reads and writes per allocation
or free, plus the retirement queue append. Each changed logical leaf can
cost D native CoW pages. A checkpoint of P dirty radix pages adds P
writes and verification reads per member, the inactive bank and the
native journal and certificate barriers. A foreground edit can force
the whole overlay out. Enforce 65,536 keys per batch and the 32 KiB
context limit. Include orphan and before-image tree edits at the same
path cost. History selection and GC can require a full pass over all
records per displaced interval. A historical lookup may visit all IDs
per component. No constant latency guarantee follows.

**Estimate for ten million empty nine-byte names.** Budget 88 + name
bytes per I entry and 20 + name per N entry including offsets. Internal
entries use 20 bytes for I and 23 + name for N. At roughly 70%
occupancy take 14 and 47 leaf records, fanout 69 and 43. Both trees
have five levels and together need about 943,000 logical leaves of
the native radix. At 24 slots per configured page provision at least
1.26 million pages per member (about 4.8 GiB) before other trees and
reserves. D = 5. Cold stat and non-root positive lookup cost up to 25
and 75 page reads before allocation checks. With parent, allocator and
all internal nodes hot, only one and two leaf reads remain. Uniform
random probes can also miss on internal pages. The selected native
bitmap costs about 154 KiB plus framing. Two namespace root descents
add at most 40 KiB. A full N scan still reads about 0.83 GiB of leaves.

Example RAM caps total 64 MiB. Allow 32 MiB for decoded namespace and
allocator pages (about 3.6 MiB for the slot bits), 16 MiB for the native
metadata cache, 8 MiB for handles and 8 MiB for edit scratch. Include
keys, pins and allocator overhead in those caps.
Add about 154 KiB for this physical bitmap. Budget native dirty overlay,
capture, replay, zone state, I/O and file caches separately. Bound edits
or refuse admission before exceeding a pool. Whole-list library results
remain caller-sized. These are design estimates, not implementation
measurements.
