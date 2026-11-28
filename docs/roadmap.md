# Development roadmap

Status: proposed milestone sequence, 2026-11-20. Estimates should follow the
feasibility experiments and team sizing; this plan does not promise calendar
dates or performance numbers before hardware measurements.

Implementation has started. See [implementation status](implementation.md) for
the executable M0–M5 experiments and outstanding gates, and
[VM validation](vm-validation.md) for measured platform results. The milestone
table below remains the release contract, not a claim that the prototypes pass it.

## Milestones and release gates

The user-visible sequence remains native zoned RAID, conventional translation,
then the native object product. Shared segment primitives may be built earlier
for correctness and reuse. Mirroring and RAID5 have equal initial priority, with
separate implementation tracks and shared durability gates. Btrfs integration
starts during feasibility and remains an initial-release requirement alongside
XFS on an upgraded kernel. Metadata safety is a foundation, not final hardening.

| Milestone | Deliverable | Exit criteria |
| --- | --- | --- |
| M0 Platform feasibility | Read-only inventory, minimal zoned ublk prototype, early Btrfs integration, XFS enhanced profile | Both profiles characterized; Btrfs and XFS smoke tests; a demonstrated volume-growth path or a documented blocking kernel gap |
| M1 Durability foundation | C++20/xmake, deterministic in-memory virtual devices, HDD metadata formats, recovery and independent oracle | Torn/lost/reordered writes, crashes and media faults tested; HDD-only assembly; mirror and RAID5 transaction specifications |
| M2a Native mirror | Two-member zoned RAID and isolated volumes | Full zone contract, HDD metadata protection, divergence recovery, early Btrfs/XFS workloads and restart tests |
| M2b Native RAID5 | Fixed-width k+1 append layout and HDD-protected partial-stripe log | Small writes/flush/reset, write-hole recovery, crash plus one-member loss, reconstruction and Btrfs/XFS workloads; same priority as M2a |
| M3 RAID operations | Multiple mirror/RAID5 groups, replacement, resumable rebuild/scrub, pool/volume growth and rebalance | Both layouts pass restartable job and fault tests; workloads continue outside bounded affected-zone pauses; end-to-end growth passes |
| M4 Additional layouts | RAID6 and broader geometry support | Separate two-failure and geometry qualification; not a dependency of initial RAID5 |
| M5 Conventional volumes | Optional external caches, HDD block map/logs, destage, discard, GC | ext4/XFS correctness, full-cache/near-full tests, all-cache-loss recovery from HDD, sustained performance and bounded RAM |
| M6 Remote block | Existing-target integration, then a selected native PACE-based protocol if justified | Standard initiators, persistence barriers, disconnect/timeout, access control and exclusive-writer behavior verified |
| M7 Native object engine | Embedded object/extent API and durable manifests | Atomic publication, range reads, versioned replacement, listing/deletion, crash recovery, GC and rebuild under load |
| M8 Hardening | Debian packages, operations guide, compatibility matrix and recovery tooling | Real-disk endurance, power-cut campaigns, offline inspection, reproducible builds and defined support boundaries |

M2a and M2b are two tracks within one native RAID milestone; their names do not
require finishing all mirror features before starting RAID5. An earlier preview
may expose only a qualified layout, but the initial native RAID release is not
complete until both pass. M4 is optional later work, so M5 need not wait for RAID6.
M6 and external gateways are not dependencies of the embedded M7 API.

## First implementation work

1. Add xmake targets for a small core library, CLI, and unprivileged simulator
   tests. Set C++20 explicitly and pin the xmake version in CI. Start with GCC 14
   and a validated Clang toolchain on Debian 13; named modules are optional later.
2. Implement read-only device discovery and JSON output: identity, logical and
   physical sectors, zone size/capacity, conventional-zone ranges, limits, and
   kernel/frontend features. Do not initialize disks during discovery.
3. Write the virtual zone state-machine specification and unit/property tests.
   Build in-memory virtual HDD/cache devices with separate durable media and
   volatile state, programmable faults, seeded scheduling, and an independent
   oracle. Preserve media state in the harness across simulated power cuts.
4. Build a disposable single-device zoned ublk proof of concept. Test it through
   dm-linear, then test Btrfs immediately and XFS on the enhanced profile, including
   expansion. Save exact versions and commands.
5. Specify HDD bootstrap records, assembly authority, metadata transactions,
   mirror recovery and RAID5 stripe/log recovery before choosing format v1.
   Include every crash boundary and interrupted conventional-write handling.
6. Implement minimal mirror and RAID5 paths against the same fault harness. Cover
   read/write/reset and crash plus member loss before cache or network products.
   Verify assembly with empty host configuration and no external caches.

The first reviewable implementation should answer whether the block contract
works on the chosen platform. A CLI that creates an array without crash-safe
metadata is not a storage MVP.

## Proposed repository structure

This remains the target layout; only the subset listed in the implementation
guide currently exists.

```text
xmake.lua
xmake/                     # pinned dependency and build configuration
include/taushora/          # public C++20 contracts
src/
  base/                    # units, errors, checksums, binary encoding
  device/                  # discovery, Linux zone operations, I/O adapters
  metadata/                # superblocks, WAL, checkpoints, recovery
  pool/                    # allocation, membership, ownership
  raid/                    # mirror and RAID5; later RAID6
  volume/                  # logical extents and volume lifecycles
  segment/                 # append records and reclaim primitives
  block/                   # conventional LBA translation
  object/                  # object index and manifest transactions
  frontend/ublk/           # block export
  frontend/dm/             # qualified dm-linear assembly
  frontend/network/        # PACE adapters and optional protocol targets
  management/              # jobs, policy, health and local IPC
apps/                      # taushorad and taushora
tests/{unit,property,crash,integration,hardware}/
tests/simulator/           # in-memory devices, faults, scheduler and oracle
benchmarks/
packaging/debian/
docs/                      # English specifications and Chinese companions
```

Keep device and RAID logic usable without networking. Use C ABI wrappers for
kernel-facing C libraries where needed; application code stays C++20. Avoid
C++23-only facilities in public contracts. Define explicit result/error and
ownership conventions before the first asynchronous interface.

Use xmake dependency targets for PACE integration rather than copying its source
files into tauSHORA targets. Pin package/source revisions, provide a configurable
local PACE development path, and keep network features optional for core tests.
Do not bake the current developer's absolute checkout path into build files.

Proposed build switches cover tests, hardware tests, sanitizers, ublk, network,
and experimental layouts. Qualified RAID5 belongs to the core native build.
Default builds must not probe destructively, fetch
unbounded moving branches, or require root. Hardware integration runs separately
with explicitly designated scratch devices.

## Correctness validation

| Layer | Required evidence |
| --- | --- |
| Units and codecs | Overflow/alignment checks, malformed metadata rejection, endian-safe round trips |
| Zone model | Legal/illegal transitions, capacities smaller than zone lengths, limits, boundary and cross-volume isolation |
| Transactions | Torn writes, stale records, reordered/lost persistence, full WAL, checkpoint rotation and idempotent replay |
| Array assembly | Missing/corrupt bootstrap copies, foreign or duplicate members, divergent epochs, no local configuration, and no external cache |
| Mirror | One-sided write/reset/finish, corrupted replica, disk removal, stale rejoin, degraded policy and conventional overwrite recovery |
| RAID5 | Partial data/parity writes, partial-stripe HDD log recovery, interrupted seal, crash plus one member lost, checksum errors during rebuild and exhausted fault budget |
| Jobs | Crash during copy, commit and reclamation; cancellation/resume; failed replacement; foreground writes during rebuild |
| Translation | Latest-version reads, HDD flush ordering, discard/zeroes, all external caches lost, full-cache pressure and GC races |
| Objects | Unpublished writes, atomic manifest changes, deletion/listing consistency and interrupted large-object publication |
| Frontends | Feature negotiation, unsupported operations, daemon restart, duplicate requests, grow visibility and protocol error translation |

At every persistence boundary inject a crash, restart with only durable state,
and compare with an independent reference model. All acknowledged durable writes
must survive within the advertised fault model; ambiguous unacknowledged writes
must not corrupt other data. Tests need not assume an unacknowledged operation
was absent. A whole-zone reset must resolve consistently for its generation.

Use the [in-memory fault simulator](durability.md) as the first testing backend:
its durable image survives a simulated power cut even though the host stores
that image in RAM. Use a file-backed adapter for test-process restart/reproduction,
null_blk for Linux zone behavior, and real HM-SMR for controller/firmware semantics.
Add focused fstests coverage for early Btrfs and XFS configurations, then ext4
when translation is available, and record exclusions.
Run ASan/UBSan on suitable tests and TSan separately where supported; fuzz binary
metadata and protocol parsers. Privileged suites must identify and refuse mounted
or undesignated devices.

Hardware power-cut tests are necessary before durability claims. Include member
loss and external-cache loss during destage, rebuild, metadata commit, and checkpoint
rotation. A clean daemon exit or process kill alone does not emulate volatile
device-cache loss.

## Performance evaluation

Compare native single-disk access, tauSHORA mirror/RAID5, and translation against
an appropriate dm-zoned baseline. Record each layout separately.
Do not compare redundant storage to unprotected disks without stating the cost.

Measure sequential streams across one and many zones, random reads, small random
writes through translation, mixed I/O, tail latency, CPU per I/O, memory per TiB,
write amplification, time to recover, rebuild duration, and foreground latency
during rebuild. Sweep occupancy and open-zone count. Report logical and physical
bytes independently, with cache size, warmup, run length, firmware and geometry.

Set performance targets after M0/M2 hardware baselines. A result must include
steady state after cache saturation and reclaim, not only initial ingestion.

## Decisions to resolve during implementation

| Question | Planning assumption | Decision point |
| --- | --- | --- |
| Exact disks and zone geometry | SATA/SAS HM-SMR with matching geometry | M0 inventory |
| Kernel policy | User will upgrade for XFS; retain stock profile and begin Btrfs early | M0 package and feature qualification |
| Native volume growth | Evaluate dm-linear assembly first | M0 blocking experiment |
| Metadata media | HDD authority; protected CMR first, separately qualified sequential HDD profile | M1 format RFC |
| Write policy | Default success requires HDD durability; conservative degraded-write policy | M1/M2 correctness evidence |
| RAID5 width and record layout | Fixed-width k+1 groups, HDD partial-stripe logs, no in-place parity updates | M1 design RFC and M2b qualification |
| Cache size | Optional external acceleration, bounded destage; no sole durable records | M5 sustained-write measurements |
| Remote protocol order | Existing target interoperability before custom target | M6 demand and implementation cost |
| Object consistency surface | Single-host atomic manifest publication first | M7 API RFC |

Keep the existing repository license. Audit dependency compatibility when pinning
libraries and packaging, without changing licensing as part of architecture work.

## Documentation policy

English is the source language for design documents, RFCs, API documentation,
comments, command help, and error identifiers. Add Chinese summaries or translated
guides where useful, using `.zh-CN.md`. Keep stable document links and link
translations back to the authoritative English document. Record changes to the
on-disk format and recovery rules in versioned specifications and test vectors.
