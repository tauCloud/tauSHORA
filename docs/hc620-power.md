# S1.5-D recovery after an interruption

## Software fault injection

On 2026-12-21 the [four-member regression](../tests/array/power_cut_test.cpp)
passed in Release builds with write-back and per-request durability.
Each build ran the following cases on simulated HDD images. The counts
refer to crash images, including multiple images at the same fault site.

| Layout | Recoveries | Last acknowledgement was FUA | Of those, pointer ahead |
|---|---:|---:|---:|
| RAID0 | 1,120 | 544 | 444 |
| RAID10 | 1,216 | 576 | 444 |
| RAID5 | 1,216 | 576 | 444 |
| RAID6 | 1,312 | 608 | 452 |
| Total per build | 4,864 | 2,304 | 1,784 |

Use `shora_tests "four-member software cuts"` with each build.
[Results](evidence/s15-software-cuts.log) include assertion counts and
the number of assemblies that scheduled a remap. The images have 4 KiB
sectors, 64 KiB stripe units and four 512 KiB zones per member. Issuing
writes directly to the simulated devices exposes their volatile caches.
The sequence uses the frontend to append a full stripe, FLUSH, append
one block with FUA, append a further stripe and FLUSH. A separate memory
buffer tracks bytes and the acknowledged frontier.

At each persistence event the simulator injects a cut before or after
the operation, a torn update or a dropped update. It tests both write
pointer models and four cache outcomes (drop, persist, prefix and a
seeded subset). Cold read-only assembly checks every visible byte against
the independent buffer, requires a complete prefix covering the last
acknowledgement and reads a zero block just beyond that prefix. Writable
assembly completes necessary repairs and remapping, appends a new
stripe, flushes, compares the contents and scrubs. Recovery disables the
stripe cache and uses the four simulated members alone.

This exercise cannot measure physical controller or drive behaviour
under power loss. The physical witness checker continues to reject
simulator output. No hot removal or power interruption was performed.

## Physical interruption run sheet

Status is pending an attended session. No command in the batch switches power.
Use a disposable native array and a witness host outside the affected power
domain. Preserve the benchmark archives and confirm the physical power
boundary, including the controller, before scheduling the test.

1. Record run ID, array incarnation, ordered member identity digests, WCE,
   boot ID, firmware, kernel, build hashes and the placement of the probe
   zone. Start a new zone at LBA 0. Use direct 4 KiB writes with unique
   deterministic bytes and no subsequent overwrites.
2. Append a full stripe and issue FLUSH. After successful completion, send
   the witness host a record containing the starting LBA and SHA-256 for
   every block covered. Append one block with FUA, confirm its completion
   and record it separately. Verify the host request flags. Sync the
   witness file before the operator proceeds. Record the committed member
   WP in 4 KiB sectors relative to each physical zone start.
3. Continue appending unacknowledged stripes while the operator interrupts
   the agreed power domain. Preserve the witness, external power trace
   and operator log. Never declare an unacknowledged suffix lost or
   durable based on application completion alone.
4. After a cold boot isolate the fast tier. Save zone reports and a
   read-only inspection **before** writable assembly can repair anything.
   Reassemble from the four HDDs, compare every acknowledged block, check
   the partial stripe, then scrub. Record any relocation and retry if
   no physical WP exceeded the committed member WP. Keep shorter WPs
   or mismatched hashes as failures.
5. Run `python3 benchmarks/hc620/powercheck.py witness.json recovery.json`.
   Attach the original logs alongside the result. The checker compares
   the reported evidence. It cannot independently establish that power
   was physically removed.

Both JSON objects contain `run`, `array`, `members` (four ordered digests)
and `boot`. The witness adds `event="physical-cut"`,
`outside_power_domain=true`, `wp` (four offsets), `stripe_blocks` (32, 48
or 64) and `ack`. Each acknowledgement contains `op` (flush or fua),
`lba` and `sha256` (ordered digest list). The recovery record adds
`cache_attached=false`, `wp_before_repair`, `durable_blocks`,
`sha256` (decimal LBA keys) and `scrub="pass"`. Synthetic examples are
confined to the unit test.
