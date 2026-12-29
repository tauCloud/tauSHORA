# RFC 0009: Restartable native scrub and relocation jobs

Status: implemented experiment. Exact validation runs are listed in
[VM validation](../vm-validation.md).

## Persistent progress

Native checkpoints may carry a `tauSHORA-native-maintenance` version-3 suffix
containing the operation (`scrub` or `rebalance`), membership epoch, next logical
zone and pause flag. Scrub also saves the per-member repair rate, counts
and up to 64 findings with completed-zone progress. The entire suffix fits in 4 KiB. A maintenance suffix
and a member-rebuild suffix are mutually exclusive in the active state.
Decoding validates the kind, epoch, zone range and pause encoding.
Pool growth is rejected while a job is active. Member replacement instead
preempts maintenance after persisting its enrollment intent, so a failed member
cannot strand the array behind a maintenance job that cannot checkpoint.

The base native schema remains 3. A reader without this extension rejects an
active maintenance suffix rather than ignoring it. Checkpoints without an active
job retain the earlier encoding. A completed/cancelled job leaves no suffix. During member enrollment only, the
protected handoff appends a rebuild annotation after the old maintenance suffix.
That durable annotation supersedes the old job on reopen, including before the
new membership checkpoint is fully published. The next native checkpoint emits
only the rebuild suffix. Invalid or failed enrollment does not cancel maintenance.

Starting, pausing, cancelling and completing a zone use the existing protected
CMR checkpoint protocol. Completed-zone progress is durable. An unfinished zone
is scanned/copied again after reopening; no persisted copy cursor or physical
write pointer can authorize a mapping switch. Cancellation preserves completed
relocations and only drops remaining work.

## Bounded steps and foreground I/O

`step_maintenance(max_bytes)` processes at most `floor(max_bytes / stripe_unit)`
stripes in one copy or verification phase, or performs one cleanup command.
For a group of `N` members, zoned data reads plus writes are at most
`3 * N * max_bytes` per call: source reads, destination writes and readback during
copy. Verification reads require at most `N * max_bytes`. Closing a copied band
uses at most one command per member. The budget must fit at least one stripe
unit and is capped at 16 MiB.

These are zoned data-I/O bounds. Tail records, CMR scrub/publication, zone reports,
CPU work and foreground remapping retain their separate costs. This is not a
strict total-I/O or latency SLA. The array mutex is released between steps.
Native and translated-volume traffic can continue between them.

The volatile scan binds the current zone generation, physical band and number of
sealed stripes. Reset, remapping or additional sealed stripes invalidates it.
Tail-only updates need no data rescan: the latest tail replicas are checked at
zone completion. A pass checks each zone as it is reached, not an atomic snapshot
of the entire live array. Continuing writes to the selected zone can repeatedly
invalidate work; no starvation bound is claimed.

## Scrub

Scrub requires every mapped shard and referenced tail replica to verify. It does
not silently accept reconstructable corruption as healthy redundancy. The
existing synchronous read-only `scrub()` remains available; persistent jobs need
writable members to checkpoint progress. Before completing the last zone, a
scrub job also verifies each reachable page of every native-owned index on every
member, bypassing the read cache. Each step visits at most
`max(1, max_bytes / 4096)` pages of one tree. A changed root restarts that tree;
reopening resumes at the durable zone boundary. An invalidated scan drops its
tentative findings. Media errors accumulate in `maintenance_report()` while
independent checks continue. A failed publication still poisons the array.
Completion drops the suffix and retains the report in memory until the next
job or reassembly. Save the JSON printed by the completing command. It exits
nonzero for unresolved damage, an abandoned repair or incomplete coverage.

## Repairing sealed stripes

Repair uses the scrub cursor to qualify a whole band before reserving one
relocation spare. Clean bands and bands with any unrecoverable stripe stay
in place. For each copy step, reread the source against its write pointers
and protected checksums. Decode with bad shards absent, check the surviving
redundancy, and compare every regenerated physical shard with its stored CRC
before writing. A new unrecoverable error abandons scratch. Changes to the
source band, generation or sealed count invalidate the work as for relocation.

Write sequentially with the existing durable stripe writer and compare
readback on every member. Close the spare between quanta. A second stepped
pass requires every destination shard to verify without reconstruction.
Install the replacement and advance the cursor in one protected checkpoint.
The checkpoint's data barriers and page verification precede its certificate.
Until that checkpoint commits the old band retains durable ownership. A cut
leaves either the old mapping and an unfinished zone to rescan, or the new
mapping and a released old band. In either case only an unowned, unpinned
band can be reset. No copy cursor authorizes promotion after reopening.

Each repair copy step writes at most one stripe unit per member. A positive
rate in KiB/s charges that unit before each step, including the first after
reopening. There is no accumulated credit. A call before the deadline returns
without copying. The CLI waits outside the array locks and the mount skips
the step until due. Scan, readback and checkpoint traffic are outside the
rewrite rate. Zero selects a reporting scrub in the library.

## Repairing metadata

The job's first checkpoint replaces damaged checkpoint and committed
journal copies. Refresh damaged map pages even when their bytes have not
changed. Zone steps can publish a new tail reference. Each embedded index
step can stage one verified path and publish it before continuing the walk.
Persist the count of superseded copies with each change of root. A restart
rescans any unfinished tree. See [copy selection and crash ordering](../durability.md#repairing-metadata-copies).

## Read repair

A read records the member and stripe under a short queue lock. A failed
multi-stripe request counts once unless individual retries confirm more
failures. The [failure limit](../durability.md#media-damage) uses the last
eight distinct locations per member. Bits 16 through 25 of the protected
native feature word record the failing slots. Clearing a flag checkpoints
the change before returning.

The commit thread, inline `tick()` and ordinary mount worker offer one
step at a time. Admission uses nonblocking locks and skips a turn with
outstanding or waiting operations, staged writes, remaps or queued resets.
An operator job takes priority and can discard scratch. A read repair
borrows the scrub cursor with a 1 MiB scan budget and the same rewrite
pacing. Only the verified mapping is published. There is no job suffix
to resume after a cut. The old band follows the same release rule.

## Relocation and promotion

The `rebalance` operation currently relocates allocated bands **within one
redundancy group**. The separate [RFC 0010 pool API](0010-native-multi-group-pool.md)
adds explicit whole-zone movement between groups. Automatic cross-group balance
policy remains outstanding.

For each nonempty sealed band, the worker reserves an unowned physical band in
its volatile scan. Cleanup skips this scratch band while the scan is valid.
Each copied stripe is encoded from fully checked source shards, written, flushed
and read back on all members. A separate incremental phase rechecks all scratch
shards against the authoritative checksum map. Only then does one checkpoint
publish both the new physical mapping and completed-zone progress. Referenced
tail records stay in their existing protected log slots.

Before that publication, only the source mapping is authoritative. A crash loses
the volatile reservation, so the scratch band becomes an orphan and is reset
before reuse. After publication, the former source is an orphan. Neither path
reclaims the only committed copy. Finished logical zones keep their finish state
across promotion; normal reclamation completes any pending physical finish.

Foreground remapping takes priority over speculative copying. If it needs a
spare, it abandons the volatile maintenance scan and reclaims its scratch band.
This permits operation with the existing single spare-band reserve. Read/write
view leases continue to protect logical volume ownership; physical relocation
does not invalidate a translated volume's logical address map.

## CLI and VM frontend

```
shora native-job-start scrub|rebalance FILE...
shora native-job-start repair KIB_PER_SEC FILE...
shora native-job-step FILE...
shora native-job-pause FILE...
shora native-job-resume FILE...
shora native-job-cancel FILE...
```

Inspection reports the separate `maintenance` object. `native-job-step` keeps the
process alive until a durable zone checkpoint changes, completion occurs or a
persisted pause is encountered. Therefore a sequence of short-lived CLI processes
can progress without persisting unverified copy cursors. `native-job-resume`
unpauses and finishes all remaining zones; it is idempotent after completion.

The VM ublk control thread advances unpaused maintenance on native, conventional
and paired exports. SIGUSR2 resumes a persisted job. Paired exports schedule the
shared array only once. Read-only exports never advance jobs. Starting a job still
requires closing the file-backed export and using the CLI; a live enrollment/job
administration endpoint remains outstanding.
