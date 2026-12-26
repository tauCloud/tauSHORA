# RFC 0043 — Offline native array audit and repair

## Scope

The S5-A physical pass operates on a single native v8 or v9 stripe array. It follows the current checkpoint and its journal through to the physical members. It covers the checksum index and every embedded index, including the pages owned by shoraFS Format 3. Interpreting inode links, extents, names and file contents belongs to the filesystem pass. No disk format changes are required.

Call `stripe_array::audit_media(checkpoint_store::assemble(metadata, repair), devices, repair)` before opening a writable array. The default is inspection. Keep all mount and export services offline. The caller owns device selection, system-level exclusivity and the decision to enable writes. The ordinary array constructor on writable media publishes a recovery checkpoint and would obscure evidence of the original journal. The audit path starts no writer thread and uses no external cache. A clean array needs no writes even in repair mode.

## Refusals and sources

1. For repair, require all current metadata and data members and their exclusive writer leases. Reassemble the metadata under the metadata leases and compare the actual descriptor and payload to the supplied snapshot. Refuse a stale handle, concurrent enrollment, rebuild or native maintenance. The only resumable store job is a same-roster repair with the same payload. The existing store validator enforces its descriptor and checksum invariants.
2. Select the highest surviving valid certificate using the ordinary store decoder. Check identity, membership history, prepared shards and payload CRC. If the opposite bank has any nonblank certificates but no valid certificate, refuse the ambiguous history. Do not retry a failed map or index load against an older root.
3. Replay the selected epoch with acknowledged-loss acceptance disabled. Count members with unavailable, damaged or resynchronized chains and groups missing a verified replica. The merger checks agreement among surviving copies. Refuse to fold a log when evidence extends past the last complete transaction, even if the tail might be an unacknowledged write. Inspect expected next headers for residual current-epoch identity and LSN when all copies could have failed the header CRC.
4. Compare the canonical v9 map pages, every reachable durable index page and referenced partial stripe records to every member. Include pages or tails that the journal shadows. The durable page slot, identity, generation, path and CRC must match the protected parent reference. Require at least one matching on-media source for each object, including when a decoded page is cached. A conflicting CRC-valid page, conflicting tails or absence of any source stops repair.
5. Check physical write pointers against each installed band's sealed length. Treat bytes past a short pointer as missing, even when a read would return old bytes with the expected checksum. For each sealed stripe check all shards against the committed checksum index, invert the RAID rotation, decode within the layout's redundancy budget, and re-encode. Verify the resulting physical data, mirrors and P/Q against the committed CRCs. A missing RAID0 data shard, both copies of a RAID10 pair, insufficient parity or an inconsistent reconstruction prevents **all** repair writes.

A missing member may still allow read-only diagnostics. A complete destructive loss of all evidence, such as all copies of the final journal header overwritten with zeros, cannot be distinguished from an unused region without an independent durable witness. The pass does not claim to detect that event or to authenticate deliberately forged media. It never opts into journal-loss acceptance. Keep independent backups.

## Publication and restart

Only begin mutation after the full scan has established sources. Repair a degraded root with the existing restartable same-roster checkpoint maintenance protocol. It republishes the identical payload under a new certificate and retains the journal epoch. For auxiliary replicas, reread each referenced object, preserve its good copies, write only the damaged members, flush and compare the result. Reconstruct the tails from durable records and committed patches again.

If the journal needs healing or a data band must move, publish the verified replay as a new checkpoint before recording new mutations. This retires damaged journal copies without hand-editing the ring. Copy each affected zone once into an available spare, verify the decoded bytes, publish the new mapping and reclaim the old band only after the commit. Existing recovery rules govern any interruption. A restart scans from the current root, resumes a pending store repair and rediscovers unfinished work. The pass does not reset unreferenced media for housekeeping.

Hold the writer leases through fresh read-only assembly and a second independent audit. Errors during publication, including device I/O failures, propagate to the caller. An interrupted repair can leave a prefix of the verified improvements in place. Stop using that handle and reassemble before retrying.

## Result and cost

The returned `native_media_audit` retains the initial scan counts. `zones` includes empty logical zones, `stripes` counts sealed stripes, and `map_pages`, `index_pages` and `tails` count reachable objects. `checkpoint_errors` flags a degraded or pending root. `journal_errors` counts affected member chains, incomplete replica sets and any uncertain suffix. `replica_errors` counts bad auxiliary copies. `shard_errors`, `pointer_errors` and `missing_members` count physical findings. `uncorrectable` counts unreconstructable stripes or an ambiguous journal suffix. `repaired_replicas` counts verified auxiliary rewrites and `repaired_zones` counts completed relocations.

`complete` means the scan ran to completion. Some fatal errors, including a missing trustworthy root or a proven journal loss, throw instead of returning a partial report. `verified` means a repair was performed and independently verified. Use `clean()` to decide whether the pass succeeded, including the no-op case. Proceed to the logical check only after success and a separate reassembly.

Every sealed byte and every live metadata replica is read. A mutating pass adds verification I/O, and a single bad stripe can require a full band copy. The repair plan stores affected zone numbers. It traverses index paths depth first and retains no full data image. Post-repair verification temporarily requires a second array recovery working set.
