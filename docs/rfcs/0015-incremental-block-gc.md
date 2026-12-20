# RFC 0015: Incremental block reclamation and deferred VM writes

Status: implemented experiment. HDD record/header formats remain unchanged.

## Bounded work and space ownership

`BlockVolume` now maintains a live-record count per backing zone. Counts are
reconstructed from the HDD-derived latest-version map at open and updated only
after durable appends. Victim selection inspects zone counts, not the complete
logical-block map. A victim must contain stale records and have enough free
record slots outside itself to copy every remaining live record.

`start_gc` selects or joins a victim. `step_gc(max_scan, max_copy)` scans at most
the requested number of map entries and copies at most the requested number of
live records, releasing the volume lock when the call returns. Defaults are
256 entries and one 4096-byte logical record; maxima are 4096 entries and 32
records. Counts of scanned entries, copied records, zone finishes and reclamation
are returned to callers. A pending full-zone finish uses a separate quantum;
a zero-live victim reset also uses a separate quantum without record copying.

Each copy reads and verifies the current HDD source directly, durably appends a
new version, and then changes the map/live counts. External cache data cannot
supply GC authority. The victim is excluded from all foreground destinations
until retirement or cancellation. This prevents a foreground write from adding
a live entry behind the GC scan cursor. A foreground overwrite/discard of a
victim record decreases the remaining copy obligation; copying can never restore
an older version over that overwrite.

Foreground allocation reserves both an empty zone, when available, and all
remaining victim copies. It may use other free space while GC is active. If
recovery or cancellation loses the cursor after the last empty zone has already
been consumed, foreground allocation first reconstructs a victim from counts.
It cannot spend the remaining copy reserve as ordinary free space. The initial
implementation of this change exposed this boundary in the existing maximum-
occupancy regression; the final allocator handles it explicitly.

GC progress is encoded by the already durable copied record versions. Its scan
cursor is a volatile optimization, not recovery authority. Opening the volume
reconstructs the map and counts without a cursor, then selects a new eligible
victim when reclamation is needed. `cancel_gc` drops the cursor and reservation;
it leaves all durable copies and source records intact. It is not a persistent
administrative pause. Member/cross-group maintenance has its own existing durable
job protocol.

## Foreground API

`try_write` and `try_discard` validate and reserve space for the entire logical
request before appending its first user record. A false result means the caller
must retain the request, drive bounded GC steps and retry; no part of that logical
request was appended. It may have settled one full zone or selected a victim.
Errors after a native mutation still poison the view until reassembly, as before.
Discard preflight counts only blocks requiring new tombstones.

The synchronous `write`, `discard` and `gc` convenience methods drive these
quanta and release the volume mutex between them. A request's input must remain
valid until that synchronous call returns. A deferred retry must use the original
request data. Every successful mutation and every copied record retains the
existing HDD durability requirement. Flush does not need to finish GC because
both source and any published replacement record are already durable.

## VM queue scheduling

The conventional backend uses the nonblocking mutation API. When space is short,
it retains the ublk request and executes one GC quantum per queue pass. It checks
for new kernel requests between passes, using a short wait after GC work. Reads
of disjoint ranges may complete while the original write is retained. Later mutations wait behind a deferred mutation so small writes cannot starve
an earlier larger reservation. An overlapping read also waits; a flush waits behind
all earlier retained requests in observed fetch order. Requests after that flush
cannot bypass it. This does not claim a kernel replay/identity protocol or order
requests across independent exported devices.

The standalone ublk queue keeps advancing an active victim after foreground
admission resumes. It also observes a victim opened by a volatile batch
falling back to individual appends. Each queue poll scans at most 4,096 keys
and moves at most eight records. After reset it stops until allocation starts
another collection. The pool queue retains its deferred-request policy and
256-key, one-record budget. The blocking write API and explicit step budgets
are unchanged.

The scheduling helper is shared by the actual worker and a deterministic test
that retains a write, permits a disjoint read, holds an overlapping read and
flush, resumes them in order, and fails every owned request during shutdown.
A shutdown bypasses readiness and conflict gates and completes retained requests
with EIO before asking Linux to stop/delete the device. A GC error fences the
block backend (and the paired pool session where present) so pending requests
fail rather than waiting indefinitely for a failed job.

Clean backend destruction reports GC steps, record copies, reclaimed zones and
deferral attempts. These are operational counters, not physical-byte or latency
measurements. The existing native/pool background jobs remain independently
scheduled; in paired exports the block queue can reclaim its metadata volume
while the zoned worker drives the shared pool job.

## Scope of the budget

Zone-count inspection is bounded by the current 1024-zone geometry. Logical map
scanning and record copying are bounded per GC step. No zone-sized live-data
buffer or full-map scan is performed by a step. The map itself is still an
in-memory vector with the existing capacity limit and full recovery scan;
persistent paged mappings remain required.

Native append/finish/reset can still perform checkpoint work and reclaim or
repair underlying physical bands. A divergent physical write pointer can require
a native remap. This RFC therefore does not establish a universal bound on total
member I/O or worst-case latency, nor does it make a single native commit
asynchronous. Healthy-data I/O is instrumented in the sparse-GC test; abnormal
native remap, metadata traffic and hardware stalls require their own bounds.

The pressure oracle covers maximum admitted occupancy, partial-GC restart,
cancellation, cache-independent data, both sector sizes, all three layouts and
maximum member loss. Existing write/discard/GC fault matrices still inject every
persistence event, restore only durable media, repair checkpoint redundancy and
continue writing. The VM harness `incremental-gc-ublk.py` exercises saturated
native-array and cross-group pool translations with concurrent direct readers,
flush, full restart hashes, an owned writer during shutdown and strict scrub.
A completed log is required before claiming any particular VM/layout passed.
