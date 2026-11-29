# RFC 0022: Persistent capacity-weighted pool balance

Status: experimental implementation; focused core and dual-kernel paired ublk
acceptance pass. The ASan/UBSan fault matrix passed. The initial optimized failure and successful
replay are documented in [VM validation](../vm-validation.md#persistent-automatic-pool-balance).
This is an opt-in pool directory format change. Historical
RFC 0019–0021 evidence does not qualify this newer implementation.

## Policy and scope

The planner moves whole logical zones between compatible pool groups. It
minimizes `sum(assigned_zones[group]^2 / data_zones[group])`, counting all volume
extents, including those that cannot currently move. Catalog-reserved zones are
excluded from group data capacity. Compatibility requires the same protection
layout, member width, sector size, logical zone length and capacity. A target
must have an unallocated data zone. This is allocated-zone capacity balancing;
it does not optimize live bytes, physical bytes, temperature or access frequency.

For source count `s`, target count `t` and capacities `S`, `T`, the improvement
is `((2*s-1)*T - (2*t+1)*S)/(S*T)`. Only strictly positive improvements are legal.
The planner picks the greatest improvement using integer cross-products, then
the smallest logical copy cost. Remaining ties use volume-name, logical-zone
and target-group order. The bounded directory limits keep these products within
signed 64-bit arithmetic. Each move strictly decreases the potential, preventing
oscillation. Completion means no legal improving move in the fixed scope; it
does not claim a globally optimal packing under all constraints.

A start captures the sorted set of volumes without an active stable-view lease.
Active translated volumes are excluded so their mapping geometry remains fixed;
ordinary zoned exports participate using their owner's lease. Scope is durable
and does not expand when a stable view closes. A subsequent campaign can include
that volume. Acquiring a new stable view of a volume already in the scope is
rejected, including while paused. Ordinary leases and foreground I/O remain
available. New volume allocation, growth, new group enrollment and member
replacement are excluded until the campaign ends or is cancelled. Reattaching
an already committed missing group remains possible, including at the group
count limit. Advancing the campaign requires all groups attached and writable.

## Directory version 2

The root pointer and bank publication protocol remain RFC 0010 version 1.
The directory payload version becomes 2 only when starting a campaign with an
actual improving move. A balanced no-op start retains the current format and
sequence. Version 2 retains the complete version-1 prefix, including the
optional manual-move record, then appends:

| Field | Encoding | Meaning |
| --- | --- | --- |
| balance_present | u8 | Exactly 0 or 1 |
| epoch | u64, if present | Sequence of campaign-start publication, nonzero |
| completed | u64, if present | Number of committed moves in this campaign |
| paused | u8, if present | Exactly 0 or 1 |
| scope_mask | u64, if present | Nonempty bitmap over volume names in sorted order |

Integers use the existing little-endian codec. Bit 63 represents the final volume
in a 64-volume directory. Bits beyond the volume count must be zero. The scope
cost is eight bytes even with 64 maximum-length names. The extension costs one
byte without a campaign and 26 bytes with one. An epoch cannot exceed the
directory sequence. The completed count is bounded by `2^30`: potential starts
at most 1024 and a strict rational improvement is at least `1/(1024*1024)`.
Malformed flags, masks, epochs, counters and unsupported versions are rejected.

An active move must refer to a volume in the scope and share the campaign's
paused state. Completion or cancellation removes the campaign but retains
directory version 2. There is no downgrade operation. Older readers reject this
version; operators must retain a compatible binary once opting in. Existing
version-1 pools remain readable and writable until explicitly upgraded.

## Publication, concurrency and recovery

Start persists scope, epoch, zero completed count and the requested pause state.
It does not yet freeze a source. A scheduler step with no active move selects
the next candidate and publishes the existing RFC 0010 move intent. Later steps
reset the reserved destination, copy and verify bounded logical quanta, and
restore zone state. Promotion atomically changes the extent, increments the
completed count and removes the move. A later step either begins another move
or removes the completed campaign. Source generations and volume UUIDs retain
their existing semantics.

The source zone is frozen for mutations while its intent exists; reads and
unrelated-zone mutations continue. Pause persists both campaign and move flags.
A paused campaign with no move freezes no zone. Cancellation atomically removes
both campaign and unfinished intent, retaining every previously promoted move.
It never rolls back completed extents. Uncommitted destination contents remain
unowned and must be reset before later reuse. Copy cursors remain volatile:
reassembly repeats the unfinished zone, while scope, pause and completed count
come solely from the root-selected HDD directory. Uncertain publication poisons
the current object and requires reassembly.

The pool mutex serializes planning and publication with pool data access. The
ublk scheduler additionally takes the session administration mutex when starting
each next move, closing the gap between a worker's readiness check and mutation.
Existing conflict rules keep deferred source writes and their later flushes in
order. Stable translated views can continue on their fixed extents. A strict
total I/O or latency budget is not provided: the 1 MiB step bound covers logical
copy bytes, not all parity, catalog, journal, report, readback or GC overhead.

## Interfaces

The offline commands open member groups using existing `--group` separators:

```
taushora pool-balance-plan GROUPS
taushora pool-balance-status GROUPS
taushora pool-balance-start paused|running GROUPS
taushora pool-balance-step GROUPS
taushora pool-balance-pause GROUPS
taushora pool-balance-resume GROUPS
taushora pool-balance-cancel GROUPS
```

Plan/status are read-only. Start explicitly opts into version 2. `step` performs
one quantum; repeatedly opening separate processes cannot preserve a volatile
copy cursor. `resume` unpauses and drives the campaign to completion in one
process. A crash during that invocation leaves a restartable campaign.

An active exporter exposes same-owner private-socket commands:

```
taushora admin SOCKET balance-plan
taushora admin SOCKET balance-status
taushora admin SOCKET balance-start SEQUENCE paused|running
taushora admin SOCKET balance-pause SEQUENCE EPOCH
taushora admin SOCKET balance-resume SEQUENCE EPOCH
taushora admin SOCKET balance-cancel SEQUENCE EPOCH
```

Mutations require the current catalog sequence; controls also require the
campaign epoch. Re-read status after a sequence conflict because background
promotion advances the catalog. Running campaigns advance automatically.
Status reports directory version, epoch, completed count, pause and scope;
overall exporter status omits scope names to retain its bounded response size.
Plan reports the next candidate and copy bytes, or null if no improving candidate
exists. Planning during an active move is rejected; inspect move/status instead.

## Validation

`tests/pool_balance.inc` covers mirror, RAID5 and RAID6, unequal capacities,
strict potential reduction, stable-view exclusion, foreground writes, durable
pause/cancel/restart, lease ownership, bitmap boundaries and malformed metadata.
The fault profiles inject crash-before/after, torn, dropped and I/O-error events
through complete and cancelled workflows. Every recovered image is checked
against acknowledged byte oracles with independent healthy/maximum-loss sets
in both groups, then resumed and written again. Set `TAUSHORA_BALANCE_SHARDS`
and `TAUSHORA_BALANCE_SHARD` to partition persistence points without omitting any
fault or loss combination. Whole-case CI sharding remains supported separately.

`tests/integration/pool-balance-file.py` checks separate-process CLI behavior,
reordered HDD discovery and independent maximum member-loss combinations.
`tests/integration/live-pool-balance.py` uses fresh regular-file members in a
designated QEMU VM, paired zoned/block ublk IDs 28/29, paused-move process death,
queued source writes, disjoint native/translated writes and fixed block extents.
Neither harness emulates physical drive volatile-cache loss; simulator faults
and real-device power-cut qualification are distinct evidence.
