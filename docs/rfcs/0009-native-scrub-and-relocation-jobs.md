# RFC 0009: Restartable native scrub and relocation jobs

Status: implemented experiment. Exact validation runs are listed in
[VM validation](../vm-validation.md).

## Persistent progress

Native checkpoints may carry a `tauSHORA-native-maintenance` version-1 suffix
containing the operation (`scrub` or `rebalance`), membership epoch, next logical
zone and pause flag. A maintenance suffix and a member-rebuild suffix are mutually
exclusive in the active state. Decoding validates the kind, epoch, zone range and pause encoding.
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
reopening resumes at the durable zone boundary. A failed step poisons the current array
object and retains the last durable job state. Reopen, repair the fault using the
existing repair API, then resume or cancel.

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
taushora native-job-start scrub|rebalance FILE...
taushora native-job-step FILE...
taushora native-job-pause FILE...
taushora native-job-resume FILE...
taushora native-job-cancel FILE...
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
