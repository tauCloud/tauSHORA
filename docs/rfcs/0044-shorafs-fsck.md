# RFC 0044. Offline shoraFS consistency checks and repair

## Scope

`shora_fs::fsck(array, volume)` checks an assembled native volume and returns an
`fsck_report`. The default operation plans repairs without submitting any
changes. A caller that needs a read-only media guarantee must also assemble
the array read-only. Writable assembly can independently replay or checkpoint
the native journal. Check the native media separately for failed replicas or
shards, then assemble the volume again before checking its filesystem.

The caller serializes administrative operations and holds the array open.
The checker acquires the same exclusive volume lease as a mount, including for
inspection. An active mount prevents checking. A detected journal gap blocks
both inspection and repair even on a forced read-only assembly. The historical
view before a lost unlink could otherwise appear consistent.

## Authority and traversal

The current committed context and the chain starting at its inode head define
the namespace. The checker validates context framing, volume identity, version,
counters, address limits and the ordering and uniqueness of inode records.
It follows every reachable name, attribute, extent and proof link using the
ordinary filesystem decoder. Duplicate slot claims, missing parents, cycles,
name conflicts, bad attributes, broken chains, invalid ordering, stale zone
generations and overlapping physical or logical extents block publication.

The index stores two keys per slot below the allocation high water mark.
Format 2 and Format 3 retain both keys after freeing a slot. A completed check
verifies the paired values and position-bound CRC for every slot, including
unused slots. It interprets only live records. The independently stored live
count must equal the number reached. A mismatch can indicate an orphan or a
broken chain. Scanning unused records for links would also find deleted files
and abandoned migration records. The checker never relinks them.

The checker validates all allocated file data, including the physical page
at the end of a short extent. Sparse holes require no I/O. Format 3 reads
one extent at a time, up to 8 MiB, and uses the regular 8 MiB overlap bitmap
in successive windows. It derives CRC32C states at logical 64 KiB boundaries,
then compares the final state to the stored whole-extent CRC before considering
intermediate corrections. Migrated extents without a proof chain use their
whole-extent CRC. Format 2 uses its existing whole-run verification. Format 1
continues to support legacy inspection only.

## Allowed corrections

| Field | Required evidence |
| --- | --- |
| Allocation high water mark | The index entries form a dense prefix of complete, valid pairs. Every reachable reference is inside both the original and derived bounds. Live accounting agrees. |
| Fixed-size record padding | A valid slot CRC covers a fully decoded Format 2 extent or Format 3 attribute. The remaining reserved bytes have a unique value of zero. |
| Format 3 AVL height | Both subtrees are valid, ordered, disjoint and balanced. Their independently computed heights determine the parent height. |
| Format 3 intermediate CRCs | The proof chain has the correct owner, length, layout and slot CRCs. The complete data matches the authoritative whole-extent CRC. |

Variable-length name padding can represent a missing suffix. Ambiguous names,
data checksums, bad envelopes, invalid tree shapes, missing proof records,
ownership, timestamps and inode identity are never guessed. This assumes
the integrity model of the existing native and filesystem formats. CRCs do
not authenticate an intentionally forged, internally consistent history.

## Reporting and commit

`complete` means the full scan produced a trusted result. `clean()` requires
completion and no outstanding actions. `planned` counts the context correction
and changed records, one per slot. `repaired` counts actions confirmed by the
post-check. `findings` includes up to 128 candidate descriptions and the first
blocking error, with inode and slot where available. A blocking error cancels
the plan and sets `planned` to zero. Counts on incomplete scans can be partial.
`inodes` excludes the synthetic root. `data_bytes` includes page padding.
`transaction` identifies the checked state, updated after a successful repair.

`shora_fs::fsck(array, volume, true)` recomputes the complete plan under its
own lease. It accepts no external plan. If there are no changes it submits
nothing. Otherwise the checker requires an idle array with restored
redundancy and writable checksum and filesystem indexes. In particular,
a replacement may have enrolled the filesystem index before the checksum
index. Inspection can still report the plan during that interval. Finish
rebuild or maintenance before publishing a repair. The checker publishes all
corrected pairs and the incremented context in one standard filesystem edit,
flushes the array, discards the diagnostic view and runs a strict read-only
check under the same lease. It allocates no new data or metadata slots,
resets no zone and performs no cache replay. It retains at most 32,768 slot
edits, the per-transaction key budget. Native overlay or journal capacity may
impose a smaller bound. A plan that cannot fit must fail as a unit.

Lease failures, refused writes, failed barriers and post-commit verification
errors propagate to the caller. After an interrupted write or failed barrier,
reassemble and run the check again. The durable journal exposes the original
or the fully corrected context. A retry derives the remaining work from that
context. Never replay a previous in-memory edit.

## Validation

The `shoraFS fsck` test case runs on simulated native mirrors, including
Format 2 over v8 and Format 3 over v9. It checks stale deleted records, a
read-only assembly, exclusive ownership, multiple proof records, a context-only
change, refusal of ambiguous repairs and a lost unlink journal entry.
The fault loop interrupts repair and the following checkpoint at every
simulated write or barrier, including before and after completion, torn
and dropped writes and explicit I/O errors. Each image is recovered with
three volatile-cache survival policies. The test checks the original or
fully corrected state, retries the repair and compares the surviving names
and file bytes. Physical power interruption remains a separate experiment.
