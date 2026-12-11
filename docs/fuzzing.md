# Native checkpoint fuzzing

The optional Clang/libFuzzer target exercises the real native-array assembly
path with ASan and UBSan. It creates only in-memory members. It does not open
existing arrays, raw devices, network services or kernel frontends.

```sh
xmake f -m release --toolchain=clang --cc=clang-18 --cxx=clang++-18 \
  --tests=n --fuzzers=y --sanitizers=n
xmake -j2 shora_fuzz_native_checkpoint
mkdir -p /tmp/tau-fuzz/artifacts
ASAN_OPTIONS=detect_leaks=0 build/linux/x86_64/release/shora_fuzz_native_checkpoint \
  --write-seeds=/tmp/tau-fuzz/corpus
ASAN_OPTIONS=detect_leaks=0 build/linux/x86_64/release/shora_fuzz_native_checkpoint \
  /tmp/tau-fuzz/corpus -runs=100000 -max_total_time=300 -max_len=4096 \
  -seed=83271 -timeout=10 -rss_limit_mb=3072 \
  -artifact_prefix=/tmp/tau-fuzz/artifacts/ -print_final_stats=1
```

Seed generation requires a new destination directory. The 18 fixtures cover
mirror/RAID5/RAID6, native checkpoint format v8 with and without a user index
(rotating placement on the RAID5 ones with an index), and idle, paused relocation
and paused enrolled-member-rebuild states. They contain sealed data, replicated
tails, named volumes, native checksum roots, the journal descriptor and, for half
of them, user index roots. The fixtures use a 1 MiB journal region to stay small.
v5–v7 payloads are refused with `unsupported` (RFC 0023 S1-7a), so corpora
generated before v8 exercise only that refusal and should be regenerated.
Fixture construction first reassembles every valid image through public APIs. Seed generation prints each checkpoint length and CRC32C
so independent processes can verify fixture reproducibility.

The first input byte selects a fixture. The remaining bytes describe one of
five transformations: offset/XOR edits, an overwrite at an offset, truncation,
append, or a replacement payload. Offsets are little-endian u16 values. This
keeps mutations useful around valid nested structures and process-local roots;
the raw replacement mode also permits entirely malformed payloads. The harness
clones each fixture and commits the changed payload through `checkpoint_store`, producing
valid outer checksums, parity and publication certificates. `stripe_array`
therefore parses the inner checkpoint rather than rejecting every mutation at
the storage CRC. Accepted assemblies proceed through zone/volume reports,
bounded reads, user-index lookup and scrub when no rebuild is active.

The default example limits **mutation-program size** to 4 KiB; the target accepts
up to `checkpoint_store::max_payload`. That profile is not exhaustive coverage of every
maximum-size payload. Five minutes and/or 100,000 runs are finite campaign
limits, not proof that no malformed checkpoint can escape validation. Expected
`error` rejections are caught; other exceptions, allocation failures, sanitizer
findings and hangs remain failures. This is parser/assembly robustness testing,
not a durability oracle for arbitrary semantically valid metadata edits.

The fuzz target links a dedicated instrumented core. Its executable alone wraps
`getrandom` while constructing fixtures, assigning deterministic incarnation and
index UUIDs. Other calls use the real OS function. Production targets have no
wrapper or entropy change. This makes corpus replay stable for nested index
identities without adding test branches to the storage implementation.

Preserve the corpus, failure artifact, exact binary/source hashes, compiler,
flags, seed, sanitizer options and log. Replay a finding before changing code:

```sh
ASAN_OPTIONS=detect_leaks=0 build/linux/x86_64/release/shora_fuzz_native_checkpoint \
  /tmp/tau-fuzz/artifacts/crash-HASH
```

After a fix, retain a minimized regression and replay the existing corpus before
starting a fresh campaign. Archive results against their source snapshot; the
new optional build target does not retroactively requalify older milestone
evidence. Checkpoint-store bootstrap descriptors, pool catalogs, block recovery summaries,
physical member labels and private control packets still require separate fuzz
targets and campaigns.

The initial Clang 18 campaign completed 25,636 executions in 301 seconds with peak RSS of 609 MiB. Two seed-generation processes produced identical length and CRC32C records for all 27 fixtures. [Campaign log](evidence/native-checkpoint-fuzz.log), [seed checksums](evidence/native-checkpoint-fuzz-seeds.log).

## Journal format fuzzing

`shora_fuzz_journal_format` (RFC 0023 S1-4) exercises the shared-core journal codec: group headers,
payload entries, the member scan with resync, and the cross-replica merge. It needs no seeds and touches
only memory.

```sh
xmake f -m release --toolchain=clang --cc=clang-18 --cxx=clang++-18 \
  --tests=n --fuzzers=y --sanitizers=n
xmake -j2 shora_fuzz_journal_format
mkdir -p /tmp/tau-journal-fuzz/corpus /tmp/tau-journal-fuzz/artifacts
ASAN_OPTIONS=detect_leaks=0 build/linux/x86_64/release/shora_fuzz_journal_format \
  /tmp/tau-journal-fuzz/corpus -max_total_time=600 -max_len=4096 -seed=83271 -timeout=10 \
  -rss_limit_mb=3072 -artifact_prefix=/tmp/tau-journal-fuzz/artifacts/ -print_final_stats=1
```

`--write-seeds=DIR` (a new directory) writes six seeds: each fixture unchanged, one raw input, and
the regression for review finding 1 of S1-4 (an acknowledged group with an unreadable header block
followed by a group whose header proves it durable but whose payload is torn).

The first input byte selects one of four fixtures (single member, rotating 4/2 and 5/3, RAID10 pairs
4/2). Each is an intact journal written over the rings of an older epoch, with transactions of one or
two groups and both entry types. The remaining bytes are a mutation program over the member rings:
byte flips, 512 B-aligned tears, 4 KiB block copies between members, raw writes, unreadable blocks,
and header field edits followed by a CRC refresh, so that semantic mutations get past both CRCs. The
harness then scans every member twice, merges, and decodes every merged payload. It aborts when an
invariant breaks: scans are deterministic and return strictly increasing LSNs; a merge returns
consecutive LSNs ending at a `txn_end` group. Inputs whose first byte has the top bit set go straight
to the header, payload and entry decoders, and a decoded header must re-encode to the same bytes.

Programs made only of natural faults (flips, tears and unreadable blocks, and no changed header or
payload that still passes its CRC) are judged against the fixture itself rather than the merge's own
formula. The merge must succeed and return exactly the payloads that were written. A reference
model of the scan, built from the fixture and the faults alone, finds the largest `durable_through`
in headers that the scan must read. Every transaction up to that LSN is recovered, or the loss is
reported. A program with no faults recovers everything and reports no loss. This oracle catches
finding 1 on the code before its fix, both from the regression seed and within a minute from the
fixture seeds alone.
