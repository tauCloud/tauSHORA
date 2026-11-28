# RFC 0014: Disposable block-record cache

Status: implemented experiment. This extends the native-array and multi-group
`BlockVolume` paths from RFCs 0006 and 0013. It does not change HDD media formats.

## Authority and completion

The optional cache stores copies of 4096-byte records that have already reached
the native HDD durability boundary. An append protects partial-stripe tails in
HDD conventional metadata, seals complete stripes to sequential data zones, and
publishes its mapping before `BlockVolume` updates its map and fills the cache.
Successful block writes retain that HDD requirement. Flush and FUA never depend
on a cache barrier. There is no dirty cache state, cache replay or write-back
acknowledgment mode.

Ordinary reads consult the HDD-derived map first. Unwritten and discarded blocks
return zeros without consulting cache slots. Other reads may use a verified
cache copy; a miss reads and verifies the HDD record and refills the slot.
Scrub and GC continue to validate HDD source records directly, so a cache hit
cannot hide a protection failure from scrub. GC copies are durable before a
victim reset. Cache eviction only removes copies whose required HDD durability
has already been achieved.

`set_cache` is serialized with block I/O. Attaching any cache, including the same
object, generates a new random attachment UUID. Old cache contents are cold;
there is no startup scan or acceptance of earlier attachments. Detach needs no
drain. Opening a block volume still reconstructs all authority from HDD before
any cache is attached. A lost or unopenable cache cannot prevent daemon startup.
A cache read/write I/O error disables that cache instance and falls back to HDD;
cache allocation failure also cannot fail an already durable HDD write. A
simulated whole-system `PowerCut` still propagates to the fault harness.

This is disposable read acceleration with write-through population. It does not
add small-write coalescing or change the existing HDD tail sealing algorithm.
The older checkpoint-only `Engine` cache/destage demo remains a separate path.

## Cache format v1

The byte-oriented device has two 4096-byte role labels followed by fixed
8192-byte slots. Each label is a framed, CRC32C-protected encoding of:

- `tauSHORA-disposable-cache`, version 1;
- backing device identity;
- slot count, which must exactly match the device size.

At least one valid label is required. Opening never repairs labels. Initializing
an existing `Device` requires exclusive writer ownership and verifies that its
entire declared size is zero before any label write. Labels are individually
flushed and read back. The CLI only creates new exclusive regular files; it
never reformats a named existing file or an HDD member.

Each slot contains a 4096-byte framed key page and a 4096-byte data page. The key
contains `tauSHORA-cache-record`, version 1, owner identity, attachment UUID,
logical block address, record version and expected data CRC32C. A native owner
uses the persistent random Store incarnation and volume name; a pool owner uses
pool and volume UUIDs. The expected data checksum comes from the HDD record
validated during recovery or from the durable append, not from the cache.

FNV-1a-64 of the encoded key chooses a slot. Key comparison and data CRC32C must
both match before returning a hit. Empty, foreign, stale, colliding, corrupt or
torn slots miss. The payload is issued before its key, with no cache flush for
user durability. Arbitrary loss, tearing or persistence reordering can discard
the copy without changing HDD authority. CRC32C detects accidental corruption;
it is not an authentication mechanism against adversarial media modification.

The cache has constant-size RAM metadata independent of slot count. It reads at
most one 8192-byte slot per lookup and writes at most one slot per population.
Creation uses a 1 MiB scan buffer. Shared owners serialize operations on the cache
mutex; direct mapping can suffer collisions. No claim of production latency,
cache-hit rate or sustainable write-throughput improvement follows from this
bounded cache design. The separate block map still has its existing 4 GiB limit
and recovery scan; scalable paged maps remain required.

## External file adapter and VM frontend

A `FileDevice` provides regular-file identity, exact-size validation, exclusive
creation, writer locking and fork-write fencing. The cache can live on a separate
mounted SSD filesystem, but the current acceptance uses disposable VM files.
Raw SSD/Optane block adapters and physical power-loss qualification remain open.

```sh
taushora cache-file-create /scratch/record-cache 4096
# Adds a disposable cache only to the conventional export:
taushora_ublk_lab --disposable-vm 30 --cache-file /scratch/record-cache \
  --pool-block metadata a0 a1 --group b0 b1
```

The same prefix supports `--block`, `--xfs`, `--pool-xfs` and their existing
read-only forms. A paired mode caches only the conventional metadata volume.
The HDD backend acquires ownership before the optional cache is opened. Selecting
an HDD member as cache therefore cannot steal its writer ownership or write cache
labels to it. A failed open logs `optional cache disabled` and continues. Runtime
loss is recorded in cache statistics. Clean shutdown emits hits, misses, writes,
corruption, errors and enabled state; daemon kill deliberately has no final stats.

`tests/integration/block-cache-ublk.py` exercises direct I/O in a designated QEMU
VM. It uses a one-slot cache, corrupts its payload, truncates the attached cache,
writes and discards after loss, removes it for restart, kills the daemon, replaces
the cache, rejects a foreign member role, and scrubs HDD state. Native-array and
paired pool exports are tested separately for mirror, RAID5 and RAID6. Pool
recovery also removes the maximum allowed members independently in both groups.
These are process/cache-file fault tests, not hardware power-cut qualification.

The ordinary-filesystem harness also accepts `cache` as its fifth argument. It
creates an eight-slot cache, performs overwrite/fsync and trim, kills the daemon,
removes the complete cache file before restart, then checks the filesystem,
collects translated segments and verifies final hashes. See the completed
[validation evidence](../vm-validation.md) for both VM kernels, all six ordinary
filesystem/cache-loss combinations, sanitizer coverage and remaining gates.
