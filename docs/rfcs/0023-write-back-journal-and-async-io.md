# RFC 0023: Write-back journal and asynchronous I/O (S1 performance foundation)

Status: revision 3, 2026-12-09; implementation status updated 2026-12-11. Increments S1-1 to S1-16
and S1-19 are delivered on branch `s1`; the "as delivered" notes in sections 4–8 record where the code
departs from the design text. S1-17 and S1-18 are optional and not done, S1-20 (HC620 acceptance) is
pending, and section 13 lists what remains open. Revision 2 resolves review round 1
(`local/codex/rfc0023-review-1.md`, not in the repository) and applies the supervisor's decisions;
revision 3 resolves review round 2 (N1–N7). Section 14 maps each finding to its resolution.

When increment S1-8a lands, this RFC replaces item 2 of the safety contract in
[durability.md](../durability.md). It also amends:

- [RFC 0004](0004-replicated-partial-stripe-records.md): tails are written only at checkpoints.
- [RFC 0016](0016-protected-paged-index.md) and [RFC 0017](0017-native-owned-paged-block-maps.md):
  embedded roots are published only at checkpoints.
- [RFC 0020](0020-checkpointed-block-recovery.md): block-map changes go to the journal.

The [roadmap](../roadmap.md#s1-20-hc620-acceptance) records the public performance targets and
acceptance procedure. The design follows decisions D1, D3, D6, D8, D9, D10 and D11.

## 0. Decisions at a glance

| Topic | Decision |
|---|---|
| Durability contract | Standard volatile-write-cache semantics. A write completes when its bytes are held by tauSHORA's bounded write-back state (RAM tail or staging) or by the members. FLUSH and FUA are the only durability points. After power loss, all data completed before a completed FLUSH is recovered from HDD members alone. Recovered data has the standard guarantees: per-block atomicity and a lost suffix per zone (2.2). This deliberately departs from the PLAN §5 table (2.7). |
| Per-request durability (D8) | xmake option `per_request_durability` (default off) makes every mutating request FUA. It gets no performance work and has no runtime switch. |
| Metadata log | `meta/journal` is an append-only log in each member's protected CMR auxiliary area. Each group is written to `parity + 1` members, rotated by LSN (D6). RAID10 uses one mirror pair per group; RAID0 keeps one copy (D10). Concurrent FLUSHes share one group commit. Log entries are coalesced per-zone and block-map deltas. Each checkpoint, and every writable assembly, starts a new epoch, and the rings restart at offset 0. |
| Ordering | A journal group is written with FUA only after the data it references is covered by a completed member flush. A partial stripe never reaches SMR: it is held in RAM, then in the journal (from FLUSH), then in an RFC 0004 tail slot (from the next checkpoint). |
| Destructive operations | Invariant B1: a band, zone or segment is reset or reused only after the state that stops referencing it is durable. The band allocator that enforces B1 lands in S1-7b, before anything stops being synchronous. |
| Concurrency | Each array has a `state_lock_` (shared mutex never held across I/O), a lock per logical zone (never held across I/O), a band-allocator lock and a journal pending lock. One commit thread per array runs commits and checkpoints. A busy flag on a zone replaces holding its lock during long operations. Section 6 fixes the lock order. |
| Asynchronous I/O | New `io/` module: caller-owned intrusive requests and function-pointer completions. Backends: io_uring with a single issuer thread, a thread per device, an inline backend and a seeded simulator. |
| v5–v7 arrays | Recreate only (D3). Opening one fails with `errc::unsupported`. |
| Lost journal transaction | If the journal proves an acknowledged transaction is missing, assembly is refused. Read-only assembly is possible only with an explicit force flag. |
| D11 | New shared-core code returns `result<T>` and is compiled again with `-fno-exceptions -fno-rtti` in CI. Existing classes convert results at their boundary. |
| Delivery | The journal first lands with a commit on every request, so the contract and almost every test are unchanged (S1-7a–S1-7e). S1-8a/8b flip the contract for native, pool and block. S1-12b adds RAM staging. Concurrency and async I/O follow. |

## 1. Why the current engine is slow

This section shows where the cost comes from in the code. Each item names the increment that removes it.

1. **Every request publishes a protected checkpoint.** `stripe_array::write_locked` ends in
   `publish()`, which calls `checkpoint_store::commit`. The commit runs three barrier phases on every
   member: it invalidates the bank (`write_durable`), writes the preparation and pages and flushes,
   and writes the certificate (`write_durable`). On four members that is 12 member fsyncs per request,
   before counting the tail and page writes. Removed by S1-7c and S1-8a.
2. **Data is read back after every write.** With `stripe_verification::on_commit`, every stripe write
   is followed by `verify_run`. S1-8a makes `on_read` the default.
3. **The whole zone table is copied per request.** `auto next = zones_;` copies every `zone_mapping`,
   tail buffers included, on every write; `validate()` and `encode()` then walk them all. S1-7b
   replaces this with in-place mutation.
4. **One mutex serializes everything**, including reads, and `member_phase` creates `std::async`
   threads for every phase. Removed by S1-11, S1-12a and S1-15.
5. **The emulators add synchronous barriers.** `file_zoned_device::write` fsyncs a pointer record
   before every data write (`publish`). `linux_zoned_device::write_run` issues one `BLKREPORTZONE`
   per write (`state_->observe`). Removed by S1-2 and S1-10.
6. **RAID6 parity is computed bit by bit** (`add_scaled` calls a GF `mul` loop per byte), and RAID5/6
   reads re-encode every stripe to check it. Replaced by S1-14 (log/exp tables and vectorizable loops;
   normal reads check shard CRCs only, 5.5).
7. **Partial stripes are replicated to HDD on every request** (`persist_tail`). Removed by S1-7d and
   S1-8a.

## 2. Durability contract

### 2.1 Definitions

- **Completed**: the request's completion callback has run with success. The bytes are then held by
  the member devices (possibly in a volatile drive cache) or by tauSHORA's bounded write-back state.
  Frontends acknowledge only completed requests.
- **Durable**: the state can be recovered after power loss from HDD members alone, within the failure
  budget of `parity()` members.
- **FLUSH**: completes only after every request that completed before the FLUSH was submitted is
  durable. To ensure this, a FLUSH drains the array's whole staging area, not just one volume's (4.4).
- **FUA write**: completes only after the write itself is durable. The implementation makes all
  earlier completed writes durable as well.
- **Commit**: one journal transaction, or one checkpoint, becoming durable. Commits may also start on
  their own (size limit, 5 s timer when dirty, log space), but that is never promised.

### 2.2 Native zoned volumes (stripe_array and pool zoned volumes)

These are the standard guarantees, deliberately not stronger. After power loss with up to `parity()`
lost members, per logical zone:

| Item | Guarantee after recovery | May be lost or partial |
|---|---|---|
| Write pointer | `wp_r` ≥ the WP after the last write that completed before the last completed FLUSH; `wp_r` ≤ the largest WP any completed or in-flight request would produce. | Writes completed after the last FLUSH are lost as a suffix. `wp_r` may fall inside a request: at a stripe boundary or at a tail boundary of a block-size multiple. |
| Data below `wp_r` | The bytes written there by requests in submission order, verified by stripe checksums, parity and tail CRCs. Each logical block (512 B or 4 KiB) is atomic. Unrecoverable data is an explicit error, never manufactured. | — |
| Data at or above `wp_r` | Reads return zeros, as today. Stale physical bytes are never exposed. | — |
| Append result | If an append completed with LBA `L` and `n` blocks, then after recovery either `wp_r ≥ L + n` and the whole append is present, or `wp_r ≤ L`, or `L < wp_r < L + n` and `[L, wp_r)` holds a prefix of the appended data. | The unflushed suffix of the append. |
| Requests never completed | May be partially visible as a prefix: FUA writes and writes to indexed zones seal stripes before they complete. Never visible beyond their own range, never out of order within a zone. | Everything. |
| Reset | Durable on completion. A completed reset never comes back, and no old-generation data is ever readable. | — |
| Finish | Durable on completion. | — |
| Explicit open, close | Volatile. A zone that was open comes back `closed` (WP > 0) or `empty`; a full zone stays full. | Open/closed state. |
| Allocation, growth, index creation, jobs, membership | Durable on completion, unchanged: published by a synchronous checkpoint. | — |

Unflushed writes in different zones have no ordering guarantee.

### 2.3 Translated block volumes (block_volume, pool block volumes)

After power loss, every 4 KiB logical block returns one of these, and never anything else:

- the value of the last write or discard that completed before the last completed FLUSH;
- the value of a later write or discard that completed;
- the value of a write that was in flight at the crash.

A block never returns a value never written to that LBA, another LBA's data, or a torn 4 KiB block.
There is no ordering guarantee between unflushed blocks. GC never resets a segment that holds records
referenced by the durable map (B1). The block layer is in maintenance mode (D5): it keeps
`block_volume::mutex_` and gets no asynchronous API in S1.

### 2.4 Pool

Catalog commits (`storage_pool::commit`) already flush the catalog volume, so pool administration
stays durable on completion. A pool FLUSH commits data groups (1..n) before the anchor group 0 (6.4).

### 2.5 Compile-time per-request durability (D8)

```lua
option("per_request_durability")  -- xmake; default false
    add_defines("TAU_SHORA_PER_REQUEST_DURABILITY=1")
```

`include/tau/shora/base/config.hpp` declares
`inline constexpr bool per_request_durability = TAU_SHORA_PER_REQUEST_DURABILITY;` (0 when the
macro is undefined). When it is true, `volume_view::submit` and the synchronous wrappers in
`stripe_array`, `storage_pool` and `block_volume` set `fua = true` on every write, append, discard and
write_zeroes request. Staging is disabled, and frontends do not advertise a volatile write cache. One
CI job builds with the option on and runs the cases listed under F9.

### 2.6 Device assumptions

- A completed member flush persists every write that completed before it was issued. A completed FUA
  write is persistent. Dishonest barriers stay out of contract.
- The design assumes that after power loss a physical write pointer may be **ahead** of the durable
  data (the pointer persisted, the cached data did not). That is the conservative case, and it is what
  `memory_zoned_device` models today. The HC620's actual behaviour is measured in S7 (13.1).
- A physical WP **behind** the journaled sealed count means durable data was lost on that member.
  Those shards are treated as missing (degraded read, then scrub or repair).

### 2.7 Departure from PLAN §5 and its consequences

The PLAN §5 S1 table says a write "returns after the stripe is written to members, and partial stripes
go through the replicated tail log". This RFC instead lets a write complete once it is in tauSHORA's
RAM: partial-stripe tails from S1-8a, and staged full stripes from S1-12b. The supervisor accepted this
for two reasons:

- Per-request replicated tail records cost at least one barrier per member per small write, which is
  exactly the cost S1 removes.
- Line-rate zoned writes need batches of several MiB per member. A per-zone write depth of 1 (13.2)
  cannot reach line rate with per-request member writes.

Consequences, which the frontend must follow:

- **Process death equals power loss for RAM state.** If the daemon crashes, or the array is poisoned,
  completed but unflushed data in tauSHORA's RAM is lost even though the disks keep power. The ublk
  frontend must therefore make the block device fail (I/O errors, then device removal). It must never
  re-attach a new daemon under a live mount: no `UBLK_F_USER_RECOVERY`. The filesystem sees errors,
  exactly as with a failed disk that had a volatile cache.
- **After a poison**, every subsequent FLUSH and every I/O returns `EIO` until reassembly. A poisoned
  array never reports a successful FLUSH.
- ublk always advertises `UBLK_ATTR_VOLATILE_CACHE | UBLK_ATTR_FUA`, except in the D8 build.
- Two increments change the user-visible contract: S1-8a (RAM tails) and S1-12b (RAM staging). Both
  carry the fault matrices of 10.3.

## 3. On-media layout (native format v8)

### 3.1 Version policy

`stripe_array::decode` accepts only version 8. Versions 5–7 fail with `errc::unsupported` and the
message "recreate the array (D3)". There is no upgrade path. v6 and v7 used the version number to
mean compact tails and rotating RAID5 placement. In v8 these become feature bits in one field, so the
version number means only the format.

### 3.2 Auxiliary area

The per-member `checkpoint_store` prefix (two banks plus maintenance pages) is unchanged. The v8
auxiliary area contains, in order:

```text
aux 0               tail region: 2 slots x min(physical_zones, 1024) x tail_record_size (RFC 0004)
tail_region_size()  checksum index arena: nodes + 65 * levels + deferred_reserve
...                 journal region: region_bytes per member, 1 MiB aligned
...                 later embedded index arenas; create_index() allocates after
                    max(end of last arena, end of journal region)
```

The default journal size is `clamp(aux_free / 4, 4 MiB, 1 GiB)`, set at creation by
`array_options::journal_bytes`. Test rigs (`native_rig`, the `native_tail_tests` rig) grow their
metadata reservation from 4 MiB to 12 MiB in S1-7a.

The deferred reserve is `dirty_page_limit` pages, and creation lowers that limit to
`min(array_options::dirty_page_limit, nodes + 65 * levels)` (S1-7a). The overlay can never hold more
distinct nodes than the tree has, so a larger reserve would only waste space, and a flat 4096 pages
(16 MiB) would not fit the 12 MiB test rigs. Trees of 4096 pages or more (full disks) keep 4096. The limit must also hold two
root paths, `2 * (levels + 1)` (`paged_index::set_publication`); creation and decoding enforce it.

The replacement check in `stripe_array::begin_replacement` (`metadata_end`, stripe_rebuild.cpp
152–163) becomes the end of the furthest region, journal included.

### 3.3 Checkpoint payload v8

```text
string "tauSHORA-native"
u32    8
u32    features                bit 0 compact_tails (old v6), bit 1 rotate (old v7); others zero
... geometry, unit, zone records, volumes, index directory: identical to v7 ...
string "tauSHORA-journal"      mandatory; precedes the optional rebuild/maintenance suffixes
u32    1
u64    region_offset           aux-relative, 1 MiB aligned
u64    region_bytes            per member
u8     replicas                parity() + 1; RAID0 and single = 1
u64    epoch                   unique epoch id (4.1)
u64    next_lsn                first LSN of this epoch
u64    journal_membership      membership epoch the rings of this epoch are written under (4.7.1)
u32    group_max_bytes         default 1 MiB, <= region_bytes / 4
u32    dirty_page_limit        overlay limit in force for this epoch (4.7.2)
u32    logical_max_open        advertised to frontends; enforced at admission (defaults below)
u32    logical_max_active      advertised; enforced; never 0 (5.2)
u32    reserved_spares         spare bands withheld from foreground allocation (defaults below)
```

Defaults are chosen at creation and scale down for small geometries, so the existing test geometries
keep their current limits (finding N3, nit N5). Let `h(x) = min(3, x / 4)` be the headroom kept for
the remap spare, maintenance scratch and rebuild:

| Field | Device reports a limit `x` | Device reports 0 (unlimited) |
|---|---|---|
| `logical_max_open` | `x - h(x)` (HC620 128 → 125; `native_rig` 2 → 2) | 128 |
| `logical_max_active` | `x - max(1, h(x))`, which keeps today's `active < max_active` rule (4 → 3) | 128 |
| `reserved_spares` | `min(2, physical_zones - logical_zones)`; today's `validate` already requires ≥ 1 (the `native_tail_tests` geometry, 6 physical / 5 logical, gets 1) | same |

With a single reserved spare, a foreground remap and a background remap (5.4) serialize on it.

**S1.5 clarification, v8 unchanged.** The [ublk rules](../compatibility.md#what-the-ublk-lab-exports)
use these persisted limits. The 192 KiB checkpoint admission bound includes 256 fixed bytes,
200 bytes per logical zone and each index's names, 32 bytes of framing and at least 8 KiB for
its root. The mandatory checksum index has no variable user context. On redundant arrays its
allowance includes 4 KiB for the store's replacement suffix. Creation, growth, index changes
and membership enrollment use the same calculation. For large user contexts, reserve the
largest live or in-flight root per index before any associated data write.

Every zone record keeps `tail_version`, length and CRC. `tail_version` is now **monotonic for the
lifetime of the logical zone, across resets** (4.7.3). Old binaries reject v8 as an unsupported
version.

## 4. Journal

### 4.1 Concepts

- **Epoch.** Rings restart at offset 0 in every epoch. A new epoch begins with every durable
  checkpoint, including the recovery checkpoint that every writable assembly writes before its first
  group (rule J4). The epoch id is the `checkpoint_store` sequence at which the epoch's checkpoint was
  committed. That makes it unique, because the sequence never repeats.
- **LSN.** A 64-bit group number, monotonic for the life of the array.
- **Transaction.** The atomic unit of replay, made of 1..k consecutive groups. Only the last group
  carries `txn_end`.
- **Group.** One contiguous write of 4 KiB granularity, at most `group_max_bytes`, to each replica
  member.
- **Replica placement** (`journal::replica_slot(lsn, i, config)`, a pure function):
  - RAID0, single, mirror, RAID5 and RAID6: slot `(lsn + i) mod n` for `i < replicas`.
  - RAID10 with `k = n/2` pairs: pair `p = lsn mod k`, and the replicas are slots `p` and `p + k`.
    This is the same mirror pair, so the journal survives exactly the loss patterns RAID10 data
    survives (one member per pair). Two members from different pairs could both be lost while data
    survives.

### 4.2 Group record

All integers are little-endian. A group is a 96-byte header, then the payload, padded with zeros to a
multiple of 4096.

| Off | Type | Field | Shared by all replicas |
|---:|---|---|---|
| 0 | u64 | magic `0x31304C4E524A5354` ("TSJRNL01") | yes |
| 8 | u16 | format = 1 | yes |
| 10 | u16 | flags: bit 0 `txn_end`, other bits zero | yes |
| 12 | u32 | `header_crc`: CRC32C of bytes 0..95 with this field zeroed | no |
| 16 | u8[16] | pool incarnation UUID (binary) | yes |
| 32 | u64 | epoch | yes |
| 40 | u64 | lsn | yes |
| 48 | u64 | `prev_on_member`: LSN of the previous group in this member's ring this epoch, or `next_lsn - 1` | no |
| 56 | u64 | `durable_through`: highest LSN whose transaction was durable when the group was formed | yes |
| 64 | u64 | journal membership epoch | yes |
| 72 | u32 | `payload_bytes` | yes |
| 76 | u32 | `payload_crc` | yes |
| 80 | u32 | `entry_count` | yes |
| 84 | u8 | member slot of this copy | no |
| 85 | u8 | replica index | no |
| 86 | u8 | replica count | yes |
| 87 | u8 | reserved, zero | yes |
| 88 | u64 | reserved, zero | yes |

The header binds incarnation, epoch, LSN and slot, so a misdirected or stale copy is rejected. The
header CRC is independent of the payload CRC, so a copy with a corrupt payload can be skipped without
losing the member's chain.

#### 4.2.1 Encoding rules (version 1, fixed by S1-4)

The codec is `meta/journal_format` (namespace `journal_format`, shared core). These details were open
above; S1-4 fixes them, and the golden vectors in `tests/meta/journal_format_test.cpp` pin them.

- **CRCs.** Both are CRC32C (`crc32c` in `base/core.hpp`). `header_crc` covers bytes 0..95 with bytes
  12..15 zeroed. `payload_crc` covers exactly `payload_bytes` bytes after the header.
- **Size and padding.** A group occupies `round_up(96 + payload_bytes, 4096)` bytes, which must not
  exceed `group_max_bytes` or the rest of the region. The padding is written as zeros but no CRC covers
  it and readers ignore it, so a tear inside the padding leaves the group intact.
- **Header validity** (in this order, each `errc::corrupt`): magic, `header_crc`, `format == 1`, flag
  bits 1..15 zero, both reserved fields zero, `replica_count ≥ 1` and `replica < replica_count`.
- **LSNs start at 1.** `next_lsn ≥ 1`, so the `prev_on_member` of a member's first group in an epoch,
  `next_lsn - 1`, is always defined.
- **Header against the descriptor** (`check_header`): incarnation, epoch, journal membership,
  `replica_count == replicas`, the member's slot, `replica_slot(lsn, replica) == slot`,
  `lsn ≥ next_lsn`, `next_lsn - 1 ≤ durable_through < lsn`, and the size bound above. Everything before
  the epoch is durable in its checkpoint, and no group can declare itself durable.
- **Descriptor** (`journal_descriptor`): `region_bytes` is a positive multiple of 4 KiB, and
  `group_max_bytes` a multiple of 4 KiB in `[4 KiB, region_bytes / 4]`. Placement: rotating needs
  `1 ≤ replicas ≤ min(members, 4)` and `members ≤ 255`; RAID10 mirror pairs need an even member count
  and exactly two replicas. `parity() + 1` never exceeds 3, so the cap of 4 replicas only bounds the
  per-group copy list of the merge.
- **Payload.** Exactly `entry_count` entries, packed without alignment, that consume exactly
  `payload_bytes`. An empty payload (`entry_count = 0`) is valid. **An entry never spans groups.** An
  index change set larger than a group (65,536 changes take 2.6 MiB) is split into several
  `index_delta` entries for the same `index_slot`, each with ascending keys, applied in order. S1-7e
  splits the patches the same way (a patch may be cut into consecutive pieces), and every entry
  carries the final `context_length_after` and the CRC of the context it leaves, so replay checks the
  CRC after each one. A `zone_delta` is never split: with the
  default 1 MiB groups the largest one (a full zone's sums and a tail below `stripe_bytes()`) fits.
- **Entry header.** Non-zero `flags` or `reserved` is `errc::corrupt`. Types 3 and 4, and any type
  other than 1 and 2, are `errc::unsupported`. A body that runs past the payload, or bytes left after
  the last entry, is `errc::corrupt`.
- **`zone_delta` layout.** The fields of 4.3 in table order; `tail_patch_bytes` is the length of
  `tail_patch`, and `sums` holds `(sealed_after - base) * width` u32 values. The codec checks the rules
  that need no replay state: `generation_after ≥ generation_before`; `1 ≤ width ≤ 255`;
  `sealed_after ≥ base`; the sum count; `tail_offset = 0` when the tail is replaced (generation
  changed or stripes sealed); and `tail_offset + tail_patch_bytes = tail_length_after`. Apply (S1-7c)
  checks the rest: zone range, `state_after`, band ownership (the sink, per transaction, from S1-8a1), `width == members`, the tail length bound
  and block size, and the tail CRC.
- **`index_delta` layout.** The fields of 4.3 in table order. Each change is 41 bytes
  (`u64 key, u8 present, u8[32] value`); `present` is 0 or 1, and a removal's value is all zeros. Each
  patch must lie within `[0, context_length_after)`. Apply checks `index_slot`, the
  `paged_index::max_context` bound and `context_crc_after`.
- **Context patches** (S1-7e, `journal_format::diff_context` and `patch_context`). An entry's context
  is the previous one resized to `context_length_after` (added bytes zero) with its patches written
  in order. The encoder emits the runs where they differ, joined across equal gaps shorter than a
  patch header (8 bytes), or the single patch `{0, length_after}` when the runs would carry more than
  a quarter of the context, headers included, or need more than 64 patches. The core checks the slot
  and the length bound; the sink rebuilds the context with `patch_context`, which checks the CRC, and
  refuses keys beyond the index and the checksum index's slot (its changes are `zone_delta` sums).

### 4.3 Entries

Each entry starts with `u8 type, u8 flags (0), u16 reserved (0), u32 body_bytes`. An unknown type is
`errc::unsupported`, which refuses assembly.

**Type 1, `zone_delta`**: the coalesced change of one logical zone since the previous transaction.

| Field | Type | Rule |
|---|---|---|
| zone | u32 | < logical zone count |
| generation_before, generation_after | u64, u64 | `after ≥ before`. If they differ, replay resets the zone (band released, tail empty) before applying the rest. |
| state_after | u8 | `zone_state`; open states are written as `closed` |
| band_after | u32 | band or `no_band`; must not be owned by another zone after the transaction (checked by the replay sink at transaction end, not by the core; 4.6 step 4) |
| sealed_before, sealed_after | u32, u32 | base = generation changed ? 0 : sealed_before; sealed_after ≥ base |
| width | u32 | = `config.members` |
| sums | u32[(sealed_after - base) * width] | shard CRCs of the newly sealed stripes |
| tail_offset, tail_patch_bytes | u32, u32 | 0 when the tail is replaced (stripes sealed, or the generation changed); otherwise the committed tail length (append) |
| tail_length_after, tail_crc_after | u32, u32 | `< stripe_bytes()`, multiple of the block size |
| tail_patch | bytes | |

**Type 2, `index_delta`**: the coalesced change of one embedded index.

| Field | Type | Rule |
|---|---|---|
| index_slot | u16 | ordinal in the sorted index directory (stable within an epoch) |
| change_count | u32 | ≤ 65,536 |
| changes | {u64 key, u8 present, u8[32] value} | keys ascending and unique |
| context_length_after, context_crc_after | u32, u32 | ≤ `paged_index::max_context` |
| patch_count, patches | u16, {u32 offset, u32 length, bytes} | applied in order to the last committed context; `{0, length_after}` carries the full context when the diff exceeds a quarter of it |

**Type 3, `job_progress`**: reserved for S1-17.

**Type 4, `stripe_intent`**: reserved for S1-18 (5.4). Version 1 decoders reject types 3 and 4.

### 4.4 Capture, group commit and coverage

State for the next transaction:

- **Per zone** (in `zone_runtime`, 5.1): a `dirty` flag; the last committed snapshot; a
  `journal_tail` byte buffer, filled at completion time with the tail bytes the request added (or with
  the whole new tail when stripes sealed); `pending_sums`; and the batch FIFO from which
  `oldest_unrepresented_seq` is derived (see the coverage rule below).
- **Per index**: a coalesced `pending_changes` map and the last committed context.
- **Global**: `completed_seq`, incremented at every completion.

The commit thread loop (in inline mode the caller runs the same steps, see 7.4):

```text
wait: a FLUSH or FUA waiter exists, or pending_bytes >= commit_soft_bytes (256 KiB),
      or 5 s elapsed and some state is dirty, or checkpoint_due()
FLUSH/FUA waiters: run the FLUSH procedure below (force batches tagged <= target, then capture)
if checkpoint_due() or the estimated transaction size > free space of any replica ring:
    checkpoint(); continue                                              (4.5)
capture, under state_lock_ exclusive, O(dirty zones + dirty indexes), no encoding:
    cut = completed_seq
    covered = min(cut, min over zones(oldest_unrepresented_seq) - 1)
    for each dirty zone: take L5, snapshot fields, swap journal_tail/pending_sums with empty buffers
    for each dirty index: swap pending_changes; copy the context pointer
    release everything
encode the groups from the swapped buffers (no locks)
barrier: flush every data flush domain written since the last barrier; wait
write: all replicas of all groups with FUA, in parallel; wait
durable: committed snapshots := captured; durable_lsn := last; durable_seq := covered;
         band_allocator.durable_owner := captured owners; wake waiters with target <= durable_seq
error: poison the array (2.7); every waiter and every later request gets errc::io
```

**Coverage rule** (findings 1 and N1). `durable_seq` advances only to `covered`: the highest
completion number such that every request completed up to it is represented in the captured state.
`oldest_unrepresented_seq` of a zone is derived, never latched. It is the tag of the head of the
zone's batch FIFO (5.1): the lowest completion number held by any staged or in-flight batch, or ∞
when the FIFO is empty. Bytes in the RAM tail are representable unless a batch precedes them; in
that case the head batch's tag is lower than theirs anyway.

**FLUSH procedure.** Let `target = completed_seq` when the FLUSH is submitted. Then repeat:

1. Force submission of every batch, in every zone of the array, whose tag is ≤ `target`.
2. Wait until those batches complete.
3. Request a capture, and wait for it to become durable.

Stop when `durable_seq ≥ target`. Batches whose tags are all > `target` never block the FLUSH, so a
sustained writer staging new stripes cannot starve it. Tail bytes covered by the FLUSH can still be
sealed into a newer batch after the drain (case c). That batch carries their old completion numbers
as its tag, so the next round submits it. Sealing always consumes the oldest tail bytes first, so a
zone needs at most two rounds.

A spontaneous commit can never satisfy a FLUSH whose writes are still in RAM, whichever volume they
belong to. Reset drops its zone's staged batches together with the data and recomputes the field.
Finish drains them. Neither can leave a stale value behind (5.4).

Group commit: FLUSHes that arrive during a commit share the next capture. One transaction is in
flight at a time.

Bounds:

- Admission blocks at `commit_hard_bytes` (4 MiB) of pending state. The block happens before the
  request takes `state_lock_` (rule R6).
- A transaction is at most `commit_hard_bytes + logical_max_active * stripe_bytes()`, split into
  groups of `group_max_bytes`.
- If a transaction would not fit the free space of every ring it is destined for, the capture becomes
  a checkpoint (4.5). A 4 MiB test ring therefore never overflows; it just checkpoints more often.

Commit runtime (S1-5, `meta/journal`):

- `journal_transaction` packs entries in order into groups of at most `group_max_bytes`; an entry
  never spans groups, and its payload is bounded by a limit the caller sets.
- `journal::commit(store, txn, barrier)` checks first that every copy fits its ring (`errc::no_space`,
  nothing written, the caller checkpoints), and that the store holds this epoch's checkpoint: store
  sequence equal to the epoch, the same membership epoch and roster size, and the region inside the
  auxiliary area (`errc::invalid`, nothing written). So a `restart_epoch` whose checkpoint failed, or
  a checkpoint or maintenance publication that `restart_epoch` did not follow, can never put groups
  where recovery would not look for them (J4). It then encodes every copy, runs the barrier callback once,
  and writes each member's copies with **one** FUA write: the copies of one transaction are adjacent
  in each ring. A one-group commit is therefore exactly `replicas` FUA writes plus the barrier's
  flushes; the journal issues no flush of its own. Any failure of the barrier or of a write poisons
  the journal (`errc::io` from then on) and the store (`checkpoint_store::poison`).
- The member I/O goes through `checkpoint_store::write_auxiliary_fua` and `flush_members`, which need
  `writable()` and run on the members in parallel.
- `restart_epoch` takes the descriptor a checkpoint published (`next_epoch`): same incarnation,
  region and placement, a larger epoch, LSNs that do not go back.

Native commits before the contract switch (S1-7c and S1-7d, `stripe_array::commit_zones`):

- A request still completes only after its commit. The commit is one transaction with a
  `zone_delta` per zone changed since the last durable commit: the tail and the shard CRCs of the
  newly sealed stripes, read back from the checksum overlay. A tail that only grew since the last
  commit is an append patch at the committed length; sealed stripes or a new generation replace it.
  Open zones are journaled as `closed`, or `empty` when they hold no data.
- Stripes are written with their member flush before the commit. Tails reach their slots only at
  checkpoints (S1-7d): every checkpoint writes each tail changed since the durable one, as a page of
  that checkpoint, to the slot T2 gives it. The journal barrier has nothing left to flush. A 4 KiB
  tail-only append on RAID5×4 costs 2 FUA writes and no flush or slot write (S1-7c: 4 member
  flushes for the tail-slot barrier, plus the same 2 FUA writes).
- The commit is a checkpoint instead when the array has no epoch writer yet, a ring is half full,
  the transaction does not fit, or the checksum overlay is due (4.5). Until S1-8a1 a zone that
  released a band (reset, remap) also forced a checkpoint, so that B1 never depended on journal
  state; S1-8a1 journals releases like any other change (below).
- `stripe_array::checkpoint()` writes an administrative checkpoint.
- Block maps (S1-7e) publish deferred like the checksum tree. A translated write applies its map
  change to the map's overlay before the zone changes, and the commit carries it as an `index_delta`
  in the same transaction (J3); `index_apply` is one transaction of its own. A full overlay (J7)
  checkpoints the committed state and retries, and a map overlay that is due (4.5) makes the commit a
  checkpoint. Each checkpoint captures every deferred index except one publishing its own root
  (membership repair). A map's dirty limit is `min(4096, arena pages)`. Stripes of an indexed write
  whose members share the metadata flush domain are written unflushed; the journal barrier flushes
  the metadata members and reads them back (the checkpoint path keeps `dependent_writes`). A
  translated 4 KiB RAID5x4 write is one transaction of 2 FUA writes and no flush (it was a checkpoint
  of 8 member flushes).
- **Journaled band releases (S1-8a1).** Every path that frees a band (reset, `ensure_band` remaps,
  including `repair_zone`'s) commits a `zone_delta` whose `band_after` drops it, in the request's
  one transaction; none forces a checkpoint. A reset or remap on RAID5×4 is one transaction of 2 FUA
  writes and no metadata flush, and reclaim resets the released band right after it. Maintenance
  scratch installs and rebuild progress still publish checkpoints (4.7.4) until S1-17.
  - **Durable owner.** The durable owner of a band is its owner in the state an assembly would
    reach now: the durable checkpoint with every durable transaction of its epoch replayed, in
    order. `band_allocator::durable()` runs after every durable commit, journal transaction or
    checkpoint, so its durable view is exactly that state; it is neither the checkpoint payload
    alone nor the union of every band the checkpoint and the epoch's transactions name. B1 reads:
    a band is reset only when that state does not own it (and neither does the live state, and no
    I/O is pinned on it). A band a durable transaction released is free even though the durable
    checkpoint still names its old zone, because no assembly can use that checkpoint without the
    transaction: J2 makes it durable on every replica, so one survives within the failure budget;
    proof of loss (4.6 step 3) refuses an assembly whose later groups prove it durable; its epoch's
    rings are rewritten only after a newer checkpoint, which no longer names the band, is durable
    (J4), while a torn checkpoint leaves the old certificate with untouched rings; and maintenance
    publications replay the same rings again (J5b, J5c). Conversely, a band a durable transaction
    acquired is durably owned although no checkpoint names it yet.
  - **The one exception** is `accept_journal_loss` (forced, read-only, reported). Any other lost
    transaction rolls a zone back to an older state that is still consistent, whose bytes are still
    on its band. A lost release is the one case where the state before the gap can point a zone at
    a band that was reset, or reset and reused, since. Reads stay safe: every read path already
    checks shard CRCs (`read_stripe`, `read_stripe_range`, the fragment cache and the RAID0 path), so
    a reused band's foreign bytes are refused as `errc::corrupt`, and a reset band that was not
    reused is behind the zone's sealed count (4.6 step 6) and reads as unavailable. The zone's data
    is lost either way, as the loss the assembly reports. The checkpoint-on-release policy would
    have avoided this one case, at a checkpoint per reset or remap; S1-8a1 accepts it for a forced
    read-only mode.
  - **Why not the union.** Treating every band the checkpoint or any transaction of the epoch names
    as durably owned would hold a released band until the next checkpoint. Spares would then turn
    over only at checkpoints: two remaps between checkpoints would exhaust the two reserved spares,
    and `allocate` would need a checkpoint on demand. With the replayed state, a release frees its
    band as soon as its transaction is durable, exactly as the forced checkpoint did, so the
    reserved-spare guarantee of 5.4 is unchanged.
  - **Reclaim, `ensure_band` and spares.** `transfer` still refuses to hand a band whose release is
    not yet durable to another zone, and `allocate` takes only bands free in both views. At run
    time a band therefore never leaves one zone and joins another inside one transaction, and a
    remap's old band stays durably owned until the remap's transaction is durable; `reclaim` then
    resets it. A remap's new band is pinned while it is copied and live-owned from allocation, so
    reclaim never resets it before its transaction; if that transaction is cut, replay leaves the
    band unowned and the writable assembly reclaims it after its recovery checkpoint (4.6 step 7).
    `reserved_spares` counts free bands in both views, so a released band counts again from the
    moment its transaction is durable.
  - **Replay** checks ownership per transaction, not per entry (4.3: `band_after` "must not be
    owned by another zone after the transaction"). The sink records the band each zone held when
    the transaction began; when the group with `txn_end` is applied, `journal_replay::apply` calls
    `replay_sink::end_transaction`, which releases every band a zone left, then hands every band a
    zone took to it, and fails with `errc::corrupt` when a band would end owned by two zones. Only
    then do the owners become durable, so a release and an acquire of the same band in one
    transaction replay in either entry order and across groups. Merge keeps only ended
    transactions, and replay asserts that none is left open after the last group.
  - **Audit.** F10's B1 audit (`band_test.cpp`) derives the durable owners at every physical reset
    from a read-only assembly of the durable images, which replays the journal; it reads the
    replayed zone table, not the allocator. The checkpoint-payload audit of S1-7b fails as soon as
    releases are journaled.

The contract switch (S1-8a2) under the single array mutex, before S1-11:

- A write or append completes after its stripes are written to the members' volatile caches and
  its tail is in RAM; it commits only when it is FUA (`fua` on `write`, `append`, `write_volume`,
  `append_volume` and `frontend_request`), or always in the D8 build. `index_apply` completes in
  RAM too. `flush()` commits when some completion is not durable and issues nothing otherwise.
  Every completion is represented in the captured state (no staging yet), so `covered` is the cut
  and one round ends the FLUSH procedure.
- The barrier flushes each flush domain some member's data was written to since the last barrier,
  once. A checkpoint skips the domains it shares with a metadata member, whose flush precedes its
  certificate. The dependent-write path (`checkpoint_store::dependent_writes`) is gone: indexed
  writes are written like any other. Remap copies, rebuild and maintenance still write durably.
- Reset and finish set `busy` and commit synchronously; under the array mutex no request observes
  `busy`. Open and close complete without a commit.
- The 5 s timer runs only in `tick()`, never at the end of a public call, so the simulator fault
  suites stay deterministic; the ublk lab calls it from its maintenance loop. `close()` checkpoints
  when anything is pending or the epoch holds groups, then refuses mutations; the destructor issues
  no I/O. After a poison, requests, `flush()`, `tick()`, `close()`, administration and job steps
  fail with `errc::io`; after `close()`, administration and job steps fail with `errc::read_only`.
  `close()` of an array that cannot write while completions are pending fails with
  `errc::read_only` instead of reporting a clean shutdown. Any commit failure poisons the array,
  whether it fails before any I/O (validation, capture) or in it.
- A checkpoint records an open zone as `closed`, or `empty`, as a `zone_delta` does (2.2).
- A write that fills a zone finishes its physical bands at once, before the commit that makes the
  zone full. After a crash before that commit, the recovered zone is not full but its bands are:
  the next stripe write to it finds them misaligned and remaps (`ensure_band`), so the recovered
  data stays readable below `sealed` and nothing is written to a finished band.
- `scrub()` commits first, so it never compares a slot with uncommitted RAM state (4.7.4).
- Until S1-8b, `storage_pool` and `block_volume` keep "durable on completion" by calling `flush()`
  after each native mutation they issue.

The lock split (S1-11) replaces the single array mutex with the locks of 6.1 and adds the commit
thread (7.4). A capture takes, under L4 exclusive and each dirty zone's L5, only pointer swaps: the
zone's `journal_tail` and `pending_sums`, which completions fill (5.1), the tail CRC kept at completion,
each dirty index's coalesced changes and a copy of its context (at most 32 KiB), and the band owners
changed since the previous capture (`band_allocator::capture`). Encoding, the barrier and the FUA writes
run with L4 released, so foreground requests are admitted and complete during them; the counter
`stripe_concurrency_stats::overlapped` counts the admissions that did. One transaction is in flight at a
time (the commit lock). The invariants that the single mutex used to give for free hold as follows:

- **No pending index capture when a request stages (S1-7e).** `paged_index` captures still exist only
  inside `publish()`, and every checkpoint runs under the commit lock and L4 exclusive across its I/O
  (6.2). Requests stage index changes under L4 shared, so none ever finds a capture in flight; a full
  overlay (J7) makes the request release its locks, checkpoint, and install its completion again.
- **Reclaim after `bands_.durable()` (S1-8a1).** A journal commit makes durable only the owners its
  capture recorded (`band_allocator::durable(captured)`); owners that changed after the capture stay
  live-only until their own commit. A capture that a checkpoint supersedes hands its owners back
  (`restore`). Band ownership changes only under L4, so the checkpoint's `durable()` is exact. Reclaim
  claims a band once (checks B1 and pins it atomically under L6), resets it on every member that reports
  anything in it after the claim, and only then unpins it, so it can run inside a foreground request
  without L4 while no allocation takes a band that some member still holds. It pins a band it finishes
  and skips it unless the zone still owns it. A remap also checks that its new band is empty on every
  member before writing to it.
- **Every batch is synchronous (S1-9).** Each thread still waits for its own batch; completions are
  delivered to the submitting thread (7.1), so batches of the commit thread, of requests (reclaim, the
  close after a stripe write) and of jobs run on the same queues at once.
- **"Journaled ⇒ no overlay due".** The check moved to the capture: under L4 exclusive the commit
  checkpoints instead when the rings or any overlay are due, against exactly the state it captures.
  Changes staged after the capture belong to the next transaction, which checks again, so replay never
  rebuilds an overlay that was due when its transaction was captured.
- **J1.** A write marks its members for the barrier when its stripes have completed, at its completion,
  and the barrier takes the marks before it flushes; a write that completes after that is left for the
  next barrier, which its own transaction needs.
- **Coverage.** Completions are numbered under L8 while L4 is held shared; a capture holds L4 exclusive
  and records `completed` as its cut, so every request at or below the cut is represented in the captured
  state and `durable_seq` advances to the cut (no staging before S1-12b).
- **Poison wakes every waiter.** `poison()` sets the flag under L8 and notifies, so a FLUSH or an
  admission checking it under L8 never misses it; a busy zone's waiters wake when its owner clears
  `busy`, which every failure path does.
- **Commit timer.** A commit that leaves completions behind restarts the timer for them, so a steady
  writer gets one spontaneous commit per `commit_interval`, not two.
- **`busy` is observable.** A reset or finish holds it across its synchronous commit and reclaim, a
  remap across its copy, and (S1-12a) a zone operation or a first-band check while it drains the zone's
  tickets; writes hold tickets instead (5.2). Admission waits on the zone's `idle` without L4 (R1). A
  capture records a busy zone's completed fields.

### 4.5 Checkpoint and truncation

`checkpoint_due()` is true when any of these holds:

- some ring is at least 50 % full, or the next transaction does not fit;
- the overlay holds at least `min(dirty_page_limit, free_arena_pages / 2)` dirty pages;
- at a commit boundary, a deferred index reaches its optional
  `array_options::checkpoint_run_target` (S1.5-C). Preview the current
  overlay's nonempty nodes in allocation order, starting at the cursor's
  bitmap word and wrapping once. Count disjoint free extents without
  reserving slots or moving the cursor. A contiguous transfer split at
  1 MiB still counts as one extent. Skip this optional trigger when the
  inclusive logical leaf span fits in half the dirty watermark. All
  mandatory triggers take precedence. Zero disables this policy. The target
  is a hint, since a single batch can cross it before the next commit;
- 30 s have elapsed with commits;
- an administrative operation, job publication, membership change or `close()` asks for one;
- a writable assembly needs its first one (J4).

**Invariant (S1-7e).** A transaction is journaled only when no deferred overlay is `checkpoint_due`;
otherwise the commit is a checkpoint (`stripe_array::commit_zones` asserts it). Replay rebuilds the
overlays in batches that need not match the requests' (split entries, coalesced changes), so it is not
admitted against the request limits: `paged_index::apply_deferred` takes an explicit
`deferred_source::replay`, on writable and read-only assemblies alike, and is bounded by the arena
only. The invariant keeps every replayed overlay one that the recovery checkpoint can capture.

The procedure runs on the commit thread:

1. Capture as in 4.4, under `state_lock_` exclusive: pointer swaps only, plus the zone table, which
   is fixed-size, at most 1024 records.
2. Outside the lock, encode the payload, the dirty index pages (`paged_index::capture`) and the tail
   slots of zones whose tail changed since the durable checkpoint (slot rule in 4.7.3).
3. Barrier: flush every data flush domain.
4. Run `checkpoint_store::publish_with_pages(pages, commit(payload))`. This is the existing protocol,
   unchanged.
5. On success: `paged_index::checkpoint_durable`; free the retired slots; the durable state becomes
   the captured state; `durable_seq := covered`; rings restart at offset 0 with
   `epoch := new store sequence` and `next_lsn := last_lsn + 1`.

Memory (S1-7d): step 2 encodes every changed tail at once, so a checkpoint holds at most
min(zones, 1024) × `tail_record_size()` of tail records beside the RAM tails, plus the copies
`checkpoint_store::commit` makes to coalesce adjacent pages into runs of at most 1 MiB.

`scrub()` reads the current epoch's rings twice: once for the replica check (4.7.4) and once to
replay the committed tail patches. Merging the two reads is a later optimisation.

A checkpoint supersedes the whole log; groups are never truncated individually. The
`dependent_writes` / `shares_flush_domain` path is removed in S1-8a.

### 4.6 Replay

`stripe_array::recover()` replays after `decode()`. It also runs again after every
`checkpoint_store` maintenance publication (4.7.1).

1. **Decode** the checkpoint. Do not recover tails yet (4.7.3). Open the indexes in deferred mode.
2. **Per-member scan** (`journal_format::scan_member`, shared core). Read the ring from offset 0 in
   1 MiB chunks. A group is accepted when all of these hold:
   - the header CRC is valid;
   - magic, format, incarnation, epoch and journal membership epoch match the descriptor;
   - the slot equals this member's roster slot;
   - the replica index matches `replica_slot`;
   - `prev_on_member` equals the previous accepted LSN on this member, or a resync rule below
     applies.

   If the header is valid but the payload CRC fails, the LSN is recorded as *damaged here*, the scan
   skips the padded length, and the chain continues.

   If the header is invalid (a latent sector error, for example), the scan **resyncs**. It advances in
   4 KiB steps, but only within `group_max_bytes` past the invalid position: the next group of an
   intact log must start inside that window, and the normal log end must not cost a full-ring scan
   at every assembly (nit N6). A candidate is accepted only when all of these hold:

   - the header CRC is valid **and** the payload CRC is valid;
   - epoch, incarnation, journal membership and slot match;
   - `replica_slot(lsn, replica_index)` equals this slot;
   - its LSN is greater than the last accepted one.

   Its `prev_on_member` is then accepted as a gap marker: the LSNs in the gap are unknown on this
   member. If no candidate is found in the window, the member's chain ends there. That is the normal
   case at the log end, and it costs at most one window of reads.

   Resync is safe because within an epoch a ring only grows from 0, and every writable assembly
   starts a new epoch (J4). So any same-epoch header found further on belongs to this epoch's history.

   Scan details (S1-4, `journal_format::scan_member`):
   - The scan reads through a `group_source` callback: the 4 KiB block at each position, then the rest
     of the group in one read. The runtime serves these reads from its 1 MiB chunks.
   - A read error (`errc::io` or `errc::unavailable`) in a header block counts as an invalid header;
     in the rest of the group it makes the copy *damaged here*.
   - A CRC-valid header that fails any acceptance rule, including `prev_on_member` or an LSN that does
     not exceed the last accepted one, makes its position invalid, so the scan resyncs.
   - The resync candidates are the positions `X, X + 4 KiB, …, X + group_max_bytes` (inclusive, because
     the next group of an intact log can start exactly at `X + group_max_bytes`), clamped to the
     region. `X` itself is a candidate, so a header whose only fault is its `prev_on_member` becomes a
     gap marker in place.
   - Accepted groups are reported as chained, damaged or resynced. A scan of an empty ring, or past the
     log end, reads at most `group_max_bytes + 8 KiB` of headers.
   - **Durable evidence.** The scan also reports the largest `durable_through` of every header it read
     that passed `decode_header` and `check_header`, accepted or not: a resync candidate rejected for a
     torn payload, or a header rejected off the chain, still proves what was durable when its group was
     formed. Proof of loss uses this value, not only the accepted records (review round 3, finding 1).
   - Limit: two consecutive invalid groups whose combined size exceeds the window end a member's
     chain, and the scan never reads that member's later headers. Another replica supplies them within
     the failure budget. With a single surviving copy (RAID0, single, or a degraded mirror), proof of
     loss cannot see them either.
   - Memory: a scan record is 32 bytes (`lsn`, `offset`, `durable_through`, `payload_bytes`, flags,
     acceptance), and a member yields at most `region_bytes / 4 KiB` of them: at most 8 MiB per GiB of
     ring per member, plus one `group_max_bytes` scratch buffer.
3. **Merge** (`journal_format::merge`). Starting at `next_lsn`, take each LSN in order. A group needs
   at least one undamaged copy. All undamaged copies must agree on the payload bytes and on the
   header fields marked "shared" in 4.2; disagreement is `errc::corrupt`. Stop at the first LSN with
   no undamaged copy, and drop a trailing transaction that has no `txn_end`.
   - **Proof of loss.** If any accepted header has `durable_through ≥` the missing LSN, an
     acknowledged transaction is gone. Assembly fails with `errc::corrupt`. Only
     `assemble_options::accept_journal_loss` (an explicit force flag, CLI `--accept-journal-loss`)
     allows a read-only assembly of the state before the gap, and that assembly reports the loss.

   Merge details (S1-4, `journal_format::merge`):
   - The input is the scan of any subset of the roster slots, so a degraded assembly merges the
     survivors.
   - Every copy the scan accepted undamaged is re-read through the same `group_source` and verified
     again: header CRC, `check_header`, the scanned LSN and size, and the payload CRC. A copy that cannot
     be read, or no longer verifies, counts as damaged and is skipped; the next copy takes its place.
     Only two copies that both verify and still differ are `errc::corrupt`.
   - The shared fields compared are flags, incarnation, epoch, LSN, `durable_through`, journal
     membership, `payload_bytes`, `payload_crc`, `entry_count` and `replica_count`, taken from the
     re-read headers; decoding already fixes magic, format and the reserved bytes. Payload bytes are
     compared without the padding.
   - Damaged copies are never compared, but their `durable_through` counts for proof of loss: the
     header CRC vouches for it. So does each member's durable evidence from the scan.
   - The `durable_through` baseline is `next_lsn - 1`. `merge` reports `loss` and the groups
     `[next_lsn, end_lsn)` of complete transactions. Each `merged_group` (88 bytes) lists every copy
     that verified, in member order, so apply can fall back to the next one. There is at most one per
     LSN that has a verified copy, so never more than the scans' records together. `check_loss` turns
     a proven loss into the `errc::corrupt` refusal, so the force flag can still read the state before
     the gap.
   - `merge` does not decode entries; apply does, with `entry_reader` or `validate_payload`.

   Runtime details (S1-5, `journal_reader`):
   - Every read goes through chunks of 1 MiB (the whole region when it is smaller). The scans, the
     merge's re-reads and apply's payload reads each go forward through every slot's ring. Per slot,
     the first `cache_bytes / (members × chunk)` chunks are retained once read (`cache_bytes` defaults
     to 64 MiB per array); beyond them each slot keeps one streaming chunk. So a log within the budget
     is read from the device exactly once, and beyond it the merge and apply each re-read only the
     part past the retained chunks.
   - A chunk that cannot be read whole is marked bad, and each request inside it is read on its own,
     so a latent sector error affects only the copies it touches. A missing member
     (`errc::unavailable`) is not read again.
   - Memory: the retained chunks plus one streaming chunk per slot; one scan buffer of
     `region_bytes / 4 KiB` records, after which each slot keeps only its own records (the 4.6 step 2
     bound); merged groups for exactly the run of LSNs from `next_lsn` that have an undamaged copy;
     two `group_max_bytes` scratches.
   - `next_free_lsn` is one past the highest LSN of any accepted record, of the merged log, of the
     durable evidence (`durable_through`) and of any header the reader saw that passed
     `decode_header` and `check_header`, rejected resync candidates included. The recovery checkpoint
     starts the next epoch there, so no LSN is reused, not even one of a dropped transaction.
4. **Apply** (`journal_replay::apply`, shared core, `result<void>`), in LSN order. Each entry is
   validated against the replay state: generation, `sealed_before`, tail offset and resulting CRC,
   index slot and context CRC. Band ownership is checked once per transaction, not per entry
   (S1-8a1): the core no longer checks it, and calls the sink's `end_transaction` after the group
   with `txn_end`. Every sink, including a future kernel one, must enforce there that no band ends
   the transaction owned by two zones (4.3). Application goes through a `replay_sink`, a table of
   function pointers plus a context:

   ```cpp
   struct replay_sink {
       status (*zone)(void*, const zone_delta_view&);
       status (*sums)(void*, std::uint32_t zone, std::uint32_t first, std::span<const std::uint32_t>);
       status (*index)(void*, const index_delta_view&);
       status (*end_transaction)(void*);  // S1-8a1: band ownership, per transaction
       void* context;
   };
   ```

   The core validates and sequences; `stripe_array` implements the sink on its zone table and
   `paged_index` overlays.

   Apply details (S1-7c, `meta/journal_replay`, shared core):
   - The sink also answers the replay state of a zone (generation, sealed count, band, tail length),
     so the core checks `generation_before`, `sealed_before`, the zone and band ranges, a state that
     is never open, the tail bounds and, for a replaced tail, its CRC. The sink checks the CRC of an
     appended tail. Band ownership is checked, and becomes durable, once per transaction, as it does
     at run time (S1-8a1, 4.4): the core calls the sink's `end_transaction` after the group that
     carries `txn_end`.
   - Each zone whose tail or generation the journal changed takes tail version
     `checkpoint version + 1` when its tail is not empty (T2), and the recovery checkpoint of a
     writable assembly writes it to that slot as a checkpoint page. Until then (a read-only
     assembly), `scrub()` checks the referenced slot plus the committed patches (4.7.4).
   - Step 5 (S1-7d) keeps the append patches of a zone whose base is the referenced record, with the
     length and CRC after each, and reads the record only after the last group.
   - An assembly that accepted a journal loss also refuses `begin_replacement` and `step_rebuild`,
     whose maintenance publications would write.
   - A geometry whose largest `zone_delta` (a full zone's sums and a tail one block short of a stripe)
     does not fit one group is refused at creation (`errc::invalid`) and at decoding
     (`errc::corrupt`).
   - The force flag is `array_options::accept_journal_loss`, and `stripe_array::journal_loss()`
     reports an accepted loss. The CLI flag is not wired yet.
5. **Tails.** For each zone whose final tail was not fully supplied by the journal (no entry, or only
   append patches), read the tail the checkpoint references (`recover_tail`) and apply the patches in
   order, checking each resulting CRC. Zones whose generation changed or whose tail was replaced in
   the journal never read their old slot.
6. **Physical reconciliation.** For each zone with a band, compare each member's pointer with
   `sealed * unit`:
   - Ahead (stripes submitted but not committed): set `needs_remap`. The remap runs in the background
     (5.4).
   - Behind, or finished while the zone is not full: also `needs_remap` (as delivered by S1-13, 5.4): such
     a member cannot take the zone's next stripe either, and the copy rebuilds its shards from the others.
     A pending rebuild target is skipped: it holds nothing of a zone it has not received yet.
7. **Writable assembly**: write the recovery checkpoint (a new epoch) **unconditionally**, even if
   nothing was replayed. Only then reclaim unowned bands (B1) and accept requests. A crash during this
   checkpoint replays the same epoch again, because the rings are untouched (J4). **Read-only
   assembly** keeps the replayed state in RAM and writes nothing.

Recovery I/O per member is the used log plus one resync window when the log fits the retained chunks,
and at most `used + window + 2 × (used − retained)` otherwise. With the default budget the bound of
`region_bytes` per member holds for rings up to `64 MiB / members`; a full 1 GiB ring that is half
used reads up to about 1.5 GiB (13, open question).

### 4.7 Interactions

#### 4.7.1 Membership changes and degraded assembly

`checkpoint_store::writable()` requires every member to be present and healthy (`healthy_`), so a
degraded array can neither commit nor checkpoint. Replacement and repair go through
`checkpoint_store` maintenance, which publishes the *old* payload plus a suffix, and
`step_rebuild` then calls `decode()` (stripe_rebuild.cpp). The rules (finding 2):

- **J5a.** A writable array performs a full FLUSH, then a checkpoint, immediately before
  `checkpoint_store::begin_replacement` or `begin_repair` (finding N4). From S1-12b on, that means:
  1. close admission (new writes wait, R6);
  2. run the FLUSH procedure of 4.4 until every zone's batch FIFO is empty and no ticket is in
     flight;
  3. checkpoint;
  4. call the store.

  Admission reopens only after J5c's recovery checkpoint. As delivered (S1-12b): steps 1–2 are the
  exclusive section of a job that changes members or bands (5.2, S1-12b), and writes are refused while
  the store's maintenance publication runs, because the array cannot write; `native concurrency
  replacement` starts a replacement under load.

  Any `recover()` on a live object (J5c, `step_rebuild`'s former `decode()` call) first asserts
  `covered == completed_seq`, meaning no completed request is unrepresented. Otherwise it fails with
  `errc::invalid` and poisons the array instead of silently discarding RAM state.
- **J5b.** A degraded array replays into RAM, read-only. The descriptor's `journal_membership` field
  names the roster the rings were written under. Groups are validated against that field, not against
  the store's current membership epoch. A publication that changes the roster therefore does not
  invalidate the old rings: survivors keep at least one copy of every group within the failure budget.
- **J5c.** After every maintenance publication (`step_maintenance` returning true, or
  `assemble` finding a completed one), `stripe_array` runs `decode()` and replay again, from the same
  epoch's rings, now including the new members' empty rings. It then writes the recovery checkpoint
  **before** any group, any rebuild progress publication or any foreground write.
- `step_rebuild`'s existing `decode(); attach(...)` call becomes `recover(); attach(...);
  checkpoint()`.

#### 4.7.2 `paged_index`: deferred publication

Embedded indexes (the checksum table and block maps) gain a deferred mode. Standalone indexes stay
immediate.

```cpp
enum class index_publication : std::uint8_t { immediate, deferred };
struct index_capture {
    byte_buffer root;
    std::vector<checkpoint_store::auxiliary_page> pages;  // owned buffers
    std::vector<std::uint32_t> retire;                    // freed once this checkpoint is durable
};
void apply_deferred(std::span<const index_change>, std::optional<byte_buffer> context);
result<index_capture> capture(std::uint64_t next_sequence);
void checkpoint_durable(const index_capture&);
std::size_t dirty_pages() const;
```

- The overlay is keyed by `(level, prefix)`, and `get()` consults it before `load()`.
- During capture, dirty nodes are encoded children-first into slots that are free in the durable
  bitmap, not taken earlier in this capture and not pending retirement. Page format and the RFC 0016
  validity rules are unchanged.
- **J6.** A slot retired while checkpoint N is in flight is freed only after checkpoint N+1 is
  durable.
- **J7.** The run-time dirty limit bounds the overlay that replay can need, to `dirty_page_limit`
  plus one in-flight capture.

#### 4.7.3 Tails: slot rule and monotonic versions

`manage_locked(reset)` currently resets the whole `zone_mapping` (`z = {}`), so `tail_version`
returns to 0 and the next tail can land in the slot the durable checkpoint still references
(finding 3). The new rules:

- **T1.** `tail_version` is monotonic per logical zone across resets. Reset changes the generation and
  empties the tail but keeps the version.
- **T2.** A checkpoint writes a changed tail with version `durable_version + 1`, which by parity is
  the slot the durable checkpoint does **not** reference. If several checkpoint attempts fail, they
  rewrite that same slot, never the referenced one.
- **T3.** Before S1-7d, per-request tail records (today's `persist_tail`) also follow T1 and T2, with
  "durable" meaning the last durable checkpoint. In those increments every `zone_delta` carries the
  full tail (`tail_offset = 0`), so replay never needs the checkpoint's slot for a zone the journal
  touched.
- Slots and record format are unchanged (RFC 0004). Partial stripes never reach SMR, so RAID5/6 never
  does a parity read-modify-write.

#### 4.7.4 Rebuild, relocation and scrub

- `step_rebuild` and `repair_membership_step` keep their logic. Their `publish(zones_)` calls become
  synchronous checkpoints until S1-17.
- **Tails in scrub and rebuild** (finding N2; lands with S1-7d). Today both `scrub()` and the last
  step of `step_rebuild` call `recover_tail(i, z, z.tail.size(), crc32c(z.tail), true)` against the
  *RAM* tail. `repair_tail_member` writes the RAM tail into slot `z.tail_version % 2`. Once tails
  reach slots only at checkpoints, the RAM tail can differ from the slot, so these become:
  - `scrub()` verifies the *referenced* slot on every member against the durable checkpoint's
    `(tail_version, length, CRC)`. It then checks that applying the zone's committed journal patches
    reproduces the committed tail. It never compares a slot with uncommitted RAM bytes.
  - `step_rebuild`'s per-zone completion first writes a checkpoint, so the zone's current tail
    becomes the referenced version (T2 writes it to the non-referenced slot on all members, targets
    included). It then runs `repair_tail_member` from the **referenced** version's record, which is
    built from the checkpoint's state, never from the RAM tail.
  - `repair_tail_member` never writes the slot the durable checkpoint references unless the record
    it writes is byte-identical to the referenced one (same version, length and CRC).
- Rebuild targets receive replicas like any other member from their enrollment checkpoint on (J5c).
  `pending_target` still keeps reads off their data shards.
- Band remaps (`ensure_band`, maintenance scratch bands) publish through `zone_delta.band_after`; the
  old band stays durably owned until that commit (B1).
- `scrub()` re-reads every copy of every group of the current epoch. Payloads and shared header
  fields must match across copies, and every copy must be valid. Repair writes a checkpoint; groups
  are never rewritten in place.

### 4.8 Invariants

- **J1** A group is written only after every member write it references has completed and been
  covered by a completed member flush.
- **J2** A transaction counts as durable only when all its groups are durable on all their replicas
  and every earlier transaction is durable. `durable_seq` advances only to the coverage defined in
  4.4.
- **J3** An `index_delta` is captured only in a transaction whose `zone_delta`s include every native
  byte its values reference. Indexed zones bypass staging; cross-group translated writes commit their
  data group first.
- **J4** No group is written in an epoch whose checkpoint certificate is not durable on every current
  member. Every writable assembly writes a new checkpoint before its first group.
- **J5a–c** Membership rules (4.7.1).
- **J6, J7** Index slot retirement and the overlay bound (4.7.2).
- **J8** Replay writes nothing. A writable assembly then writes exactly one recovery checkpoint and
  afterwards only B1-safe band reclaims and background remaps.
- **T1, T2, T3** Tail rules (4.7.3).
- **B1** A band, zone or segment is reset or reused only if neither the in-memory state nor the
  durable state (the durable checkpoint with its epoch's durable transactions replayed, 4.4)
  references it and no I/O is pinned on it. The one exception is rebuild's reset of a zone's own
  band on a rebuild **target** member (`step_rebuild`, sources phase) before recopying it: that
  zone is not yet done for the target, whose shards are pending, so no state reads them. The array
  asserts that the zone owns the band in both views first.

## 5. Write path

### 5.1 Runtime zone state

```cpp
// src/array/stripe_internal.hpp (runtime only)
struct zone_runtime
{
    std::mutex lock;                         // L5; never held across I/O or commits
    std::condition_variable idle;            // waiters for !busy
    bool busy = false;                       // reset, finish, remap or drain in progress
    zone_mapping current;                    // completed state: generation, state, band, sealed, tail
    // Last durable snapshot:
    std::uint64_t committed_generation = 0, committed_tail_version = 0;
    std::uint32_t committed_sealed = 0, committed_tail = 0, committed_band = no_band;
    zone_state committed_state = zone_state::empty;
    byte_buffer journal_tail;                // tail bytes for the next zone_delta (4.4)
    std::vector<std::uint32_t> pending_sums; // bounded by commit_hard_bytes
    std::uint64_t admitted_bytes = 0;        // includes staged and in-flight bytes
    write_ticket* first = nullptr;           // intrusive FIFO, in-order completion
    // S1-12b: staged and in-flight batches in zone order. Each batch carries `tag`, the lowest
    // completion number of any request whose bytes it holds (bytes moved in from the tail included).
    // oldest_unrepresented_seq() == (batches.empty() ? UINT64_MAX : batches.head()->tag). It is
    // derived on demand, never stored, so it cannot go stale (finding N1).
    batch_fifo batches;
    std::uint64_t tail_oldest_seq = UINT64_MAX; // lowest completion number among RAM tail bytes
    bool dirty = false, needs_remap = false;
};
```

`zones_` becomes `std::unique_ptr<zone_runtime[]>`, mutated in place (S1-7b). Admission validates
before mutating, and mutation failures poison the array, so no rollback copy is needed. A poisoned
table may hold changes that were never committed, so S1-7b already brings forward the read side of
"poison ⇒ EIO" (2.7) from S1-8a: every read, report, index lookup and scrub of a poisoned array fails
with `errc::io` until reassembly.

### 5.2 Admission, staging and full-stripe aggregation

1. **Budget.** Reserve the request's bytes from `writeback_bytes` and wait if `commit_hard_bytes` is
   exceeded. Both waits happen before any lock (R6).
2. **Admission** (`state_lock_` shared, then L5).
   - If the zone is `busy`, release the locks, wait on `idle`, and retry.
   - Check lease, generation and WP. For an append, assign the LBA from `admitted_bytes`.
   - Check capacity and the **logical** open and active limits. Devices such as the HC620, and the
     test geometry `{512, 512, 512, 0, 0}`, may report `max_active = 0` (unlimited). The array then
     enforces `logical_max_active` from the payload (defaults in 3.3: `max_active - max(1, h)` when
     the device reports a limit, 128 otherwise). This also bounds RAM tails to
     `logical_max_active * stripe_bytes()` (≤ 64 MiB) and the transaction size (4.4).
   - Compute `joined = tail + request`, the k new full stripes, and the new tail.
3. **Stripes.** Encode the k stripes. Without staging (before S1-12b, for FUA writes, for indexed zones
   and in the D8 build), submit them now, one write per member per band, in ticket order, at most
   `zone_write_depth` writes in flight per member band. With staging (S1-12b), append them to the
   open batch at the FIFO tail. The batch's tag is lowered to the smallest completion number among
   the request and any tail bytes sealed into it (`tail_oldest_seq`). A batch is closed and submitted
   when it reaches `zone_batch_bytes`, when a FLUSH or FUA forces it (4.4: every batch tagged
   ≤ target), at finish, or after the 50 ms staging timer. Reset discards it (5.4).
4. **Completion.**
   - A staged request completes immediately. `admitted_bytes`, the open batch and the RAM tail
     advance, `completed_seq` increments, and `tail_oldest_seq` is set if the request left bytes in
     the tail and it was ∞.
   - A non-staged request completes when its member writes complete (step 5).
   - Its tail bytes are appended to `journal_tail` at that moment.
5. **Member write completion**, in ticket order per zone. Seal the stripes in `current`, append their
   CRCs to `pending_sums` and the checksum overlay, and set `dirty`. If the stripes belong to a
   batch, pop that batch from the FIFO head once all its writes have completed; this is the only way
   the derived `oldest_unrepresented_seq` moves forward. Release pins and budget.

As delivered in S1-12a (no staging yet, so the contract is S1-8a's):

- **Tickets.** A write or append is admitted under L4 shared and L5 against the state every admitted
  write leaves (the last ticket's, or `current`), encoded there, queued in the zone's ticket FIFO and
  its member writes submitted, all under L5, so they reach the queues in zone order (one request per
  member, split at the 2 MiB adapter limit). Submission never blocks; an inline queue executes on submit,
  so in inline mode the simulated write runs under L5. Encoding under L5 was a deviation until S1-14 made
  parity cheap, and S1-14 resolves it by cost rather than by moving the encode: per full stripe of 64 KiB
  units, the encode, the shard CRCs and the copies into the member runs now hold L5 for 39–107 µs on one
  core (RAID6×4 to ×10; it was 186–979 µs), and the shard CRCs, not parity, are now the larger part.
  L5 is one zone's lock and a 1 MiB request costs each HDD member milliseconds, so this stays. Moving the
  encode out of L5 (reserve the ticket and its tail under L5, encode unlocked, submit in zone order) is
  not trivial and is left until the HC620 runs (S1-20) show contention on a zone.
  The submitting thread owns the ticket: its member writes complete on that thread (7.1),
  which checks them (on_commit readback; a band close when no later ticket is in flight) once the ticket
  heads its FIFO, and installs it under L4 shared and L5 (5.2 step 5). The installer also installs every
  following ticket whose writes were checked, whoever owns it; each owner then finishes its own (FUA
  commit, reclaim of a filled zone, budgets, the view's `done`), in submission order.
- **Band checks.** A zone's first stripes on a band since assembly, a reset, a move of its band, or a
  job that changes members or bands (replacement, rebuild, maintenance, repair) run `ensure_band` once,
  with the zone busy and drained; later tickets trust their own submitted pointer (7.2). A first band is no longer committed synchronously: the commit after the write makes it durable,
  and a crash before it leaves the band unowned; the next first-band allocation of a writable assembly
  resets it before anything takes it (B1). A misaligned band is no longer remapped here: the check marks
  the zone `needs_remap` and the write waits for the remap job (5.4, S1-13).
- **Budgets** (7.3, R6): before L4 a request waits for `queue_depth` member write slots (one per piece of
  a member run, so member writes per member stay within it), `writeback_bytes` of what its ticket holds
  at most (every member run, sized for the stripes it may seal, plus a tail), and `commit_hard_bytes` of
  pending journal state, which a commit empties (inline mode runs it on the waiting thread). A request
  larger than a whole budget runs alone. A thread that waits for admission, a budget, a busy zone, a
  drain or the jobs lock (L3d) meanwhile completes its own tickets, and one that waits for a commit
  completes them first, so nobody waits for a thread that waits for them. The run buffers are taken
  from the pool before any lock. F8 does not exercise the budgets (removing the wait passes it); the
  pipeline cases do.
- **Prefetch** (R4): after submitting, the request reads the checksum and block-map pages its
  installation will stage, with no zone lock. The installation stages them resident only
  (`deferred_source::resident`); a page evicted since is read after releasing L4 and L5, from keys copied
  under L5 (another thread's ticket may be installed and freed once they are released), and only after
  two such misses does an installation read a page under L5.
- **Ending.** A thread's finished tickets are unlinked before their completions run, so a `done` that
  submits again cannot change the list being walked. A thread that finds its requests abandoned (another
  thread met a cut) quiesces the engine itself, then poisons the array, then frees them.
- **API** (7.5): `stripe_array::open_view(id)` returns a `volume_view` over a volume, or over the whole
  array for an empty id. Writes and appends are pipelined; reads, FLUSH and zone operations complete in
  `submit`. `write_zeroes` is not supported yet. The synchronous wrappers share the ticket path
  (`submit_write`, then the caller's progress) rather than calling `run`.

As delivered in S1-12b (staging; the second contract change of 2.7):

- **Batches are tickets.** A batch is a `write_ticket` without an owner request, tagged with the lowest
  completion number it holds. While `staged` it is its zone's FIFO's last entry and belongs to the zone;
  the thread that closes it submits its member writes and owns it from then on, so it completes on that
  thread (7.1) and holds an operation like a request in flight. Installing it seals its stripes, takes its
  tail and marks the zone dirty, but takes no completion number: its requests completed when they were
  staged. The installed state (`current`) is therefore exactly the representable prefix of 5.3, and
  `oldest_unrepresented_seq` is the lowest tag of any batch in the FIFO, computed under L5 at each capture
  (`covered_cut`), never stored.
- **Staged requests.** A write that is not FUA and changes no index (J3), outside the D8 build and with
  `array_options::staging` on, completes in `submit`: its stripes are encoded into the zone's open batch,
  or a new one, and its tail into the batch's. A tail-only write whose zone has nothing in flight completes
  in `current` directly. A non-staged write closes the open batch first, so it installs after it. A batch
  is closed when it reaches `zone_batch_bytes` (at most 1,024 stripes, the limit of one write's checksum
  changes), when its zone fills, when a FLUSH or FUA forces it, when its zone drains (finish, open, close,
  a band check), under `writeback_bytes` or `queue_depth` pressure once the waiting thread has nothing of
  its own in flight, and by the staging timer (below). Its run buffers come from the pool under L5 and
  grow by doubling up to the batch size, copied.
- **Staging timer** (part b). A batch that has waited `staging_interval` (50 ms, at most 24 hours) is
  written by the commit thread, which checks every interval while anything is staged and completes the
  batches itself, or in inline mode by `tick()` before its spontaneous commit. The timer writes a batch
  only once it heads its zone's FIFO, so its writer waits for its own device I/O alone, never for another
  thread's ticket whose owner may be waiting for the commit thread (review); a batch behind one waits for
  a later check. A batch heading its FIFO waits at most about two intervals with a commit thread, and in
  inline mode until the next `tick()` (the ublk lab ticks every 100 ms, in every export). The commit thread is also woken when the first batch is charged and when a
  change follows a capture with none, so a batch installed by another thread starts the commit timer.
- **Budgets.** A staged request releases its bytes once staged. A batch's buffers count against
  `writeback_bytes` from their allocation (under L5, without waiting: the next admission waits for them),
  so open batches are bounded by the budget plus one batch per admitting thread. A batch keeps one
  `queue_depth` slot per 2 MiB piece of its member runs, lent by the requests it holds from the slots they
  reserved before any lock (their stripes never add more pieces than their own runs would have); the rest
  they release. Staged and in-flight pieces together therefore stay within `queue_depth`, so a FLUSH over
  many zones never has more member writes in flight per member (`peak_member_writes`, part b).
- **Reads and reports** see completed requests: the installed stripes from the members, then the bytes of
  every FIFO entry up to the last batch, and its tail, copied from RAM under L5 (8). Reports give that
  completed write pointer and state.
- **FLUSH** (`wait_durable`): rounds of force (`submit_staged`), wait (`wait_batches`) and a capture taken
  after them (`commit_round`; in threaded mode the commit thread runs a capture requested by number).
  `stripe_concurrency_stats::flush_zone_rounds` counts the rounds in which one zone held a batch tagged at
  or below the target, and a FLUSH that would need a third round for a zone fails with `errc::invalid`.
  FUA writes, reset and finish use the same procedure. Spontaneous commits (`tick()`, the commit thread's
  timer and `commit_soft_bytes`, and the `commit_hard_bytes` wait) force nothing, and are skipped when no
  change but staged completions happened since the last capture. A requested capture carries its waiters'
  target, so the commit thread skips one a job's checkpoint already covered.
- **Reset** waits for the zone's submitted entries, then drops a staged batch with its data (N1b): the
  zone takes the batch's logical state first, so the open and active counts stay right. Every other zone
  operation writes the batch.
- **J5a** (4.7.1): every exclusive section writes the staged batches after admission closed and the
  requests drained, except volume leases, the fragment cache and paused job steps. A FLUSH and a request
  under write-back pressure submit batches outside any operation, so after taking L3e and L4 exclusive the
  section checks that no operation and no FIFO entry is left, and drains again otherwise (S1-12b review).
  A thread that waited for its batches ends the ones another thread installed (`finish_own`), so no
  operation outlives its FLUSH; on a poisoned array a thread ends its own tickets before it throws.
- **Sync wrappers** (`write`, `append`, `write_volume`, `append_volume`) complete the thread's own batches
  before returning: nobody else can (7.1). A `volume_view` user progresses them with `poll()`.
- **Reclaim** remembers the band and generation it last found finished on every member and does not report
  them again, so a zone switch no longer reports every full zone (a timing-model cost of S1-12a).

- **HC620 retest (S1.5-C).** The Linux zoned adapter advertises 16 MiB queued writes within one
  zone. Each ticket splits its member runs at the smallest current member limit. A regular adapter
  still limits the entire set to 2 MiB. The ring accepts one contiguous descriptor write at a time
  per band. A synchronous fallback uses `write_run` for the larger pieces. A partial failure still
  poisons the array without retry. The 2 MiB admission charge above stays in force even for a
  combined request. Reads and the ordinary single-command write API keep their original limits.
  At assembly, when all adapters support larger runs, the default logical batch is the data width
  times the minimum of 16 MiB, the shared member limit and one quarter of the write-back budget
  divided by the physical member count. If that minimum is at most 2 MiB the original default
  applies. An explicit batch size still takes precedence. No on-disk field changes.

- **Lab** (part b). `lab::native_write_buffer` is removed: native and XFS exports write through array
  staging, `--native-batch-mib` sets `zone_batch_bytes`, the lab's maintenance loop drives `tick()`, and a
  FLUSH or FUA on the paired metadata export flushes the whole array, realtime data included.

Deviation: the tail tag of 5.2 step 3 is conservative here, because a batch's installation also installs
its tail (a covered tail sealed into a newer batch costs a second round).

### 5.3 What a capture records

A zone delta covers the *representable prefix*: the sealed stripes whose member writes completed,
plus the tail only if no staged stripe precedes it. Coverage (4.4) accounts for the requests left
out, so only spontaneous commits ever record less than the completed state, and no FLUSH is ever
satisfied by them.

### 5.4 Destructive operations and recovery remap

| Operation | Order |
|---|---|
| `manage(reset)` | Take L5. Set `busy`, release L5, wait until the zone has no tickets in flight, then under L5 discard every never-submitted batch, empty the FIFO, the tail and `tail_oldest_seq` (finding N1b), and set the new generation (T1 keeps the version). Release L5, run a **synchronous commit** with no zone lock held, then reset the band via the band allocator (B1), then clear `busy`. |
| `manage(finish)` | `busy`; force-submit and complete every batch, so the FIFO is empty; set `full`; synchronous commit; finish the physical bands; clear `busy`. |
| `ensure_band` remap | `busy`, then L5 released. Allocate a spare band that is free in both views (B1); copy and verify with no lock held; install `band_after` under L5; let the next commit make it durable; clear `busy`. The old band is reclaimed only after `durable_owner` changes. |
| Block GC (`step_gc_locked`) | Before `native_manage(victim, reset)`: `pool_->flush()` when pool-backed (data groups, then the anchor). For a single array, the reset's synchronous commit already covers the copies. |
| Pool migration (`step_move_locked`) and balance | Flush the destination group before the catalog commit that points to it. The catalog commit, already flushed, happens before the source reset. |
| Cross-group translated write (`storage_pool::write_indexed`, group ≠ 0) | The data write runs as FUA in its group, then the map change is applied in group 0 (J3). |

Recovery remap cost (finding 11). Every zone with submitted but uncommitted stripes needs a remap after
a crash: up to 256 MiB per member per zone, and up to `logical_max_active` zones.

- **Spare reservation.** v8 validation keeps `physical_zones - logical_zones ≥ 2` spare bands. The
  band allocator never lets foreground allocation take the last spare, so a remap always has one.
- **Background remap** (S1-13). After recovery, a remap job walks the zones with `needs_remap`, one
  band copy quantum at a time, under the same budget as rebuild. Reads are never blocked: the old band
  stays valid below `sealed`. The first write to such a zone raises its priority and waits on `idle`.
  It does not fail with `no_space` while a reserved spare exists.

As delivered (S1-13):

- **Marking.** A writable assembly marks, after its recovery checkpoint, every zone that is not full and
  whose band some member holds at another pointer than `sealed * unit` or finished (4.6 step 6; one zone
  report per member). Behind is treated like ahead: a member missing shards cannot take the next stripe
  either. J5c's recovery checkpoint marks again, skipping pending rebuild targets, and a write's first-band
  check (5.2) marks a zone whose pointer moved since (a job, a device) instead of remapping it inline. `needs_remap` lives under L5 and the
  count of marked zones under L8 (`stripe_array::pending_remaps`).
- **The job** (`remap_step`) holds L3d, the job lock, for one quantum and no longer, so remap, rebuild and
  maintenance quanta never overlap and every member or band change happens between two quanta. It takes the
  boosted zone first, then the lowest marked zone, sets it `busy` (it never takes a busy zone or one with
  tickets; requests wait before admission, so a marked zone has none), allocates a spare as
  `scratch_owner`, so the spare is never durably owned before it is installed (B1), and copies
  `max_bytes / unit` stripes per quantum: the old band is read under L4 shared like any read (6.2), the spare
  written and closed with no lock. Then it verifies the copy the same way, and installs `band_after` under the
  commit lock and L4 exclusive and commits it at once (one journal transaction), so the old band is released
  durably and reclaimed before the next zone takes a spare: one spare suffices for any number of marked zones.
  A quantum that finds the zone's band, generation or sealed count, the members or the spare changed restarts
  the zone. A failure to read the old band, write the spare or verify the copy fails the zone, not the array:
  the spare goes back (never durably owned), reads go on from the old band, and the zone's writes, opens and
  closes fail with that error until a reset, a finish or a reassembly; the job goes on with the other zones.
  Only a failure to install or commit poisons. An array that cannot write (a replacement started) makes the
  job give its zone and spare back and wakes every waiting request, which then fails its admission.
- **Drivers.** The commit thread runs quanta back to back after the commits due, plus one after every
  commit while a zone is boosted, so steady FLUSH traffic cannot starve it. When nothing could be done (L3d
  held by a job, the zone busy for a moment) it retries 5 ms later (`remap_retry`), or at once when a mark,
  a boost, the end of an exclusive section or the end of a busy marked zone re-arms it (a flag, so a re-arm
  during an attempt is kept). It only `try_lock`s L3d, because a job holding L3d may be draining requests
  that wait for a commit, and it never drains a zone or waits for a ticket. A quantum on the commit thread
  also reclaims (one report per member plus the resets B1 allows) and, at a zone's start, may wait for a
  reclaim of another thread that is resetting the only free band: that is one zone reset, with nothing of
  the commit thread's own in it. Inline mode runs one quantum per `tick()`; `step_remap(max_bytes)` runs one
  for callers that drive jobs themselves.
- **Writes** to a marked zone are not admitted: they leave their operation (so a job's drain never waits
  for them), complete their own tickets, and wait (`await_remap`). A reset or finish needs no copy: it drops
  the mark (when the job holds the zone, the job first abandons its copy at its next quantum) and releases
  or finishes the band as usual (B1). Open and close change no band and go ahead, keeping the mark. Threaded mode boosts the
  zone (`remap_boost`), wakes the commit thread and waits for a remap to end; inline mode, or a commit thread
  that stopped, runs the job on the calling thread under L3d until the zone is done, finishing the zone in
  progress first; the threaded wait is also bounded (100 ms) as a backstop. `wait_idle` returns at a marked
  zone instead of waiting for the job's `busy`. Reads never
  look at the mark. `stripe_concurrency_stats::remaps` and `remap_waits` count both.
- **Spares.** Every remap takes a spare as `scratch_owner`, like maintenance scratch. A zone's first band
  leaves free the reserved spares that no scratch-owned band holds yet, so a remap in progress does not make
  a foreground first band fail, and foreground allocation still never takes the last spare. Remaps run one
  at a time. The job drops maintenance scratch when it starts a zone, as a foreground remap did, and a
  relocation does not allocate scratch while the job holds a zone: the spares and the active-zone headroom
  of 3.3 are the remap's first. `step_maintenance` then returns false without progress, after closing
  admission and draining like any job step; a caller that loops on it in inline mode must drive the remap
  job too (`step_remap` or `tick()`).
- **Budget** (open question 13, decided): the job shares rebuild's budget. A quantum is at most
  `max_bytes` (default 1 MiB, rebuild's default) per member and runs under L3d, so remap, rebuild and
  maintenance I/O is one quantum at a time; a boosted zone gets quanta back to back.

- **Optional adoption** (S1-18). A `stripe_intent` entry, logged by any commit after stripes are
  submitted, records their CRCs. Recovery may then *adopt* stripes whose every member shard verifies
  against the intent (they belong to completed requests, so 2.2 allows them) and skip the remap.
  Deferred until the background remap is measured.

### 5.5 Verification policy

From S1-8a, `stripe_verification::on_read` is the default for all layouts: CRCs are checked on every
read. `on_commit` readback remains an explicit option for tests and the D8 build. Checkpoint pages
keep their readback, which is rare.

Parity is checked only where it adds information (S1-14). Every sealed shard's CRC32C is recorded when
its stripe is sealed (5.2 step 5) and is durable with the stripe (`sums`, 4.3), so a shard that matches
its CRC holds the bytes that were sealed, and 2.2 promises only those. A **normal read** therefore reads
the data shards it needs, checks their CRCs and never reads or re-encodes parity (8). Parity is checked
by **scrub** (every shard of every stripe, then a re-encode), by a **degraded read** after a CRC mismatch
or an unavailable member (the reconstruction from `data_members()` shards is checked against every
other shard present), and by rebuild, maintenance and remap copies, which read through the same
reconstruction. A shard damaged so that its CRC still matches (probability 2⁻³² for random damage)
passes a normal read and is found by the next scrub; checkpoint payloads are checked by their payload
CRC after decoding.

## 6. Concurrency

### 6.1 Locks and order

Acquire in increasing rank only.

| Rank | Lock (actual member) | Protects | Across device I/O |
|---|---|---|---|
| L1 | `storage_pool::block_transaction_mutex_` | pool roster vs translated transactions | yes (sync block layer) |
| L2 | `block_volume::mutex_` of a **user** translated volume | one translated volume | yes |
| L3 | `storage_pool::mutex_` (becomes `std::shared_mutex`) | pool state; foreground I/O shared, administration exclusive | yes |
| L3c | `block_volume::mutex_` of the **pool catalog** volume (`pool_catalog`) | catalog writes from `storage_pool::commit`, which holds L3 | yes |
| L3d | `stripe_array` jobs lock (`concurrency::jobs`, S1-11) | administration and jobs, one at a time; held while admission closes and requests drain | yes |
| L3e | `stripe_array` commit lock (`concurrency::commit`, S1-11) | the one commit or checkpoint in flight, the journal writer | yes |
| L4 | `stripe_array::state_lock_` (`concurrency::state`, a writer-preferring `ranked_shared_mutex`) | zone table shape, volumes, index directory, capture cut | **never** (deviations in 6.2) |
| L5 | `zone_runtime::lock` (ascending index if several) | one zone's runtime fields | **never** |
| L6 | `band_allocator::mutex_` | `live_owner`, `durable_owner`, `pins`, spares, physical open/active accounting | never; physical commands are queued and issued after release |
| L7a | `index_state::stage` (S1-11) | one embedded index's overlay change and its recorded changes, applied together | never |
| L7 | `paged_index::mutex_` | tree, overlay, cache | only cold page loads (R4) |
| L8 | `journal_pending::mutex_` | `completed_seq`, coverage, waiters, dirty-index set | never |
| L9 | io queue inboxes | | never; no callbacks while held |
| — | `io::buffer_pool::mutex_` (S1-12a) | the kept aligned buffers; an unranked leaf, nothing is taken under it | never |

The catalog volume has its own rank, L3c, because `storage_pool::commit` writes it while holding the
pool lock. A user volume's L2 is always taken before L3.

### 6.2 Who takes what

- **Admission and member-write completion**: L4 shared, then L5, then L6, L7, L8 as needed. Memory
  only.
- **Capture and checkpoint capture**: L4 exclusive, then each dirty zone's L5 briefly, then L7 and L8.
  Only pointer swaps. Encoding, barriers and writes happen after release.
- **Reads**: L4 shared and L5 to snapshot `{band, generation, sealed, CRCs or tail copy}`, then I/O
  with no locks, then a generation and band check.
  - On a generation change (a racing reset), the read is redone against the new state, which means
    zeros or new data. It does not return an error.
  - On a band change (a remap), it is redone against the new band.
- **Administration**: L4 exclusive for the in-memory change, then a synchronous checkpoint without L4.

As delivered in S1-11 (deviations to revisit):

- Foreground requests (writes, appends, zone operations, index changes, reads) count as operations.
  Administration and jobs take L3d, close admission, wait until no operation is in progress (J5a's drain,
  without staging yet), then take L3e and L4 exclusive and keep them across their I/O: rebuild and
  maintenance quanta, scrub, replacement, index creation and checkpoints. Remaps (5.4) take L3e and L4
  exclusive across their copy, without the drain, until S1-13 moves them to the background (5.4: the copy
  now holds only L3d, and L4 shared for its reads of the old band, like a read; `repair_zone` still remaps
  synchronously inside its drained section). Every
  checkpoint holds L3e and L4 exclusive across its I/O, which is what keeps index captures invisible to
  requests (4.4); 4.5's lock-free steps 2–4 remain to do.
- A write holds a ticket, not `busy`, across its member writes (S1-12a, 5.2).
- Reads kept L4 shared across their member I/O until S1-15. Since S1-15 they hold L4 shared only for
  the snapshot: each zone's installed fields and RAM bytes and the pin on its band, together under L5
  (L6 under L5, as `install_band` takes them), and the shard CRCs of every stripe to read; the member I/O runs with no lock, and the read is redone when the
  generation or band changed (above). After 8 redone attempts one keeps L4 shared across its I/O, as
  before, so a read always progresses. The read keeps its operation, so the devices, the jobs' state and
  the zone table's shape hold still; a capture, a reset's commit or a remap's install no longer waits for
  a read's I/O, and the pin keeps a released band from being reset under it (B1).
- Everything a job may change and a request reads without L4 (the volume map, leases, devices, the
  rebuild and maintenance state, the zone table's shape) changes only in a drained exclusive section.
- Admission budgets (`commit_hard_bytes`, `writeback_bytes`, `queue_depth`, R6) arrived with S1-12a.
- A write's installation holds L4 shared and L5 while it stages its checksum and block-map changes; since
  S1-12a it stages only cached pages, which the request prefetched with no zone lock (5.2).
- A cut (a simulated power cut or a backend fault) makes `io::engine::abandon_all` drop every thread's
  requests, not only the batch that met it; the other batches fail with `errc::io` and the array is
  poisoned, as after any power cut.
- Draining is fair since S1-12a: a job closes admission only once every request that waited while the
  previous job held it closed has entered. Job pacing remains for S1-12b.
- The commit thread starts with the array whenever `threads` is set, including on an assembly that is
  not writable yet; it does nothing until requests complete.
- F8 as delivered (`native concurrency *`, `tests/array/concurrency_test.cpp`) runs seven threads on a
  threaded array over seeded `sim_queue`s for RAID5×4, RAID0×4 and RAID6×5: four appenders with
  occasional FUA, a zone whose appends race resets and a reader, a reader that accepts only bytes some
  write produced, and a FLUSHer with a latency watchdog. A power cut taken under the simulator's lock
  while they run must recover, per zone, a prefix holding every flushed byte; a final FLUSH and a cut of
  every cache must keep everything. Two cuts are taken per run; at each, the zone that races resets must
  recover a generation between the last completed reset and one in flight, and, when no reset crossed
  the cut, the same flushed prefix. Every physical reset of a band is audited against the durable state
  (B1, `durable_bands`). The rank check aborts on any violation, and the cases run under ThreadSanitizer
  in CI. `native concurrency interleavings` holds threads at `array_options::test_hook` points for
  deterministic interleavings: a reclaim's claim against a first-band allocation, a FLUSH during a
  commit, a write completing between a barrier's flushes and its FUA writes, a capture superseded by a
  checkpoint (`restore`), a commit-thread failure waking a FLUSH with EIO, and one spontaneous commit per
  interval. The read retry on a racing reset (6.2) became observable with S1-15: `native read races` and
  `native read remap race` hold a read at the `read.issued` hook while a reset or a remap installs, and
  fail when the retry is removed. Replacement started under load (J5a with admission closed) arrived with
  S1-12b as `native concurrency replacement`; with staging on by default, F8's appenders stage and every
  run checks that no FLUSH took more than two rounds for a zone.

### 6.3 Rules

- **R1** No thread holds L4 or L5 while waiting for device I/O, a commit or a checkpoint. Long
  per-zone operations use `busy` instead (5.4).
- **R2** I/O completion callbacks may take L4 shared, then L5–L8, and never wait.
- **R3** Remap, reset, finish and drain set `busy` under L5, release it, and reacquire it only to
  install results. Captures can always take L5 of a busy zone; they record its committed or current
  fields, which are consistent under L5.
- **R4** Cold `paged_index` loads remain under L7, on the maintenance-mode block path or for cold
  checksum pages.
- **R5** Debug builds wrap L3–L8 in a `ranked_mutex` that asserts the order on a thread-local stack.
  As delivered (S1-11), L3d–L8 are ranked in every build, release included (`base/ranked_mutex.hpp`;
  about 2–7 ns per uncontended acquisition); a violation runs a handler that aborts by default. A
  `try_lock` is recorded but not checked, as it never waits. L1–L3c stay plain mutexes. A tree
  publishing its own root (membership repair) calls the publisher after releasing its own L7, so the
  checkpoint's captures of the other trees never nest L7. The one sanctioned suspension
  (`lock_rank_suspension`) is the tests' B1 audit, which assembles a separate array inside a device call
  of the audited one.
- **R6** Waits for the admission budget or for `commit_hard_bytes` happen before L4.

### 6.4 Pool and block

- `storage_pool` foreground I/O holds L3 shared during its synchronous array call.
  `storage_pool::flush()` flushes groups 1..n, then group 0. Dependencies point only from the anchor
  to data groups, so there are no cycles.
- `block_volume` keeps L2 per translated transaction. It gains parallelism only across volumes and
  through `prepare_read`.

## 7. Asynchronous I/O: the `io/` module

The dependency order becomes `base <- raid, device <- io <- meta <- array <- pool <- block`.

### 7.1 Interface (shared core, freestanding)

```cpp
// include/tau/shora/io/io.hpp
namespace tau::shora::io
{
enum class opcode : std::uint8_t { read, write, flush, zone_open, zone_close, zone_finish, zone_reset };
struct request;
using completion = void (*)(request&) noexcept;

struct request                           // caller-owned; owned by the queue from submit() to `done`
{
    opcode op = opcode::read;
    bool fua = false;
    std::uint64_t offset = 0;            // device bytes; zone index for zone ops
    std::span<std::uint8_t> data;        // caller-owned until `done`
    completion done = nullptr;           // runs on the queue's completion thread
    void* context = nullptr;
    status result{};
    std::uint32_t transferred = 0;
    request* link = nullptr;             // queue-private
};

class queue
{
public:
    virtual ~queue() = default;
    virtual void submit(request& r) noexcept = 0;   // thread-safe, never blocks, never fails for capacity
    virtual std::size_t reap(bool wait) noexcept = 0;
    virtual void stop() noexcept = 0;
    virtual std::uint32_t depth() const noexcept = 0;
    virtual const void* flush_domain() const noexcept = 0;
};
} // namespace tau::shora::io
```

Semantics:

- No ordering between requests. A barrier means waiting for the completions you depend on, then
  submitting `flush`.
- Completions are delivered to the submitter (S1-11): `done` runs on the thread that submitted the
  request, in a `reap` it calls on that queue, and a `reap` delivers only the caller's own requests, so
  any number of threads submit to and reap one queue at once. A submitted request completes exactly once, unless
  the backend abandons it (`stop()`, or a fault of a hosted backend: a simulated power cut or any
  exception that is not a device error). An abandoned request never completes and is never touched
  again. `reap` never throws (D11): a hosted backend records the fault in its engine
  (`io::engine::take_cut`, S1-9), and the hosted `io::batch` quiesces every queue of the engine and
  rethrows it.
- Sequential-zone writes are serialized by the issuer, `zone_write_depth` per member band. Zone
  operations keep their band order with those writes on every backend: the thread queue is FIFO, the
  io_uring queue joins a zone operation to its zone's write order (S1-10), and the simulated queue never
  executes a write or zone operation of a zone ahead of an earlier one of the same zone (S1-11).
- A short or failed write is never retried. The band's cached WP is invalidated.

### 7.2 Backends

| Backend | Notes |
|---|---|
| `uring_queue` (`src/io/uring_queue.cpp`, optional liburing) | One ring per physical device, set up with `IORING_SETUP_SINGLE_ISSUER`, and **one issuer thread** per ring. That thread is the only one touching the submission queue and the only one reaping completions. `submit()` from any thread pushes onto a mutex-protected intrusive inbox (L9) and wakes the issuer through an eventfd registered with the ring. Requests use O_DIRECT `READ`/`WRITE`, with `RWF_DSYNC` for FUA; flush is `FSYNC` with `DATASYNC`. Zone operations are blocking ioctls on a helper thread. |
| `thread_queue` | One worker per device calling the existing synchronous API. Fallback without liburing; gives file members concurrency. |
| `inline_queue` | Executes on `submit`, delivers completions on `reap` on the caller's thread. |
| `sim_queue` | Executes and completes, on a waiting `reap` of any queue of its engine, one of the caller's pending requests in a seeded order (the engine's seed); a reap may therefore complete another queue's request. A thread whose requests all wait behind another thread's earlier request of the same zone waits until that thread executes it. A `power_cut_event` is recorded in the engine, never thrown from `reap`. |

S1-9 delivers the hosted side as `io::engine` (one queue per device; `automatic` uses a
`thread_queue` only for devices with independent member I/O and inline queues otherwise) and
`io::batch`, which submits a set of requests, waits for all of them and never returns or throws with
one in flight. From S1-11 every member zone operation of the array (reclaim's resets, finishes and
closes, the close after a stripe write or a remap copy, rebuild's and maintenance's) goes through a
batch; foreground data writes go through the queues from S1-12a (tickets, 5.2), and reads through batches from
S1-15 (`io::batch::run_each`, every member at once, each request's outcome checked on its own).

B1 across backends (S1-8a1 review): a released band becomes reclaimable when its release transaction
is durable, so an asynchronous backend must submit a reclaim's zone reset only after that
transaction's FUA writes have completed on every replica, never merely after they were submitted.
`sim_queue` reorder seeds (S1-9) must cover a reset queued behind the release's FUA writes.

`linux_zoned_device`'s per-write `observe` report is replaced by a per-band submitted WP. It is
trusted after a successful report and invalidated on any error.

As delivered in S1-10 (deviations to revisit):

- The engine keys queues by device view, so a Linux member gets two rings, one for its metadata view
  and one for its data view, rather than one per physical device. Revisit when queues are keyed by
  flush domain.
- The issuer wakes through an eventfd read it keeps armed in the ring, not `io_uring_register_eventfd`.
- A request whose buffer, offset or length is not aligned to the logical block size runs on the helper
  thread through the synchronous adapter. Since S1-12a the journal encodes its groups, and tickets their
  member runs, into 4 KiB-aligned buffers from `io::buffer_pool`s (7.3), so both take the ring;
  `io::engine::paths()` counts the ring and helper writes.
- On a zoned device a zone operation joins its zone's write order (it waits for the zone's writes in
  progress and later writes wait for it), so the submitted WP is never stale.

### 7.3 Limits (`array_options`)

| Option | Default | Bound |
|---|---|---|
| `queue_depth` | 32 per member | ring size; from S1-12a the tickets in flight per array, so member writes per member (an admission limit). `io::queue::depth()` reports what a backend has in progress at once: 1 for inline and thread queues, the ring size, and for simulated queues the reorder window of each submitter's oldest pending requests (only zone order makes one thread wait for another's request) |
| `zone_write_depth` | 1 | in-flight writes per member band |
| `writeback_bytes` | 256 MiB (0 disables staging) | staging plus in-flight write buffers |
| `zone_batch_bytes` | min(8 MiB × data members, writeback / 16) or up to 16 MiB per data member on Linux zoned drives (5.2) | per-zone staging, at most 1,024 stripes (S1-12b) |
| `staging` (S1-12b) | true | false keeps S1-12a's write-through tickets; the pipeline tests use it |
| `staging_interval` (S1-12b) | 50 ms | a staged batch nothing closes is written after it (commit thread, or `tick()`) |
| `read_inflight_bytes` | 64 MiB | read-ahead in flight: a window beyond it is dropped (S1-15). Demand reads are charged but never wait; their buffers are bounded by the request size |
| `commit_soft_bytes` / `commit_hard_bytes` | 256 KiB / 4 MiB | pending journal state |
| `group_max_bytes` | 1 MiB | one group |
| `dirty_page_limit` | 4096 pages, lowered at creation to the checksum tree size (3.2) | index overlay; ≥ `2 * (levels + 1)`. Block maps use `min(4096, arena pages)` (S1-7e), not recorded on media |
| `stripe_cache_bytes` | 64 MiB | verified stripe cache |
| `readahead_streams` / `readahead_window` | 16 / 8 MiB | prefetch |
| commit / checkpoint timers | 5 s when dirty / 30 s | threaded mode only |
| `threads` | commit thread + one issuer per device | 0 = inline deterministic mode |

Request and ticket pools are sized from these limits when the array opens.

### 7.4 Execution modes and ownership

- **Threaded mode**: one issuer/completion thread per device and one commit thread per array.
- **Inline mode** (`threads = 0`, every simulator test): synchronous wrappers drive `reap` and the
  commit steps on the caller's thread. Spontaneous commits run at the end of a public call, after its
  locks are released, or on `tick()`.
- As delivered (S1-11): `array_options::threads` (default 0) selects the mode. In inline mode a FLUSH,
  a FUA write, a reset or finish and `tick()` run the commit round on the calling thread under the commit
  lock; concurrent callers share a round when it already covers them. In threaded mode one commit thread
  per array runs every round: it wakes for a FLUSH or FUA waiter, `commit_soft_bytes` (256 KiB)
  of pending journal state, or `commit_interval` (5 s) after the oldest uncommitted completion. A commit
  failure poisons the array and wakes every waiter with `errc::io`. `close()` stops the thread and commits
  on the caller's thread; the destructor stops it without issuing I/O of its own. Requests in both modes
  run concurrently on their callers' threads.
- After `power_cut_event`, the array may only be destroyed. Destructors issue no I/O. `close()`
  (commit, checkpoint, stop threads) is the only clean shutdown, and the CLI, `apps/lab` and `control`
  call it.

### 7.5 Asynchronous array API

```cpp
enum class volume_op : std::uint8_t { read, write, append, write_zeroes, flush, open, close, finish, reset };
struct volume_request
{
    volume_op op = volume_op::read;
    bool fua = false;
    std::uint64_t lba = 0;
    std::uint32_t blocks = 0;
    std::span<std::uint8_t> data;
    std::uint64_t result_lba = 0;
    status result{};
    void (*done)(volume_request&) noexcept = nullptr;
    void* context = nullptr;
};
class volume_view                        // from stripe_array::open_view(id); holds the lease
{
public:
    void submit(volume_request& r);       // may block only on the admission budget (R6)
    status run(volume_request& r);        // submit + wait
};
```

The existing `write_volume`, `append_volume`, `read_volume`, `manage_volume` and `flush` become
wrappers over `run`. `frontend_request` gains `bool fua`.

As delivered in S1-16 (`apps/lab/ublk_tags.hpp`):

- The native ublk export submits one `volume_request` per fetched tag, from the tag's queue thread, and
  polls the view on that thread: every 100 µs while anything is in flight, since nothing wakes it. A tag's
  `done` only records the completion. The queue thread commits the tag later, at most once, and copies
  read data to Linux at that point. Consecutive fetches of a tag use alternate request objects, so a late
  `done` from the previous fetch is ignored. The tag's buffer lives in a per-queue slot until `done`. If a
  request is still running when the queue is destroyed, which happens only when `quiesce()` failed, the
  whole slot table is kept for the process's life. WRITE_ZEROES becomes a write of zeroes; REPORT_ZONES
  and RESET_ALL are served on the queue thread. Coalesced and parallel reads (`batch`) are kept.
- **Deviation: FUA and FLUSH stall the whole queue.** A FLUSH runs `stripe_array::flush()` inside
  `start`. A FUA ticket's commit (`wait_durable`, via `finish_own`) runs inside the queue's poll. So
  during a commit no new tag starts and no completed tag is committed. Reads and non-FUA writes overlap
  only between commits.
- Pool and translated exports stay synchronous: `storage_pool` and `block_volume` have no
  `volume_request` API yet. All persistent exports advertise `UBLK_ATTR_VOLATILE_CACHE | UBLK_ATTR_FUA`,
  and neither in the D8 build. The device fails (2.7) when `stripe_array::poisoned()` is set on a
  native or single-array translated export. A pool export's device fails when its session fails:
  `pool_session::maintain` sets that on the main thread when any group is poisoned (or a maintenance
  step fails), and from then on every request of the pool fails with EIO, healthy groups' included.

## 8. Read path

- **Parallel member reads.** Per-member shard reads are submitted together. The degraded path
  (`read_stripe` reconstruction) runs on a CRC mismatch or an `unavailable` member.
- **Sources by region.** Below the committed sealed count, data comes from members. Staged stripes
  and the tail are served from RAM under the L5 snapshot. Beyond the completed WP, reads return zeros.
- **Verified stripe cache** (`stripe_cache`, replacing `fragment_cache`): sealed-stripe shards keyed
  by `(zone, generation, band, stripe, member)`, with an LRU byte bound.
- **Read-ahead.** A stream contiguous three times in a row gets a window that starts at 2 stripes and
  doubles up to `readahead_window`. Prefetch is charged to `read_inflight_bytes` and dropped when over
  budget.
- **RAID10.** Pick the copy whose member queue has fewer reads in flight, excluding pending targets.
- **Translated volumes.** The map page cache keeps its adjustable 4096-page cap.

As delivered (S1-15):

- **Snapshot, then I/O.** See 6.2. A read gathers the shards it needs from the cache, then reads the rest
  in one `io::batch` (one run per member of contiguous shards, at most `member_transfer`, members in
  ascending order) and checks each shard's CRC; a stripe with a mismatch or a missing member is decoded by
  `read_stripe`, itself one parallel batch (5.5 unchanged). RAID0 fails such a read.
- **Stripe cache invalidation.** Entries are keyed by `(zone, generation, band, stripe, data shard)` and
  carry the CRC they verified against; a hit needs the reading snapshot's generation, band and CRC.
  Sealed stripes never change within a generation, so: reset changes the generation, a remap, maintenance
  relocation or `ensure_band` move changes the band (`install_band`), rebuild and replacement (`attach`)
  and J5c's `recover()` clear the cache, staged batches and tails are never cached, and finish changes
  no sealed stripe. Reset and `install_band` also free the zone's entries at once. A cached shard was
  verified when read, so media damage after that stays hidden until the entry is evicted (a demand read
  drops a read-ahead shard it consumes to its end) or scrub finds it: scrub, rebuild, maintenance and remap
  copies read through `read_stripe`, never the cache. That is why the tests that edit media between reads
  (10.2: `native_stripe_verify_on_read` and two blocks of `joined_block_checkpoints`) set
  `stripe_cache_bytes = 0`. Only partial shards and read-ahead are inserted; `fragment_cache` and `enable_fragment_cache` are gone (prepared reads use the
  cache). The cache's mutex is an unranked leaf.
- **Read-ahead** refills once half the window is consumed. A
  stream's window is at most `stripe_cache_bytes / (2 × tracked streams)`, so ordinary windows together fit half
  the cache, and a read-ahead shard a demand read consumes is dropped: eight interleaved streams read 100%
  of their demand from the members (`native read cache`). A discarded window (a retry, an error) is read
  again. Prefetch shares the demand read's batch: reads stay synchronous. Read-ahead CRC lookups may load
  cold checksum pages under L4 shared (R4), like demand ones.
- **RAID10.** Demand chooses the eligible copy with fewer reads in flight, then the one whose
  last read ends at this start, then stripe parity. S1.5-C shares the read-ahead budget among
  sequential streams seen within the last `readahead_streams` observations. An isolated probe
  cannot permanently shrink the window. Refill on the half-window boundary. Over successive
  refills one idle, healthy member reads the first span and its partner prefetches the next span
  at the same relative offsets, with at least 1 MiB of work for the partner. Each span is bounded
  by half the sealed region, 256 MiB and one quarter of the per-stream cache share. Both reads
  share the pinned band, checksum snapshot and in-flight budget. A dropped or corrupt prefetch
  leaves normal demand handling intact. The lab uses an 8 MiB window, a 1 GiB verified cache
  ceiling and a 256 MiB in-flight limit for RAID10. Library defaults stay unchanged.
- **Liveness**: a read waits for no ticket, no commit and no job; only for L4 shared during its snapshot
  (writer-preferring, so behind a capture or a checkpoint's critical section) and its own I/O. Inline
  queues run under one engine lock, so a stalled device stalls every inline queue (unchanged).

## 9. Error model (D11)

- **S1-1** splits `base.hpp`:
  - `base/core.hpp`: literals, `errc`, `crc32c`, and checked arithmetic returning `result`. No
    `<stdexcept>`, `<string>` or `<vector>`.
  - `base/result.hpp`: `result<T>` and `status`. They hold `T` or `{errc, const char*}` and never
    allocate. `TAU_SHORA_TRY` propagates errors.
  - `base/byte_io.hpp`: a non-throwing `byte_reader` and `byte_writer`.
  - `base.hpp` keeps `error`, `require`, `encoder` and `decoder`, and adds `value_or_throw`.
- **Shared-core files in S1**: `meta/journal_format.*`, `meta/journal_replay.*` (sink callbacks,
  4.6), `io/io.hpp` and `array/stripe_plan.*` (stripe, tail and coverage arithmetic). They use spans,
  function pointers and caller-provided or fixed-capacity storage.
- **CI**: `scripts/check_core.py` compiles that list with `-fno-exceptions -fno-rtti` on clang and
  gcc, and rejects allocating standard headers.
- **Boundary**: runtime classes convert with `value_or_throw`. `power_cut_event` stays confined to
  hosted code: the simulator devices, the hosted io backends and `io::batch`, and the test rigs. The
  core `io::queue` interface never throws. Existing modules migrate later (PLAN item 9a).

## 10. Testing

### 10.1 Simulator changes (S1-2)

- `storage_device::write_fua`. `memory_device::write_fua` persists only that write.
- `power_cut_policy {drop_all, persist_all, prefix, random_subset}`, applied per device by
  `native_rig::fork(policy, seed)` and `test_rig::fork(...)`. The default stays `drop_all`.
- `memory_zoned_device::pointer_model {durable_at_submit (today), follows_data}`.
- `file_zoned_device` pointer records written without a per-write fsync and made durable by `flush()`.

### 10.2 Existing tests

**Kept green before the switch.** In S1-7a–S1-7e every request still commits before it returns.
`checkpoint_sequence()` keeps its name but means *durable commits*: it advances by exactly 1 for
every public mutation that commits, whether by a journal transaction or by a checkpoint chosen by
policy for that commit. So:

- the relative assertions in `native_stripe_stream_tests` (stripe_test.cpp:29–62),
  `checkpointed_block_test.cpp` (lines 282–775) and `advance_native_rebuild` (fixtures.hpp:301) stay
  valid;
- maintenance, replacement and rebuild steps advance it exactly when they publish, as today.

**Geometry (finding N3).** The scaled defaults of 3.3 keep every existing test geometry valid in
S1-7b with no fixture change:

- `native_rig` `{512, 32, 28, 2, 4}` keeps `logical_max_open = 2` and `logical_max_active = 3`,
  matching today's `active < max_active`, so tests with three active zones still pass;
- `native_tail_tests` (6 physical / 5 logical zones, `{512, 512, 512, 0, 0}`, stripe_test.cpp:521–526)
  gets `reserved_spares = 1` and the unlimited-device cap of 128.

S1-7b adds a unit test of the default table. No test geometry needs to grow.

**Writable reopen now writes a checkpoint (J4, nit N7).** From S1-7c, every writable assembly
advances the store sequence once and rewrites one certificate bank before its first request. Tests
that compare store sequences, certificate banks or media bytes *across* a reopen are rebased in
S1-7c:

| Test | Dependency on reopen | Rebase |
|---|---|---|
| `joined_block_checkpoints`, torn-certificate block (checkpointed_block_test.cpp:822–852) | takes `seq` from the writer object, derives the bank of *the write's* certificate, and copies the previous rig's bytes over it | the last certificate belongs to the store, whichever commit wrote it. S1-7c reads the store sequence with a read-only `checkpoint_store::assemble` after the writer closes and tears that bank; the oracle (old or new root; writable only when intact) is unchanged there. From S1-7e the write itself is a journal transaction, so see the S1-7e row below. |
| Fault loops that count `events` on a control rig and replay cut points (`native_faults`, `native_checksum_faults`, the replacement, maintenance, pool and block fault suites) | the open's recovery checkpoint now emits scheduler events before `act` | still deterministic, because control and cut both open writable. Cut points before the plan is set never fire; only the loop bound grows. No assertion change; noted so reviewers expect the longer runtime. |
| Read-only and degraded reopens (`joined_block_checkpoints` member-missing loop, `checkpointed_recovery_boundaries` read-only suffix) | none: read-only and degraded assemblies write nothing (J8) | unchanged |
| Within-object comparisons (`advance_native_rebuild`, maintenance_test.cpp:35/120, replacement_test.cpp:606/700, the checkpointed_block_test.cpp counters) | none | unchanged |

S1-7c also rebased tests whose premise the journal changes, without weakening their oracles: the
F10 tail-version check and `native_tail_tests` checkpoint before reading or corrupting the payload
and tail slots (the recovery checkpoint rewrites tails the journal supplied); `native_checksum_batches`
cuts every event of a large append, which is now one transaction instead of several page batches;
the format test compares the epoch with the store sequence; the timing-model smoke test expects
the journal's FUA writes. Two more cross-reopen comparisons count the recovery checkpoint: the
offline-growth refusal in `paged_block_test.cpp` counts events from the open on, and
`native-maintenance-file.py` expects a paused job step to advance only the store sequence.

`native_tail_tests` also calls `a.scrub()` directly after its appends (stripe_test.cpp:545). From
S1-7d that scrub follows the 4.7.4 rules: it checks the referenced slot plus committed patches, so
it passes without a checkpoint. The test's corruption step is rebased as listed below; until
`close()` exists (S1-8a), `checkpoint()` stands in for it. The F10 tail-version check keeps its
`checkpoint()` calls: from S1-7d tails and their versions reach the payload only at checkpoints.

Rebased in a specific increment:

| Test | Increment | Change |
|---|---|---|
| `joined_block_checkpoints` (checkpointed_block_test.cpp) | S1-7e | A translated write is a journal transaction: the 4Kn trace expects 2 FUA writes and no flush instead of 2 flushes per member; the torn-certificate block checkpoints after its write (`checkpoint()` stands in for `close()` until S1-8a), asserts the surviving store sequence (the previous one when every member is torn) and reads the journaled value whichever certificate survives, because the previous checkpoint's ring still holds the write; writable only when intact, as before; the dropped-page fence moves from the write to the checkpoint that writes the map pages. |
| `native_tail_tests` (stripe_test.cpp:498) | S1-7d | Tail slots are written only at checkpoints, so the test calls `close()` before corrupting slot 1, and its slot offsets follow T2. |
| Every test writing v5–v7 media or decoding old payloads, plus the `native-checkpoint` fuzz corpus | S1-7a | v8 only |
| `native_faults` (stripe_test.cpp) | S1-8a | "acknowledged append survives" becomes "append + flush survives; an unflushed append is absent, partially present as a prefix, or present". Reset and finish keep "acknowledged ⇒ durable". |
| `native_stripe_stream_tests`, `native_stripe_verify_on_read`, `native_stripe_large_run`, `fragment_and_writeback_tests` | S1-8a, S1-12b | durable-commit counts; from S1-12b part b they write through the array (staging, `flush()`, FUA writes, `on_commit` where the lab buffer read back) instead of `lab::native_write_buffer`, which is removed. `native_stripe_pipeline` tested that buffer's background batches and is removed with it. |
| `native_writeback_contract`, `joined_block_checkpoints`, `paged_checksum_width`, `native_checksum_scaling` | S1-12b | a stripe-completing write is staged: member writes and checksum entries are counted after a FLUSH |
| `native_pipeline_interleavings`, `native pipeline regression abandoned write` | S1-12b | they hold tickets or the lab buffer's batches at their member writes: write-through (`staging = false`) |
| `native_stripe_stream_tests`, `native_stripe_verify_on_read`, `native_stripe_large_run`, `joined_block_checkpoints`, `block_cache_tests`, `native_index_journal_tests`, the F7 rebuild crash in `replay_test.cpp`, `native_model_smoke` | S1-12b part b | D8 alternatives where they assert that a write completes without a commit or that unflushed data is lost: the D8 build commits every write and reads it back (2.5, 5.5). The whole suite now passes in the D8 build. |
| `native pipeline regression first band cut` | S1-12b | batches of one stripe (`zone_batch_bytes = 1`), so the first band's stripes reach the members before any commit |
| `native_checksum_faults` (checksums_test.cpp) | S1-8a | flushed pointer survives |
| `native_replacement_faults`, `native_replacement_foreground_faults` | S1-8a | flushed data survives; job state unchanged |
| `native_maintenance_preemption`, `native_maintenance_faults` | S1-8a | data assertions need a flush; job assertions unchanged |
| `pool_block_faults`, `physical_block_faults` (block_test.cpp) | S1-8b | flushed value survives; unflushed value is old, new or in flight |
| `paged_block_faults` | S1-8b | as above |
| `block_cache_tests`, `incremental_gc_tests` (cache_gc_test.cpp) | S1-8b | cache entries follow the in-RAM map; after recovery, a new attachment makes old entries unreachable (see finding 13 in 14) |
| `native_stripe_verify_on_read`, `fragment_and_writeback_tests`, `native_stripe_pipeline`, `native_stripe_large_run`, `joined_block_checkpoints` | S1-8a/8b | rebased I/O counts: zero flushes per unflushed write, one transaction per FLUSH |
| `native_pool_faults`, `pool_balance_tests`, `pool_balance_faults`, `live_pool_replacement_*`, `live_pool_lease_tests` | S1-8b | data needs a flush; administration and job state unchanged |
| Tests that write, leave scope and reopen | S1-8a/8b | add `close()` (a rig helper does it mechanically) |

Unchanged: device tests, standalone `paged_index` tests, `checkpoint_store` tests, RAID layout tests
and `physical_report_hot_paths`.

### 10.3 New fault matrices

| Id | Increment | Matrix | Oracle |
|---|---|---|---|
| F1 | S1-4 | Codec: byte flips in header and payload; tears at every 512 B; stale epoch, slot, incarnation and membership epoch; header-only corruption followed by valid groups (resync); replicas differing only in per-copy fields (accepted) vs. in shared fields or payload (corrupt); missing `txn_end`; proof of loss; RAID10 pair placement. Fuzz target and golden vectors. | exact classification |
| F2 | S1-5 | Raw commits: crash, torn, dropped and io_error at every event × 4 power-cut policies (8 seeds) × losses ≤ parity, for RAID0, mirror, RAID5 (3/4), RAID6 (4/5), RAID10 (4) | recovered ≥ last acknowledged; no partial transaction; repeated scans identical |
| F3 | S1-8a, rerun S1-12a/12b | Native volatile-cache loss over 3 zones (sub-stripe, multi-stripe, full zone, appends, FLUSH, FUA, reset, finish), a cut after every op and at every event, all policies, both pointer models, losses ≤ parity; then writable reopen, write, scrub. S1-12b adds a spontaneous commit with staged data followed by FLUSH; FLUSH on volume A with staged data on volume B (finding 1); a **sustained writer with a FLUSH every N writes**, asserting that each FLUSH completes within a bounded number of rounds (N1a); **reset with staged, never-submitted batches followed by FLUSH** (N1b); and FLUSH-covered tail bytes sealed into a newer batch after the drain (N1c). | 2.2 checked by an independent oracle |
| F4 | S1-7c | Checkpoint and recovery-checkpoint cuts; an epoch whose first transaction is torn on one replica and complete on another (finding 4); repeated recovery | J4, J8 |
| F5 | S1-6, S1-7e | Index overlay vs. `std::map` oracle across captures and cuts; J6; context patches | equality, no reachable page overwritten |
| F6 | S1-8b | GC reset, pool move, balance and cross-group writes with cuts at every event | 2.3, B1 |
| F7 | S1-7c, S1-8a | Crash, then member loss, then replacement **before any writable checkpoint**, with journaled flushed data (finding 2); the same with `begin_repair` of a stale member; writes and flushes during rebuild | J5a–c; every flushed write survives |
| F8 | S1-11, S1-12b | 4–8 threads, `sim_queue` reorder seeds, a TSan run (`--sanitizers=thread`), `ranked_mutex`; reset racing reads and writes; concurrent sustained writers and FLUSHers with a watchdog on FLUSH latency (N1); replacement started under load (J5a full flush, N4) | per-zone prefix; no lock-order assertion; TSan clean |
| F9 | D8 job | `native_faults`, `pool_block_faults`, `paged_block_faults` built with `per_request_durability=y` | acknowledged ⇒ durable |
| F10 | S1-7b, S1-7d, S1-8a1 | B1 property: random remap, reset and reclaim with cuts, never resetting a durably owned band (finding 5); a tail slot after reset with a crash before the certificate (finding 3) | the old checkpoint still assembles |
| F11 | S1-13 | Crash with uncommitted stripes on up to `logical_max_active` zones; background remap with cuts; writes to a zone waiting for its remap | no `no_space` while a spare is reserved; oracle |

### 10.4 Measuring progress without HC620 hardware

`benchmarks/native-model.cpp` (target `shora_native_model`) and `benchmarks/native-model.py` produce
JSONL. They do not touch `benchmarks/cmr/`.

- **Exact counters** (acceptance checks): member flushes, FUA writes, metadata bytes per data byte,
  reads during writes, checkpoints, groups per FLUSH.
- **Timing model** (`timed_device`, a virtual clock per member): 240 MiB/s transfer, 8 ms for a
  CMR↔SMR or non-sequential seek, 4.2 ms rotation for FUA writes and flushes with dirty data, 0.1 ms
  per command; members overlap.
  - Workloads: sequential 1 MiB QD16 with an end flush, 4 KiB appends with a flush every N, append
    streams on 4 zones, translated 4 KiB overwrite.
  - **Limits**: it is a model, not hardware. It is calibrated only against the single-disk 231 MiB/s,
    ignores the drive cache, firmware and HBA, and is used for trends and relative comparisons, never
    for S1 acceptance.
- **CPU path**: tmpfs file members via `thread_queue` or `uring_queue`, once the pipeline exists
  (S1-12b). The target is software throughput ≥ 2× the hardware targets.
- **Baseline** of today's engine recorded by S1-3 in `benchmarks/README.md`.

S1 acceptance is [S1-20 on HC620](../roadmap.md#s1-20-hc620-acceptance), tracked in S1.5.

## 11. Implementation plan

Every increment leaves the tree green: suite, both compilers, clang-tidy with zero warnings, format
and `check_layers`. Each is meant to be one reviewable change under about 1,500 changed lines, tests
included. **Hard** means a new protocol, format or recovery logic; **routine** means mechanical or
isolated work.

### 11.1 Increments

S1-8a is delivered in two parts: S1-8a1 journals band releases under the old contract, and S1-8a2
switches the contract. Elsewhere in this RFC, "S1-8a" means the contract switch, S1-8a2.

| # | Increment | Content | Tests | Acceptance | Kind | ≈ lines |
|---|---|---|---|---|---|---:|
| S1-1 | Core error types | `core.hpp`, `result.hpp`, `byte_io.hpp`, `config.hpp`, `value_or_throw`, `check_core.py` + CI | unit tests | core TUs build with `-fno-exceptions -fno-rtti` (clang, gcc) | routine | 450 |
| S1-2 | Simulator volatile cache | `write_fua`, power-cut policies, pointer models, `fork`, file_zoned without per-write fsync | device tests per policy and model | suite green with `drop_all`; a file_zoned write issues 0 fsyncs | routine | 700 |
| S1-3 | Model benchmark | `shora_native_model`, `timed_device`, counters, README baseline | smoke test | deterministic; baseline recorded | routine | 650 |
| S1-4 | Journal codec (core) | header and entries, `scan_member` with resync, `merge` with shared-field comparison and proof of loss, `replica_slot` (RAID10 pairs) | F1, fuzz, vectors | F1; 10-minute fuzz run clean | hard | 1,300 |
| S1-5 | Journal runtime | rings, commit with barrier callback, `restart_epoch`, scan, replica scrub; per-member FUA and flush helpers in `checkpoint_store` | F2 | one commit = `replicas` FUA writes + barrier flushes | hard | 1,100 |
| S1-6 | Deferred `paged_index` | overlay, `capture`, `checkpoint_durable`, J6, dirty limit | F5 (index part); existing index tests unchanged | 10^5 random ops equal the oracle; immediate mode byte-identical on media | hard | 1,000 |
| S1-7a | Native v8 format | feature bits, journal descriptor (incl. `journal_membership`, logical open/active caps), journal region and deferred reserve at creation, reject v5–v7, replacement reserve check, `checkpoint_sequence` as a durable-commit counter, rigs to 12 MiB. Still one checkpoint per request. | format tests, rejection, fuzz corpus | suite green; v7 media refused with `unsupported` | hard | 800 |
| S1-7b | In-place zones and band allocator | `zone_runtime`, in-place mutation, `band_allocator` (live/durable owners, pins, two reserved spares), `reclaim` through B1, logical open/active caps and `reserved_spares` with the scaled defaults of 3.3, T1 (monotonic tail version), poison ⇒ EIO for reads and reports (brought forward from S1-8a, 5.1). Still one checkpoint per request. | F10 (B1 part); default-table unit test; full suite unchanged, no fixture geometry change | suite green; no copy of the zone table per request (counter) | hard | 1,150 |
| S1-7c | Journaled zone deltas and replay | zone deltas (full tails, T3), checksum overlay hooked to the journal, capture/commit per request, `recover()` with sink, J4 new epoch on every writable assembly, J5a–c re-replay after maintenance publication, proof-of-loss refusal and `accept_journal_loss`, bounded resync window, `covered == completed_seq` assertion before live `recover()` | F4, F7 (pre-switch part), all existing fault suites unchanged except the cross-reopen rebases in 10.2 (N7) | 4 KiB RAID5×4 overwrite ≤ 4 data flushes + 2 FUA writes + 1 tail-slot barrier (was ≈ 12) | hard | 1,500 |
| S1-7d | Tails at checkpoint only | drop per-request tail records, T2 slot rule, append patches, lazy tail recovery (4.6 step 5); scrub checks the referenced slot plus committed patches; rebuild checkpoints before `repair_tail_member` writes from the referenced version (4.7.4, N2) | F10 (tail part); rebuild and scrub with a tail changed since the last checkpoint; `native_tail_tests` rebased | tail-only write: one transaction, no slot write; scrub and rebuild pass with dirty tails | hard | 850 |
| S1-7e | Block-map deltas | `index_delta`, context patches, block maps in deferred mode | F5 (context part); block and pool suites unchanged | a translated 4 KiB write = 1 transaction | hard | 900 |
| S1-8a1 | Journaled band releases | band releases (reset, remap) journaled as `band_after` deltas instead of forced checkpoints, with per-transaction ownership checks at replay (`replay_sink::end_transaction`) and a journal-aware B1 audit (4.4). Contract unchanged: every request still completes after its commit is durable. | F10 (B1 part) with the audit replaying the journal; release and acquire of one band in one two-group transaction; a transaction leaving a band owned twice is corrupt | a zone reset or remap issues no checkpoint: one journal transaction | hard | 450 |
| S1-8a2 | Contract switch (native) and D8 | writes complete before commit (RAM tails); FLUSH/FUA commit with coverage; reset and finish with `busy` + synchronous commit; 5 s timer when dirty; `tick()`, `close()`, destructor without I/O; poison ⇒ EIO; `frontend_request::fua`; default `on_read`; `per_request_durability`; durability.md | F3, F7, F9; native tests migrated | a 4 KiB write without FLUSH issues 0 flushes; FLUSH ≤ 1 flush per domain + `replicas` FUA writes | hard | 1,500 |
| S1-8b | Contract switch (pool and block) | GC, migration and balance flush order, FUA cross-group indexed writes, pool flush order, catalog rank L3c | F6; pool and block tests migrated | file integration scripts pass | hard | 1,200 |
| S1-9 | `io/` interface | `io.hpp`, `inline_queue`, `thread_queue`, `sim_queue`; journal barriers on queues; a reclaim reset is submitted only after the release transaction's FUA writes complete (7.2) | queue unit tests; F2 under 16 reorder seeds | suite green | routine | 900 |
| S1-10 | io_uring backend | `uring_queue` with issuer thread and inbox, submitted-WP tracking in the Linux adapter | regular-file uring tests; `linux-zoned.py` on null_blk in the VM | raw queue on tmpfs ≥ 2 GiB/s at QD32; null_blk run passes | routine | 850 |
| S1-11 | Lock split and commit thread | L4–L8, `busy`, pointer-swap capture, commit thread, threaded/inline modes, `ranked_mutex`; rebuild and maintenance zone operations (and reclaim's finish and close) on queues; completions delivered to the submitter | F8 (sync member I/O); full suite inline | F8 clean; capture and commit overlap foreground admissions (counter) | hard | 1,300 |
| S1-12a | Async pipeline | `volume_view`, tickets with in-order completion per zone, pipelined appends, admission budgets; no staging, so the contract is as after S1-8a | F3 rerun, F8 (pipeline part) | model RAID0×4 sequential ≥ 600 MiB/s virtual; 0 reads during writes | hard | 1,100 |
| S1-12b | Write-back staging | batch FIFO with tags, derived `oldest_unrepresented_seq`, the FLUSH procedure (4.4), reset and finish handling, J5a full flush with admission closed (N4); lab write buffer removed. **Delivered** in two parts (7082cb2; part b: staging timer, `queue_depth` for batches, lab migration, tmpfs harness) | F3 staging cases (N1a–c), F8 with replacement under load, staging timer and many-zone `queue_depth` | met: model RAID0×4 sequential 915.6 MiB/s virtual (896 MiB); `shora_tmpfs_sequential` RAID0×4 3.3–3.9 GiB/s; at most 2 FLUSH rounds per zone observed | hard | 1,100 |
| S1-13 | Background recovery remap | remap job, priority boost on first write, spare reservation. **Delivered** (5.4 as delivered) | F11 | met: no `no_space` with a single reserved spare over every cut of the job; reads served while the job holds a zone mid-copy | hard | 700 |
| S1-14 | Parity throughput | GF log/exp tables, vectorizable XOR, CRC-only verification on normal reads. **Delivered** (5.5; normal reads were already CRC-only, so the change is the parity code and the decode check) | property tests vs. the old code | met: `shora_parity` RAID6×4–×10 encode 12.3–14.0 GiB/s per core (was 0.56–0.78) | routine | 450 |
| S1-15 | Read path | parallel member reads, `stripe_cache`, read-ahead, RAID10 choice. **Delivered** (8 as delivered) | read oracles under loss and corruption; invalidation; reads racing reset, remap, staging, FLUSH and replacement; F8 with sequential readers | met: model RAID0×4 sequential read 933.4 MiB/s virtual (896 MiB); `shora_tmpfs_sequential` read 2.7 GiB/s | routine | 900 |
| S1-16 | ublk lab on the async API | `volume_request` per tag, volatile-cache and FUA attributes (off in D8), device failure on daemon exit or poison, no `UBLK_F_USER_RECOVERY` | ublk integration scripts in the VM | XFS/Btrfs zoned mount; fsx and fsstress smoke; a killed daemon fails the device | routine | 850 |
| S1-17 | Job progress entries (optional) | `job_progress` for rebuild, maintenance and balance | F7 rerun | rebuilding 1 GiB ≤ 1 checkpoint per 30 s | routine | 700 |
| S1-18 | Stripe intents (optional) | `stripe_intent`, adoption at recovery | F11 rerun | the remap is skipped when all shards verify | hard | 700 |
| S1-19 | Docs | `architecture.md`, `durability.md`, `roadmap.md`. **Delivered**, together with a refresh of the other English docs for statements S1 made false | — | review | routine | docs |
| S1-20 | HC620 acceptance | fio raw `zbd`, XFS and Btrfs on four-member RAID0/10/5/6 with the dm-zoned baseline | — | [S1.5-C targets](../roadmap.md#s1-20-hc620-acceptance) | routine | — |

### 11.2 Order rationale

- S1-1 to S1-3 are independent of each other.
- S1-7a to S1-7e keep the old contract: every request commits before it returns. All existing fault
  suites therefore exercise the new format and journal without assertion changes. The exceptions are
  the v5–v7 rejection (7a) and the tail-slot layout test (7d).
- B1 (S1-7b) lands before anything becomes asynchronous (finding 5).
- Only S1-8a/8b and S1-12b change the user-visible contract.
- S1-11 needs S1-9's queues. S1-12a needs S1-11's zone locks and S1-12b needs S1-12a. The throughput targets sit on S1-12a and
  later, where the pipeline exists.

## 12. Alternatives considered

- **A bigger checkpoint instead of a log.** It keeps three barrier phases per FLUSH and the 192 KiB
  limit. Rejected.
- **One ring written to every member.** It writes `n` copies per commit, against D6. Rejected.
- **Wrap-around rings.** They need a durable head pointer and log GC. Rejected in favour of restarting
  each epoch at offset 0.
- **Logging every request.** It logs tail bytes repeatedly and spends journal bandwidth on obsolete
  checksums. Rejected in favour of coalesced deltas.
- **Asynchronous commit and pipelined transactions.** Deferred (13.7).
- **Making S1-8a write-through.** That means completing only after member writes and journaling tails
  per request. Rejected by the supervisor's contract decision (2.7).

## 13. Open questions

The supervisor adopted the reviewer's answers. Status:

1. **HC620 pointer after power loss.** Designed for "pointer ahead of data". Measure in S7, together
   with recording the WCE setting.
2. **Per-zone write depth.** Keep `zone_write_depth = 1` with large transfers. Measure zone write
   plugging on kernels ≥ 6.10 in S1-10 and S1-20.
3. **1024 logical zones / 192 KiB payload.** Separate RFC, needed before S6 full-disk runs.
4. **Stripe unit.** Keep a 64 KiB unit for S1 (the `stripe_bytes ≤ 512 KiB` limit stays).
5. **Index page replication.** Checkpoint pages stay replicated to every member in S1.
6. **Timer.** 5 s commit, only when dirty (decided).
7. **Asynchronous or pipelined commits.** Deferred until the S2 C2/C5 data.
8. **Direct partial-shard writes for RAID0/1/10.** Deferred.
9. **v5–v7.** Recreate only (decided, 3.1).
10. **Block layer.** Single lock in S1 (decided).
11. **Lost transaction.** Refused; read-only only with a force flag (decided, 4.6).
12. **Remap budget.** The background remap (S1-13) shares rebuild's I/O budget: quanta of `max_bytes` per
    member under the job lock, one job quantum at a time (decided, 5.4).

Still open (status 2026-12-11):

- The default `logical_max_active` when a device reports unlimited (128 is proposed). It is also the
  value advertised to XFS and Btrfs.
- Recovery of a large ring reads the part beyond the retained chunks up to three times (scan, merge,
  apply; 4.6). Letting `journal_format::merge` hand each verified group to apply while its payload is
  in scratch would make it two; a larger default chunk budget would make it one at the cost of memory.
- **Checkpoint timer.** 4.5 and 7.3 specify a checkpoint after 30 s with commits; the code has none.
  Checkpoints run when a ring is half full or a transaction does not fit, when an overlay is due, for
  administration, job publications and membership changes, at `close()`, and at every writable
  assembly. Either add the timer (it bounds replay time) or drop it from the design.
- **`accept_journal_loss` in the CLI.** The force flag exists as `array_options::accept_journal_loss`
  (4.6 step 4); `shora` has no `--accept-journal-loss` option yet.

Deferred until after S1-20:

- **Encode outside L5.** Reserve the ticket and its tail under L5, encode unlocked, submit in zone
  order (5.2, as delivered in S1-12a). Only if the HC620 runs show contention on a zone.
- **ublk queue stalls.** Complete FUA and FLUSH tags without blocking the queue thread: such a tag
  completes once `durable >= target`, so commits overlap with new tags (7.5, S1-16). Replace the
  100 µs poll with an eventfd that the array signals when the thread's requests can progress.
- **Measurements on HC620.** Quantify the cost of the FUA and FLUSH queue stall and follow up
  the [RAID10 sequential retest](../hc620-raid10.md) with concurrent readers.
- **Array-wide overlay budget.** Each deferred index bounds its own overlay, but nothing bounds their
  sum: 4096 dirty nodes are about 15 MiB per block map, so 63 maps could hold about 0.9 GiB. An
  array-wide budget would checkpoint when the sum reaches it.
- **`zone_write_depth > 1`** (decided item 2): only after zone write plugging is measured.

Acceptance: the null_blk run of `linux-zoned.py --require-uring` (S1-10) and the VM runs of
`ublk-async.sh` on zoned XFS and Btrfs with fsx, fsstress and the killed daemon (S1-16) passed on
2026-12-12 (docs/vm-validation.md). S1-20 on HC620 is still pending.

Known limits:

- **Journal writes are not read back** (S1-5, S1-7e). A member that silently drops a FUA write leaves
  that transaction on fewer replicas than placement asks for, until the next checkpoint folds it in;
  checkpoint pages, by contrast, are verified before the certificate. `journal::scrub` detects it.

## 14. Review round 1: resolutions

| # | Resolution |
|---|---|
| 1 | Coverage rule: `durable_seq` advances only to the oldest unrepresented completion; every FLUSH drains all staging of the array (4.4, 5.2, F3). |
| 2 | `journal_membership` in the descriptor; re-replay after maintenance publication; recovery checkpoint before anything else (J5a–c, 4.7.1, F7). |
| 3 | T1 monotonic `tail_version`; T2 never writes the durably referenced slot; lazy tail recovery after replay (4.7.3, 4.6 step 5, F10). |
| 4 | J4: every writable assembly starts a new epoch before its first group (4.6 step 7, F4). |
| 5 | Band allocator and B1 moved to S1-7b, before any asynchronous step (F10). |
| 6 | Contract weakened to standard semantics: block atomicity, lost suffix, partial appends, partially visible incomplete requests (2.2, 2.3). |
| 7 | 2.7: ublk fails the device, no user recovery, EIO after poison, volatile-cache and FUA attributes; S1-12b listed as a contract change. |
| 8 | Comparison of payload and shared header fields only; resync forward in 4 KiB steps (4.2, 4.6 steps 2–3, 4.7.4). |
| 9 | Persistent logical open/active caps enforced at admission; a transaction that does not fit the ring becomes a checkpoint (3.3, 4.4, 5.2). |
| 10 | `busy` zones; no L4/L5 across I/O or commits; budget waits before L4; catalog rank L3c; actual lock names; io_uring single issuer thread with an inbox (6, 7.2). |
| 11 | Two reserved spares, background remap (S1-13), optional intent adoption (S1-18) (5.4, F11). |
| 12 | `checkpoint_sequence` redefined as a durable-commit counter; `native_tail_tests` rebased in S1-7d; S1-7a split into 7a–7e; journal region in the replacement size check (10.2, 3.2). |
| 13 | **Kept as designed, with rationale.** `block_volume::set_cache` draws a fresh `random_uuid()` attachment for every attachment, and the attachment is part of every `record_cache` key (`cache_key::attachment`). Entries written before a crash are therefore unreachable after reassembly, whatever sequence numbers the recovered map reuses. New invariant: a recovered or reopened `block_volume` never reuses an attachment id. A test in S1-8b reattaches the same cache device after a crash and checks for zero hits on old entries. No sequence gap is added. |
| 14 (nits) | Reads racing a reset see the new generation (6.2); capture only swaps pointers under L4 (4.4, 4.5); replay applies through `replay_sink` callbacks (4.6); RAID10 replicas on one mirror pair (4.1); throughput targets moved to S1-12a and later (11); J8 reworded to cover reclaims and remaps (4.8). |

### Review round 2

| # | Resolution |
|---|---|
| N1 | `oldest_unrepresented_seq` is derived from a per-zone FIFO of tagged batches and is never latched. The FLUSH procedure forces every batch tagged ≤ target and repeats capture until `durable_seq ≥ target`, which bounds it to two rounds per zone. Reset discards a zone's batches and finish drains them. F3 and F8 get sustained-writer, reset-with-staged-data and tail-resealing cases (4.4, 5.1, 5.2, 5.4, S1-12b). |
| N2 | Scrub checks the referenced slot plus committed patches. Rebuild checkpoints before `repair_tail_member`, which writes from the referenced version only (4.7.4, S1-7d). |
| N3 | Defaults scale with the geometry: `logical_max_active = max_active - max(1, h)` and `reserved_spares = min(2, physical - logical)`. The existing test geometries keep today's limits; 10.2 lists them, and no fixture changes (3.3). |
| N4 | J5a is a full FLUSH with admission closed until J5c's checkpoint. A live `recover()` asserts `covered == completed_seq` (4.7.1). |
| N5 | `logical_max_open = max_open - min(3, max_open / 4)`; 128 when unlimited (3.3). |
| N6 | Resync is limited to a `group_max_bytes` window, and a candidate needs a valid payload CRC and a correct `replica_slot` (4.6 step 2). |
| N7 | Cross-reopen tests are listed in 10.2 under S1-7c. Only the torn-certificate block in `joined_block_checkpoints` needs a rebase. |
