# Native checkpoint fuzzing

The optional Clang/libFuzzer target exercises the real native-array assembly
path with ASan and UBSan. It creates only in-memory members. It does not open
existing arrays, raw devices, network services or kernel frontends.

```sh
xmake f -m release --toolchain=clang --cc=clang-18 --cxx=clang++-18 \
  --tests=n --fuzzers=y --sanitizers=n
xmake -j2 taushora_fuzz_native_checkpoint
mkdir -p /tmp/tau-fuzz/artifacts
ASAN_OPTIONS=detect_leaks=0 build/linux/x86_64/release/taushora_fuzz_native_checkpoint \
  --write-seeds=/tmp/tau-fuzz/corpus
ASAN_OPTIONS=detect_leaks=0 build/linux/x86_64/release/taushora_fuzz_native_checkpoint \
  /tmp/tau-fuzz/corpus -runs=100000 -max_total_time=300 -max_len=4096 \
  -seed=83271 -timeout=10 -rss_limit_mb=3072 \
  -artifact_prefix=/tmp/tau-fuzz/artifacts/ -print_final_stats=1
```

Seed generation requires a new destination directory. The 27 fixtures cover
mirror/RAID5/RAID6, native checkpoint versions 3/4/5, and idle, paused relocation
and paused enrolled-member-rebuild states. They contain sealed data, replicated
tails, named volumes and, for versions 4/5, user index roots. Version 5 also has
native checksum roots. Fixture construction first reassembles every valid image
through public APIs. Seed generation prints each checkpoint length and CRC32C
so independent processes can verify fixture reproducibility.

The first input byte selects a fixture. The remaining bytes describe one of
five transformations: offset/XOR edits, an overwrite at an offset, truncation,
append, or a replacement payload. Offsets are little-endian u16 values. This
keeps mutations useful around valid nested structures and process-local roots;
the raw replacement mode also permits entirely malformed payloads. The harness
clones each fixture and commits the changed payload through `Store`, producing
valid outer checksums, parity and publication certificates. `NativeArray`
therefore parses the inner checkpoint rather than rejecting every mutation at
the storage CRC. Accepted assemblies proceed through zone/volume reports,
bounded reads, user-index lookup and scrub when no rebuild is active.

The default example limits **mutation-program size** to 4 KiB; the target accepts
up to `Store::max_payload`. That profile is not exhaustive coverage of every
maximum-size payload. Five minutes and/or 100,000 runs are finite campaign
limits, not proof that no malformed checkpoint can escape validation. Expected
`Error` rejections are caught; other exceptions, allocation failures, sanitizer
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
ASAN_OPTIONS=detect_leaks=0 build/linux/x86_64/release/taushora_fuzz_native_checkpoint \
  /tmp/tau-fuzz/artifacts/crash-HASH
```

After a fix, retain a minimized regression and replay the existing corpus before
starting a fresh campaign. Archive results against their source snapshot; the
new optional build target does not retroactively requalify older milestone
evidence. Store bootstrap descriptors, pool catalogs, block recovery summaries,
physical member labels and private control packets still require separate fuzz
targets and campaigns.

The initial Clang 18 campaign completed 25,636 executions in 301 seconds with peak RSS of 609 MiB. Two seed-generation processes produced identical length and CRC32C records for all 27 fixtures. [Campaign log](evidence/native-checkpoint-fuzz.log), [seed checksums](evidence/native-checkpoint-fuzz-seeds.log).
