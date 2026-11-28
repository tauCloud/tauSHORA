# RFC 0007: enrolled native members and verified per-zone rebuild

Status: implemented and fault-tested; VM foreground-I/O qualification is recorded
separately. This extends the experimental schema-3 native checkpoint with an
optional versioned rebuild annotation. Upgrade all laboratory executables before
using annotated maintenance; older binaries must not manage these jobs.

## Enrollment is not data promotion

Checkpoint membership and native data redundancy are distinct. Native replacement
first performs a short CMR membership transaction. The new checkpoint includes
the same native zone/volume mappings and an annotation naming replacement slots,
their persistent identities, the membership epoch, a zone-completion bitmap,
progress hints and pause state. Until the annotation has been completed, the
array explicitly reports that full redundancy has not been restored.

```mermaid
flowchart LR
    A[Original membership] --> B[CMR enrollment with pending rebuild annotation]
    B --> C[Foreground I/O plus bounded copy steps]
    C --> D[Verify zone data and tail replicas]
    D --> E[Durably promote that zone]
    E --> C
    E --> F[All zones complete: retire job and restore full failure budget]
```

Store maintenance supports a bounded (at most 4096-byte) payload suffix, pinned by
the proposed descriptor's payload/shard checksums. An intent contains the exact
suffix, so both sides of an interrupted enrollment are reconstructable. Readers
verify the proposed payload against those checksums before copying or publishing
it. A new annotation version fails closed. Unannotated maintenance retains its
existing format and behavior. The initial intent reaches retained members before
new destinations, preventing a torn first write from leaving an unclaimed,
nonempty replacement with no surviving identity record.

Normal foreground mutations are fenced during this bounded checkpoint handoff.
After enrollment, reads and writes resume on the current roster while physical
copying remains pending. For an incomplete zone, replacement targets are excluded
from ordinary stripe reconstruction and tail recovery. Surviving established
members supply that zone's authoritative data. Explicit verification reads may
inspect targets. A target becomes a normal read source for a zone only after all
its referenced shards and tail replicas have passed verification and a durable
zone-completion transaction has been published.

Additional failures during an incomplete rebuild may exceed the remaining source
redundancy. Enrollment never advertises that the original full failure budget has
already been restored. Completion restores the layout's advertised budget;
post-completion member-loss tests include the newly rebuilt data and tail copies.
Retired members supplied alongside current members remain quarantined as data
sources. A second replacement cannot start until the current job finishes.

## Copying, recovery and foreground changes

`step_rebuild` copies at most the requested payload-byte budget to one destination,
followed by persistence and readback. Its progress numbers are hints. Every step
uses current logical generation/band ownership, device write pointers and expected
shard checksums. A matching verified durable prefix can be adopted after a crash.
A divergent prefix is reset only after reconstructability without that destination
has been checked; its data is then copied again. Prefix checks, the source check
before reset, and final all-member stripe verification now run in separate bounded
quanta. Their cursors are volatile and are discarded on reopen. A reused physical
band is never reset merely because an old cursor mentioned it.

The scan is bound to the current logical zone, generation, physical band and
sealed-stripe count. A reset, remap or newly sealed stripe restarts it. A tail-only
write does not invalidate immutable full stripes; completion verifies the latest
tail replicas while holding the same mutex. No scan cursor is persisted as proof
of completion, and pending targets remain excluded from ordinary reads throughout
verification. After an interrupted scan, durable copied data is rechecked in
bounded quanta before it can be adopted.

Foreground operations and a rebuild step serialize through the native mutex.
Other zones can run between steps. A foreground reset changes generation and can
release/reuse the old band. A foreground append that encounters divergent member
pointers uses the existing verified whole-band remap before sealing new stripes.
Subsequent rebuilding revalidates the resulting current mapping; it does not apply
stale copy offsets to it. Tail updates already persist on all enrolled members.
The rebuild copies any remaining referenced tail records to destinations and
verifies every replica before promoting that zone.

Pending replacement bands are excluded from automatic physical finish processing,
so unrelated foreground writes cannot prematurely finish a half-copied target.
Recovery also reclaims unreferenced bands and closes interrupted physical opens
before copying, including on drives with only one open-zone slot. Background
recovery issues at most one such zone command per call before yielding.
Rebuilding reserves a second active-zone slot in addition to the existing remap
reserve. Finite geometries must have sufficient headroom before enrollment and
during subsequent zone admission. A paused rebuild retains this reservation.
Pool-map growth is currently rejected while the native job is active.

For stripe unit `U`, requested quantum `B >= U`, and `N` members, each call processes
at most `floor(B / U)` stripes in one data phase. Aggregate zoned data reads plus
writes are at most `(N + 2) * B`, independent of zone length. Copying includes
source reads, destination persistence and readback. At most `max(1, P)` physical
zone-management commands occur, where `P` is the number of replacement targets.
Instrumented device tests measure these bounds for long valid/corrupt prefixes,
both sector sizes and every supported laboratory layout.

This is not a strict **total-I/O or elapsed-time** budget. Zone completion can
add up to `(N + 3 * P) * R` conventional tail-record bytes, where `R` is the fixed
tail-slot size, and a bounded CMR checkpoint publication. Device zone reports
still enumerate the bounded physical geometry. Checkpoint serialization, slow
device commands, foreground whole-band remapping and block GC still need further
work for a foreground-latency guarantee. A replacement may have more physical zones than the original
member, up to the adapter limit of 65,536. Zone length, capacity, sector size and
open/active limits must match. Every zone on the candidate must be empty, and
its conventional metadata reservation must accommodate the existing logs and
indexes. The checkpoint retains the original physical zone count. Rebuild,
spare allocation, GC and subsequent growth use only that prefix after restart.
Older binaries which require exactly equal member counts cannot assemble a
roster containing an oversized replacement. Failed-target retargeting remains open.

## Control and export

The CLI exposes `native-replace`, `native-step`, `native-pause`, `native-resume`
and rebuild state in `native-inspect`. Pause is durable after metadata enrollment;
resume is idempotent after completion. Dropping a job is not a safe rollback once
membership has changed, so there is no native cancel operation yet.

`native-step` runs microsteps until the next durable checkpoint change (or one
enrollment step); a persisted pause returns without work. This keeps separate CLI
invocations from repeatedly losing the same read-only scan progress. A single CLI
invocation can therefore perform multiple data quanta. The background frontend
continues to call `step_rebuild` once per maintenance iteration, releasing the
native mutex between quanta. `checkpoint_sequence()` exposes the committed root
sequence for callers that need the same checkpoint-level behavior.

The VM-only ublk frontend advances jobs from its control thread while the request
worker continues serving I/O. Both zoned and conventional backends participate.
Starting a job with the current file-based CLI requires closing the export first;
there is not yet an in-daemon enrollment control endpoint. The core enrollment
API and short metadata fence are implemented, but uninterrupted CLI hot-replacement
remains a frontend integration gate. The VM tests mount with a paused enrolled
job, start fsync traffic, then resume the background copy.
Persisted pauses are respected. SIGUSR2 explicitly resumes a paused rebuild.
An uncertain background failure disables further maintenance and requires
reassembly; it is not reported as successful completion. The zoned export keeps
its initial conservative active-zone limit until the next export.

Tests cover initial intent writes, every annotated checkpoint handoff event,
physical-copy/tail/promotion cuts, pause/restart, malformed progress hints,
corrupt copied prefixes, foreground writes/reset/band reuse, absent old members,
two simultaneous RAID6 targets, stale reattachment, and post-completion losses.
Separate-process member-file tests exercise both native zoned and translated
conventional volumes. VM scripts exercise foreground filesystem fsync while the
background copy runs. See the validation record for completed runs.
