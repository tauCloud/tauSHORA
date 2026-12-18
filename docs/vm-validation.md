# VM validation

These are local experiments, not a production support matrix. The latest
filesystem tests use the persistent file-backed NativeArray through the VM-only
ublk frontend. Earlier volatile frontend experiments are identified separately.
The VM results use virtual members. The separate [HC620 acceptance
record](evidence/hc620-raid6-acceptance.log) covers a four-drive SAS array.

The [RFC 0023 acceptance](#rfc-0023-acceptance-2026-12-12) and the
[S1.5 regressions](#s15-zone-limits-and-recovery) use the write-back engine.
The historical runs preceding those sections used the earlier engine, in which a
write completed only after it was durable, remaps ran synchronously and the native
ublk export executed requests synchronously. Statements below about acknowledged data
surviving a daemon kill, or about synchronous remapping, describe that engine.
Since S1, writes complete before they are durable and only FLUSH and FUA
guarantee survival. See [durability.md](durability.md). Check the dated sections for the
specific cases repeated with the current engine.

## Debian 13 acceptance revalidation

The two Debian 13 kernel profiles are 6.12.117+deb13-amd64 (stable) and
7.3.4+deb13-amd64 (Backports). The core Release registry passed 96/96 cases,
including the 39 outstanding cases. Seven original WSL2 SIGSEGV invocations
also passed on Debian with the same ELF and exact case/shard arguments
(814,028 assertions). The original fault cause remains unresolved.
[Registry and first attempts](evidence/m0-m5-p1-revalidation.log) ·
[Debian replays](evidence/m0-m5-debian-core-recheck.log).

The corrected exporter passed the complete default-writeback matrix on both
kernels, 19/19 suites per kernel including replays. Stable needed a Linux
adapter teardown replay after a delayed transition to DEAD. On Backports the
first XFS RAID5 attempt verified all payloads after restart, then the guest's
scheduled media scrub held the mapping open. The full RAID5 replay used a
private mount namespace and passed through native metadata scrub and clean
teardown. [Per-suite results and first-attempt failures](evidence/m0-m5-vm-acceptance.log).

The original Backports zoned XFS RAID6 expansion stalled with default writeback
settings. The corrected ublk exporter sets `PR_SET_IO_FLUSHER` before creating
workers. With this binary, stable Btrfs RAID5 device-add and Backports zoned
XFS RAID6 realtime expansion each completed concurrent fsync, 1,025 MiB of
writes, exporter SIGKILL, HDD-only reassembly and full payload verification.
Both used the default guest writeback settings. Four task flag readings on
Backports confirmed the exporter and its three workers had the I/O flusher
flags. [VM acceptance record](evidence/m0-m5-vm-acceptance.log).

Backports Btrfs is sensitive to zoned device geometry and metadata profile.
The default DUP profile passed a 1 MiB fsync/remount/hash test on 64 × 64 MiB
logical zones on both mirror and RAID5. On 16 × 64 MiB the same test timed out
in `cow_file_range`; single metadata passed that small-geometry workload on
both layouts. [Geometry controls](evidence/btrfs-backports-geometry.log).
The later [S1.5-B small-volume retest](#btrfs-small-volume-retest) kept DUP
on standalone four-member exports with finite queue limits.

The small Backports Btrfs dm-linear expansion also needed
`dmsetup suspend --nolockfs` with single metadata. With ordinary suspend,
Btrfs reported a superblock mismatch on unfreeze and switched to read-only.
With `--nolockfs`, an invalid table and a premature filesystem resize were
both rejected, followed by successful concurrent writes, growth from 1 to
2 GiB and a verified remount. Stable Btrfs passed with ordinary suspend.
Backports zoned XFS passed realtime resize rejection and subsequent growth.

Four upstream fstests cases ran on nine filesystem/layout/kernel combinations
(36 passes, zero skips). Stable covered native Btrfs mirror/RAID5 and
translated ext4 mirror. Backports covered zoned XFS mirror/RAID5 plus native
Btrfs mirror/RAID5 at both tested geometries and metadata profiles.
[Cases and per-profile results](evidence/m0-m5-vm-acceptance.log).

## Persistent automatic pool balance

The RFC 0022 directory-v2 implementation has an independent
[source manifest](evidence/source-pool-balance.sha256). It is newer than the
frozen live-replacement and checkpointed-recovery snapshots below. The initial
Clang build passes `-Wall -Wextra -Werror`; [behavior](evidence/pool-balance-behavior.log)
and [format](evidence/pool-balance-format.log) cases pass 159 and 11 assertions.
Both also pass Clang ASan/UBSan with leak detection disabled
([behavior](evidence/pool-balance-behavior-asan.log),
[format](evidence/pool-balance-format-asan.log)). The format case covers malformed
flags/epochs/counters/masks and the 64-volume, 128-byte-name scope boundary.

Nine [compatibility regression cases](evidence/pool-balance-regressions.log)
pass 11,721 assertions, including 2,845 interrupted pool-format scenarios, live
leases, local controls, ordinary pool/block behavior and planned replacement
concurrency. The control-socket cases require local Unix socket binding outside
the restricted host sandbox. [Registry validation](evidence/pool-balance-shards.log)
assigns all 91 cases exactly once across eight CI shards; no remote CI execution
is claimed.

The complete [Debian GCC 14 build](evidence/pool-balance-debian-build.log)
includes the ublk frontend; its [focused core checks](evidence/pool-balance-debian-core.log)
also pass 170 assertions. Both kernel jobs use identical CLI SHA256
`338f78bb7619169807f5a4fe433833a6a48c5636158c6a956ebdb880c4cbe0e3`
and ublk SHA256
`ad7b293ee2171b54fea9cba431809c85a79ab0da0c7f213318315030467a0a99`.

The [separate-process file test](evidence/pool-balance-file.log) passes mirror,
RAID5 and RAID6, including three capacity-weighted moves between unequal data
capacities, pause/cancel/resume, stable identity, reordered group/member discovery
and 4/9/36 independent maximum-member-loss combinations. Both the [baseline](evidence/pool-balance-baseline.log) and
[enhanced](evidence/pool-balance-enhanced.log) kernels pass the paired zoned/block
ublk matrix for every layout using the frozen binaries above. Each case pauses
an active move, kills the exporter, reassembles from HDD members, confirms the
source write remains queued while disjoint native/translated writes finish,
resumes, checks fixed block extents, and verifies data under 4/9/36 independent
maximum-loss combinations. These are raw-device traffic tests, not a mounted
filesystem or physical power-cut qualification. The eight Clang ASan/UBSan shards passed 6,700,186 assertions across 40,320 workflows
and 1,074,680 recovery/loss combinations. [Sanitizer matrix](evidence/pool-balance-faults-asan.log).

Seven optimized shards passed. Shard 6 received SIGSEGV during read-only
reassembly in the RAID6 cancellation profile. The original ELF core identifies
crash-before event 310, with members 0 and 2 absent from each group. The call
stack passes through `Store::assemble` and `decode_members` while inserting the
first member name into a local set. At RIP the instruction bytes
`c7 00 01 00 00 00` encode a four-byte store of 1 to [RAX]. RAX, RSI, R12 and
the set header's root pointer all contain `0x5b7a28f3f930`, a readable node in
the process heap. Both the kernel page-fault log and core siginfo identify
`0x5f7a28f3f930` as the unmapped write address. The addresses differ by
`1 << 42`. Under normal x86-64 addressing this instruction cannot calculate
the reported address from those registers. The immediate failure is an
inconsistent execution/fault address on the WSL2 host. The capture cannot
identify the underlying hardware, hypervisor or kernel component. The core
contains no call to `cancel_balance` on the failing stack.

The same optimized binary under GDB and the ASan build each completed this
entire RAID6 cancellation shard with 755 workflows and 36,995 loss combinations.
The first optimized run retains its failed status. Original core SHA256
`b3a784e2c78da2cae9316ebc6c0e963f17834bc3f8024f9c6a7796b8f2094a1b`.
[Kernel fault record](evidence/pool-balance-kernel-fault.log),
[core inspection](evidence/pool-balance-original-core.log),
[first run](evidence/pool-balance-faults.log),
[optimized replay](evidence/pool-balance-optimized-replay.log),
[ASan replay](evidence/pool-balance-asan-replay.log).
On the enhanced Debian VM the exact original Clang executable also passed
shard 54 of 64. This includes crash-before point 310 (`310 % 64 == 54`) with
all 49 independent loss sets. [Original binary VM replay](evidence/pool-balance-original-binary-vm.log).

## Environment

Host: Ubuntu 24.04 userspace on WSL2 kernel `6.18.40.1-microsoft-standard-WSL2`.
No `/dev/kvm` or `/dev/ublk-control` was available on the host. QEMU
`8.2.2 (Debian 1:8.2.2+ds-0ubuntu1.18)` ran with TCG, two vCPUs, 2 GiB RAM,
a 12 GiB qcow2 overlay, and user networking with SSH bound to localhost only.

Guest: official Debian 13 genericcloud amd64 image, downloaded from
[Debian cloud images](https://cloud.debian.org/images/cloud/trixie/latest/).
The image matched the SHA512SUMS entry:

```text
37cb32b320820417eb04b335afcf489bfb4cecce4a957190d09cb2bffbe02b56a1cadd62d78c6ead92aa7839d5ea65e4260f994bbb4b54490df59fdf11ee1d97
```

This digest pins the tested image; do not assume the mutable `latest` URL still
serves it. `scripts/vm/create.py` accepts a local verified image and refuses a
digest mismatch. Keys/images/overlay remain outside the repository. The disposable
image and overlay were retained under `/tmp/taushora-vm` and the same VM was reused
for the later native-core validation. That temporary path is not a build dependency
or permanent archive.

| Component | Tested version |
| --- | --- |
| Earlier baseline guest kernel | `6.12.117+deb13-cloud-amd64`, Debian `6.12.117-1` |
| Generic baseline guest kernel | `6.12.117+deb13-amd64`, Debian `6.12.117-1` |
| Earlier enhanced guest kernel | `7.3.4+deb13-cloud-amd64`, official trixie-backports `7.3.4-1~bpo13+1` |
| Generic enhanced guest kernel | `7.3.4+deb13-amd64`, official trixie-backports `7.3.4-1~bpo13+1` |
| Compiler | Debian GCC 14.2 (`g++` package `4:14.2.0-1`) |
| liburing | Debian `2.9-1` |
| Btrfs tools | Debian `6.14-1` |
| Baseline XFS tools | Debian `6.13.0-2+deb13u1`, not used for native zoned XFS |
| Enhanced XFS tools | Upstream xfsprogs `6.15.0`, built separately in the guest |

The pool frontend tests used a second disposable overlay of the same verified
image, with two TCG vCPUs and 2 GiB RAM, SSH port 22229. It booted
`6.12.117+deb13-cloud-amd64`; do not confuse this with the generic-baseline runs.
The original guest remained active for its independent pool-core fault suite.
An initial frontend run on the original enhanced guest exposed a missing flush
advertisement and an owned-request shutdown deadlock; [failure log](evidence/pool-frontend-initial-failure.log).
The fixed implementation subsequently passed the same three-layout raw matrix
on both baseline cloud and enhanced generic kernels. This does not qualify
Btrfs on the enhanced kernel.

The tested kernels enabled `CONFIG_BLK_DEV_ZONED`, `CONFIG_BLK_DEV_UBLK`,
`CONFIG_BLK_DEV_NULL_BLK`, `CONFIG_BTRFS_FS`, `CONFIG_XFS_FS`, and `CONFIG_XFS_RT`
(built-in or module as applicable). The later rebuild validation also boots the
generic Debian baseline and enhanced kernels. Results below distinguish these
configurations. Real deployment
configuration and hardware still need qualification.
No host kernel, host modules, or physical device contents were changed.

The frontend uses system Linux UAPI headers and liburing directly. Upstream
ublksrv revision `6d0d922614ec18e6f2b5d476af8d540a1d9c1de8` was inspected/built
as an API reference in the guest; the final frontend does not depend on it and
does not vendor its source. The Linux 6.12 driver was inspected to verify
USER_COPY completion and zone-append semantics.

## Disposable-cache source and environment

The cache addition uses [this source manifest](evidence/source-block-cache.sha256)
and [these build/test flags](evidence/block-cache-build.txt). Both guests verified
all source files: [baseline](evidence/block-cache-baseline-source-check.log),
[enhanced](evidence/block-cache-enhanced-source-check.log). Their environments are
recorded [here](evidence/block-cache-baseline-environment.log) and
[here](evidence/block-cache-enhanced-environment.log); the identical Debian-built
CLI/daemon hashes are recorded for [baseline](evidence/block-cache-baseline-binaries.sha256)
and [enhanced](evidence/block-cache-enhanced-binaries.sha256). Earlier result rows
below retain their own historical snapshots and scopes.

## Incremental-GC source and environment

The GC library and complete core suite use the
[core snapshot](evidence/source-incremental-gc-core.sha256). The
[final snapshot](evidence/source-incremental-gc.sha256) additionally prevents
later small writes from starving an earlier deferred mutation. Only the shared
scheduler header and its regression test changed; library sources are identical.
The final scheduler passed separate optimized and sanitizer checks, and every
new VM run below uses the final header. [Build flags and scope](evidence/incremental-gc-build.txt).
The source checks are recorded for the [core build](evidence/incremental-gc-core-source-check.log),
[final baseline](evidence/incremental-gc-baseline-source-check.log) and
[final enhanced](evidence/incremental-gc-enhanced-source-check.log).
Identical final CLI/daemon binaries ran in the [baseline](evidence/incremental-gc-baseline-binaries.sha256)
and [enhanced](evidence/incremental-gc-enhanced-binaries.sha256) environments;
[baseline environment](evidence/incremental-gc-baseline-environment.log),
[enhanced environment](evidence/incremental-gc-enhanced-environment.log).

## Protected paged-index source and environment

The standalone index has a [core snapshot](evidence/source-paged-index-core.sha256)
and a [final snapshot](evidence/source-paged-index.sha256). The latter adds a
persisted membership epoch and fences writes after an unqualified generic Store
member replacement, with a regression adding 10 assertions. All pre-existing
core library sources/headers remain identical to the final incremental-GC snapshot; native/block
formats and filesystem paths do not yet use this index.
[Build flags and exact scopes](evidence/paged-index-build.txt).

The core snapshot passed the [complete Clang suite](evidence/core-paged-index-clang.log):
**630,019 assertions**. Its focused suite passed **23,223 assertions**, including
**5,760** atomic-batch crash/member-loss recovery scenarios, with
[Clang 18](evidence/paged-index-clang.log),
[Debian GCC 14](evidence/paged-index-debian.log), and
[GCC 13 ASan/UBSan](evidence/paged-index-asan.log).
[ThreadSanitizer in the baseline VM](evidence/paged-index-tsan-vm.log) passed the
same focused suite, including concurrent LRU reads and root publication, without
suppressions. Leak detection is disabled for ASan/UBSan.
[Core snapshot source verification](evidence/paged-index-debian-source-check.log),
[environment and binary/archive identities](evidence/paged-index-debian-environment.log),
[host binary hashes](evidence/paged-index-host-binaries.sha256).

The final membership-fence snapshot passes **23,233 assertions** with
[Clang](evidence/paged-index-final-clang.log),
[ASan/UBSan](evidence/paged-index-final-asan.log), and
[Debian GCC 14](evidence/paged-index-final-debian.log).
Final source verification: [host](evidence/paged-index-final-host-source-check.log),
[Debian](evidence/paged-index-final-debian-source-check.log).
Final identities: [host binaries](evidence/paged-index-final-host-binaries.sha256),
[Debian environment and binaries](evidence/paged-index-final-debian-environment.log).
The complete-suite and TSan counts above refer to the preceding core snapshot.
These results validate
the standalone metadata primitive. They do not qualify a paged native/block map
or hardware durability. See [RFC 0016](rfcs/0016-protected-paged-index.md) for remaining
consumer integration, member replacement, recovery-scan and latency limitations.

## Native-owned paged block maps

This later snapshot integrates the index into NativeArray and NativePool block
volumes; it supersedes the standalone-only scope above. The
[core source](evidence/source-paged-block-core.sha256) and
[final source](evidence/source-paged-block.sha256) have identical library and
core-test code. The final source adds a separate maximum-replay test and adjusts
the paged XFS fixture's native-zone count, keeping its exported 512 MiB capacity.
[Build commands and exact scopes](evidence/paged-block-build.txt).

The [complete Clang core](evidence/core-paged-block-clang.log) passes **885,321
assertions**, including **50,790** array data/map/GC crash-plus-loss scenarios,
**24,980** pool crash-plus-independent-group-loss scenarios, and **2,415**
metadata-page reconstruction fault/loss scenarios. A focused **127,678**
assertions pass with [Clang](evidence/paged-block-focused-clang.log) and
[ASan/UBSan](evidence/paged-block-focused-asan.log); this focused run predates
the pool-fault and concurrency registrations. The independent maximum **32-record**
replay test passes **1,200** assertions with
[Clang](evidence/paged-block-replay-clang.log) and
[ASan/UBSan](evidence/paged-block-replay-asan.log), and with
[Debian GCC 14](evidence/paged-block-replay-debian.log). It verifies every supported
member-loss combination and that read-only recovery publishes nothing.
Leak detection is disabled.
The separate [paged pool fault matrix under ASan/UBSan](evidence/paged-block-pool-asan.log)
also passes, including all **24,980** crash-plus-independent-group-loss scenarios.

Debian GCC 14 passes the [capacity test](evidence/paged-block-scaling-debian.log)
at **1,048,577 blocks**, above the old 4 GiB map ceiling, and
[concurrent foreground/GC](evidence/paged-block-concurrency-debian.log).
The same concurrency test passes
[ThreadSanitizer](evidence/paged-block-tsan-vm.log) in the baseline VM, without
suppressions. CLI checks pass all layouts for
[arrays](evidence/paged-block-file.log) and [pools](evidence/paged-block-pool-file.log).

Both [baseline](evidence/paged-block-ublk-baseline.log) and
[enhanced](evidence/paged-block-ublk-enhanced.log) kernels pass all six paged-map
array/pool/layout GC-pressure cases: concurrent direct reads, deferred writes,
flush, complete HDD-only restart oracle, owned-write shutdown and strict scrub.
The enhanced kernel also passes all layouts for
[complete external-cache loss](evidence/paged-block-cache-enhanced.log) and
[paired-pool migration/deferred requests](evidence/paged-block-paired-enhanced.log).
Baseline [ext4 on a paged mirror](evidence/paged-block-ext4-rebuild.log) passes
foreground fsync during member reconstruction, daemon-death recovery, trim,
fsck, GC and final hashes.
Baseline [ordinary XFS on a paged RAID6 pool](evidence/paged-block-xfs-cache.log)
passes overwrite/fsync, trim, daemon death, removal of the complete external
cache, HDD-only remount, `xfs_repair -n`, GC and final hashes. Its first geometry
was [rejected for checkpoint capacity](evidence/paged-block-xfs-capacity-refusal.log);
reducing it to 38 zones was [rejected for GC headroom](evidence/paged-block-xfs-headroom-refusal.log).
The final 39-zone fixture satisfies both checks and retains the same 512 MiB
export. Native checksum metadata remains bounded; these refusals are not a
claim that arbitrary larger geometries now fit.

Source checks: [host](evidence/paged-block-host-source-check.log),
[baseline](evidence/paged-block-baseline-source-check.log),
[enhanced](evidence/paged-block-enhanced-source-check.log).
Binary identities: [host](evidence/paged-block-host-binaries.sha256),
[baseline](evidence/paged-block-baseline-binaries.sha256),
[enhanced](evidence/paged-block-enhanced-binaries.sha256).
Environments: [baseline](evidence/paged-block-baseline-environment.log),
[enhanced](evidence/paged-block-enhanced-environment.log).
These tests qualify the experimental paged block path, not scalable native
checksum metadata, production latency, enhanced Btrfs, or physical-drive durability.

## Live pool administration

[RFC 0019](rfcs/0019-live-pool-control.md) adds same-owner local administration,
sequence preconditions, lease-authorized growth/migration, fixed-range exports
and recovery of a committed but unexported tail. The
[storage-test snapshot](evidence/source-live-control-storage.sha256) predates the
control decoder and frontend fixes; its NativePool storage implementation is
identical to the [current snapshot](evidence/source-live-control.sha256).

| Scope | Measured result |
| --- | --- |
| Clang storage regression | [PASS 94,757 assertions](evidence/live-control-pool-regression.log): 26,880 catalog/allocation/migration fault-plus-loss cases and 2,845 interrupted format cases |
| Owner-authorized growth and initially paused migration | [PASS 35,757 assertions](evidence/live-control-pool-faults.log), including 10,820 crash/torn/dropped/I/O-error and independent group-loss cases; paged native checksums enabled |
| Control socket, final long-message checks | [Clang PASS 37](evidence/live-control-socket-clang.log), [GCC 13 ASan/UBSan PASS 37](evidence/live-control-socket-asan.log); private path/packet guards, byte preservation, bounded errors, timeout without replay, inode-safe cleanup; leak detection disabled |
| Baseline and enhanced kernels, three RAID layouts each | [Baseline PASS](evidence/live-control-baseline-final.log), [enhanced PASS](evidence/live-control-enhanced-final.log): live enrollment/growth, range isolation/reset, paused source and ordered flush, SIGKILL/tail re-export and independent member-loss recovery. Identical GCC 14 binaries, hashes in logs |
| Mounted Btrfs single-device dm resize | **NOT QUALIFIED**: resize and 32-zone dm geometry succeed, but the >old-capacity workload fails ENOSPC after its 385 MiB marker. [Log](evidence/live-control-btrfs-dm-enospc.log), [matching kernel source audit](evidence/live-control-btrfs-zone-cache.txt). Earlier small-payload M0 resize smoke did not prove tail allocation |
| Mounted native zoned XFS, mirror | [PASS](evidence/live-control-xfs-mirror.log): same daemon and mounted filesystem throughout group enrollment, fixed-range growth and dm reload; 1025 MiB payload, SIGKILL/reassembly, complete hashes and protected metadata scrub. This run uses the pre-status snapshot; later UUID status/help changes do not alter storage or I/O |
| Btrfs device-add alternative, mirror | [PASS](evidence/live-control-btrfs-add-mirror.log): live new-group enrollment, a second protected stable pool volume, mounted Btrfs device addition, concurrent fsync, 1025 MiB payload, SIGKILL and complete hashes after both volume exports are restored. Limited alternative; not single-volume resize qualification |
| Native XFS RAID5 | [PASS](evidence/live-control-xfs-raid5.log): final binary, mounted group enrollment/growth, 1025 MiB payload, SIGKILL/reassembly, complete hashes and protected metadata scrub |
| Btrfs device-add alternative, RAID5 | [PASS](evidence/live-control-btrfs-add-raid5.log): final binary, two stable protected volumes, concurrent fsync, 1025 MiB payload and complete post-SIGKILL hashes/scrub; not single-volume resize |
| Native XFS RAID6 | [PASS](evidence/live-control-xfs-raid6.log): final binary, mounted group enrollment/growth, 1025 MiB payload, SIGKILL/reassembly, complete hashes and protected metadata scrub |
| Btrfs device-add RAID6 | [PASS](evidence/live-control-btrfs-add-raid6.log): two stable protected volumes, concurrent fsync, 1025 MiB beyond old capacity, SIGKILL/reassembly, complete hashes and scrub; not single-volume resize |
| Final GCC 14 control/lease tests | [PASS](evidence/live-control-debian-final.log): 40 protocol/concurrency assertions and 40 owning/stable lease assertions |
| Concurrent control clients | [Clang PASS 40](evidence/live-control-concurrency-clang.log) and [TSan PASS 40](evidence/live-control-tsan.log), including protocol guards and 320 competing mutation attempts; no race suppressions, per-process ASLR disabled in baseline VM |
| ASan/UBSan live pool persistence matrix | [PASS 35,757 assertions](evidence/live-control-pool-asan.log), including the same 10,820 fault/loss scenarios and stable/owning lease checks; leak detection disabled |

The mounted Btrfs experiment found that a tail-range flush can carry
`U64_MAX` as its address. Translating that sentinel overflowed. The final frontend
leaves flush/reset-all addressless and the control integration explicitly fsyncs
the tail. The earlier decoder experiment also found the metadata string decoder's
256-byte limit was inappropriate for status JSON; protocol fields now use their
own explicit bounds. A post-SIGKILL recovery check established that dynamic range
exports must accept the same confirmed-dead owned registrations as startup.

Direct zoned UPDATE_SIZE remains unqualified. Growth uses a new range export and
an explicitly owned dm-linear table. No physical-drive or strict-latency claim is
made by these tests.

## Paged native checksum integration

Native checkpoint version 5 adds the internal checksum index described in
[RFC 0018](rfcs/0018-paged-native-checksums.md). The
[core snapshot](evidence/source-native-checksums-core.sha256) and
[final snapshot](evidence/source-native-checksums.sha256) have identical production
sources. The final snapshot adds two joint fault-test registrations and Linux
integration-harness format selection. [Build commands and exact scopes](evidence/native-checksums-build.txt).
Native versions 3/4 retain their previous representation.

The [complete Clang core](evidence/core-native-checksums-clang.log) passes
**949,862 assertions** on the core snapshot. The extra joint fault matrices
below run from the final snapshot and are not part of that full-suite total.

[GCC 13 ASan/UBSan](evidence/native-checksums-asan.log) passes **64,542 assertions**,
including **16,930** native append/reset/finish/remap crash-plus-loss cases,
**1,860** interrupted multi-batch checksum publication cases and **5,260** joint
checksum/block-map reconstruction cases. It also covers wide layouts, growth,
independent pool losses, reset/key reuse and the sparse-file test with **25,000
sealed mirror stripes**, whose checksum contents exceed the old checkpoint while
the new checkpoint remains below **4096 bytes**. Leak detection is disabled.
[Clang joint array/pool faults](evidence/native-checksums-combined-clang.log)
add **333,376 assertions**: **68,490** array data/checksum/map/GC crash-plus-loss
scenarios and **33,380** pool scenarios with independent group losses.
[GCC 13 ASan/UBSan joint faults](evidence/native-checksums-combined-asan.log)
also pass **333,376 assertions** on the final checksum snapshot, with leak
detection disabled. These joint cases are separate from the earlier focused total.

Debian GCC 14 passes [width/sector geometries](evidence/native-checksums-geometry-debian.log)
(2,297 assertions), [three-batch publication](evidence/native-checksums-batches-debian.log)
(2,458), [joint reconstruction](evidence/native-checksums-rebuild-debian.log)
(17,031) and [concurrency](evidence/native-checksums-concurrency-debian.log) (14).
[ThreadSanitizer](evidence/native-checksums-tsan-debian.log) also passes concurrent
foreground/GC with both paged indexes active, without suppressions or a reported race.
The geometry scope includes mirror, RAID5 widths 3–8 and RAID6 widths 4–8 with
512/4096-byte sectors, reduced capacity, finite zone resources, maintenance,
reset/growth and every supported member-loss set. This is simulator geometry
coverage, not wide physical-drive qualification.

Final CLI checks pass all three layouts for [native I/O](evidence/native-checksums-native-file.log),
[block volumes](evidence/native-checksums-block-file.log),
[pool block volumes](evidence/native-checksums-pool-block-file.log),
[native maintenance](evidence/native-checksums-native-maintenance-file.log),
[multi-group growth/migration](evidence/native-checksums-native-pool-file.log),
and [member reconstruction](evidence/native-checksums-rebuild-file.log), including
separate-process `native-step` progress and foreground writes while data copying
is paused. These checks use new disposable regular-file members.

Both [baseline](evidence/native-checksums-pressure-baseline.log) and
[enhanced](evidence/native-checksums-pressure-enhanced.log) kernels pass all six
array/pool/layout GC-pressure cases with **both** paged formats enabled.
The enhanced kernel additionally passes the complete
[cache-loss](evidence/native-checksums-cache-enhanced.log) and
[paired-pool migration/deferred-request](evidence/native-checksums-paired-enhanced.log)
matrices. Baseline [ext4/mirror](evidence/native-checksums-ext4-rebuild.log) passes
foreground fsync during member reconstruction and post-GC hashes;
[ordinary XFS/RAID6](evidence/native-checksums-xfs-cache.log) passes daemon death,
complete external-cache removal, HDD-only recovery, `xfs_repair -n` and post-GC
hashes. Version 5 accepts the original **40-zone** XFS fixture at the same
**512 MiB** exported capacity; it does not need the version-4 checkpoint-headroom
adjustment described in the preceding section.

The Linux adapter and ublk matrix also passes on
[baseline](evidence/native-checksums-linux-baseline.log) and
[enhanced](evidence/native-checksums-linux-enhanced.log) kernels: both sector
sizes and all three layouts, native and translated I/O, absent-member replacement,
pause/foreground writes/resume, reset/reuse, multi-group growth/migration and
independent maximum losses. The harness creates only new memory-backed null_blk
scratch devices. This verifies Linux ioctl, direct-I/O and conventional-prefix
behavior, not physical media durability.
The [initial baseline probe](evidence/native-checksums-linux-baseline-discovery-failure.log)
failed on a temporary device-lock conflict before creating a native array.
Waiting for udev discovery of each new scratch device resolved the run; production
exclusive-open/flock checks were not weakened. The enhanced run used the
[preceding test snapshot](evidence/source-native-checksums-linux-enhanced.sha256)
without that wait; production sources and binaries are identical.

Source checks: [host](evidence/native-checksums-host-source-check.log),
[baseline](evidence/native-checksums-baseline-source-check.log),
[enhanced](evidence/native-checksums-enhanced-source-check.log).
Build identities: [host](evidence/native-checksums-host-binaries.sha256),
[baseline](evidence/native-checksums-baseline-core-binaries.sha256),
[enhanced](evidence/native-checksums-enhanced-core-binaries.sha256).
Environments: [baseline](evidence/native-checksums-baseline-core-environment.log),
[enhanced](evidence/native-checksums-enhanced-core-environment.log).
Faster recovery, larger directory/tail geometries, live member replacement controls, sustained
hardware performance and power-cut qualification remain separate gates.

## Results

| Experiment | Result and scope |
| --- | --- |
| Incremental GC: full Clang core | PASS 606,795 assertions, including all prior core/fault matrices and 23,574 GC work-budget, pressure, restart/cancel, foreground concurrency and maximum-loss assertions. [Full log](evidence/core-incremental-gc-clang.log), [focused log](evidence/incremental-gc-focused-clang.log). Final scheduler fairness follow-up passes 20 separate assertions ([log](evidence/incremental-gc-queue-final.log)); it is not included in the earlier full-suite count. |
| Incremental GC: ASan/UBSan and TSan | PASS 23,574 GC assertions and 90,968 physical-block fault assertions under GCC 13 ASan/UBSan, including 36,630 persistence-fault/member-loss scenarios and continued writes after recovery. [Log](evidence/incremental-gc-asan.log). Final scheduler: [20 sanitizer assertions](evidence/incremental-gc-queue-final-asan.log). TSan passes the 23,574 GC assertions, including concurrent foreground/GC, in the baseline VM without a reported race ([log](evidence/incremental-gc-tsan-vm.log)). Leak checks disabled; TSan uses per-process ASLR disable and no suppressions. |
| Incremental GC: Debian GCC 14 and CLI | PASS focused GC ([log](evidence/incremental-gc-focused-debian.log)) and final queue ([log](evidence/incremental-gc-queue-final-debian.log)). Host CLI regressions pass all three layouts for [ordinary blocks](evidence/incremental-gc-block-file.log) and [pool blocks](evidence/incremental-gc-pool-file.log), including all independent maximum-loss combinations and backing-zone migration. |
| Incremental GC: both VM kernels | PASS all 12 native-array/paired-pool/layout cases: saturated GC, concurrent disjoint direct readers, flush, complete HDD-only restart oracle, shutdown with an owned writer, and strict scrub. Each run records 330–335 GC steps, 322–331 copied records and 3–8 reclaimed zones in its pressure phase. [Baseline](evidence/incremental-gc-ublk-baseline.log), [enhanced](evidence/incremental-gc-ublk-enhanced.log). These counters prove exercised paths; TCG latency and performance are not qualified. |
| Incremental GC: frontend/filesystem regressions | PASS enhanced-kernel [external-cache loss matrix](evidence/incremental-gc-cache-regression.log) and [paired-pool deferral/migration/shutdown matrix](evidence/incremental-gc-paired-regression.log), all layouts. Baseline [ext4/mirror](evidence/incremental-gc-ext4-mirror.log) and [ordinary XFS/RAID6](evidence/incremental-gc-xfs-raid6.log) pass overwrite/fsync, trim, daemon death, complete cache removal, fsck, GC and final hashes. |
| Disposable record cache: complete Clang core | PASS 583,205 assertions on the cache snapshot, including all prior core matrices plus the cache and cache/HDD-fault cases. [Full log](evidence/core-block-cache-clang.log). |
| Disposable record cache: focused cores | PASS: 29 + 2,738 assertions each with Clang and Debian GCC for format, role/ownership, corruption, reordered/torn cache persistence, shared owners, reattachment, one-slot pressure, GC, tombstones, independent maximum HDD losses and pool isolation. [Clang](evidence/block-cache-focused-clang.log), [Debian](evidence/block-cache-focused-debian.log). |
| Disposable record cache: ASan/UBSan | PASS 93,733 assertions, including 36,630 HDD write/discard/GC crash-plus-member-loss scenarios with cache attached or offline. GCC 13 O1, leak detection disabled. [Log](evidence/block-cache-asan.log). |
| Disposable record cache: ThreadSanitizer | PASS 29 record-cache/concurrent-owner assertions and 2,738 block-cache assertions in the baseline VM, without reported races. GCC 13 instrumented build; per-process `setarch x86_64 -R`, no suppression. [Log](evidence/block-cache-tsan-vm.log). |
| Disposable record cache: both VM kernels | PASS all three layouts, native-array conventional and paired pool exports on both kernels. Direct I/O proves cache hits; corrupt cache data falls back; truncating the attached cache disables it; subsequent HDD writes/discard survive absent-cache startup, daemon SIGKILL, cache replacement and pool maximum member loss. Selecting an HDD member as cache fails safely. [Baseline](evidence/block-cache-ublk-baseline.log), [enhanced](evidence/block-cache-ublk-enhanced.log). These are disposable regular-file cache tests, not SSD hardware power cuts. |
| Disposable record cache: ordinary filesystems | PASS all six baseline cases: ext4 and ordinary XFS on mirror/RAID5/RAID6 translated pools, eight-slot cache saturation, overwrite/fsync, trim, daemon kill, complete external-cache removal, HDD-only remount, fsck, GC and final hashes. ext4: [mirror](evidence/block-cache-ext4-mirror.log), [RAID5](evidence/block-cache-ext4-raid5.log), [RAID6](evidence/block-cache-ext4-raid6.log). XFS: [mirror](evidence/block-cache-xfs-mirror.log), [RAID5](evidence/block-cache-xfs-raid5.log), [RAID6](evidence/block-cache-xfs-raid6.log). |
| Cache integration: pool CLI regression | PASS all three layouts, migration of all translated backing zones, GC, process recovery and all 4/9/36 independent maximum-loss combinations. [Log](evidence/block-cache-pool-file.log). |
| Pool translation and shared views: Clang 18 | PASS full core suite: 489,473 assertions, including 14,900 new translated write/discard/GC crash-plus-independent-group-loss scenarios, concurrent zoned/block views, migration/reopen and lease fencing. [Full log](evidence/core-pool-block-clang.log). |
| Pool translation: GCC 13 ASan/UBSan | PASS 75,755 pool translation/fault assertions and 107 frontend assertions; leak detection disabled. [Log](evidence/pool-block-asan.log). |
| Pool translation: ThreadSanitizer | PASS 1,781 pool translation/concurrency assertions and 115 shared-native-view assertions in the baseline VM, with no reported race. The GCC 13 instrumented host build runs with the guest's libtsan2 under `setarch x86_64 -R` for that process only. [Log](evidence/pool-block-tsan-vm.log), [runtime and binary record](evidence/pool-block-baseline-environment.log). The host itself could not start TSan because of its address-space layout: [startup failure](evidence/pool-block-tsan-host-unavailable.log). |
| Pool translation: process-level recovery | PASS mirror/RAID5/RAID6 CLI overwrite, discard, GC, migration of every backing zone, and all 4/9/36 independent maximum-loss combinations. [Host log](evidence/pool-block-file.log), [Debian GCC 14 log](evidence/pool-block-file-debian.log). |
| Paired pool exports: baseline and enhanced | PASS all three layouts on both kernels: paused zoned-source requests, concurrent translated metadata and unrelated-zone progress, ordered flush, SIGKILL/reopen, independently degraded read-only data and metadata, and shutdown with a pending request. [Baseline](evidence/pool-paired-ublk-baseline.log), [enhanced](evidence/pool-paired-ublk-enhanced.log). Debian GCC 14 focused core checks: [log](evidence/pool-block-focused-debian.log). |
| Shared pool session regressions | PASS original pool zoned deferred-I/O matrix and complete Linux null_blk adapter/native/block/pool matrix on baseline kernel with the new core/frontend. [Zoned regression](evidence/pool-paired-zoned-regression.log), [Linux regression](evidence/pool-block-linux-regression.log). |
| Ordinary filesystems on pool translation | PASS on baseline kernel, ext4 and ordinary XFS across two groups in all three layouts: overwrite/fsync, trim, daemon-death recovery, filesystem check, GC and post-GC hashes. ext4: [mirror](evidence/pool-block-ext4-mirror.log), [RAID5](evidence/pool-block-ext4-raid5.log), [RAID6](evidence/pool-block-ext4-raid6.log). XFS: [mirror](evidence/pool-block-xfs-mirror.log), [RAID5](evidence/pool-block-xfs-raid5.log), [RAID6](evidence/pool-block-xfs-raid6.log). These test fixed conventional capacity, not translated-volume growth. |
| Actual multi-group XFS growth: all layouts | PASS on enhanced generic kernel: paired protected metadata/realtime export, offline enrollment of a new group, preserved metadata and old data extents, actual 1-to-2 GiB realtime growth, online XFS resize, 1025 MiB payload, full hashes after SIGKILL/re-export and strict pool/block scrub. [Log](evidence/pool-xfs-mirror.log). RAID5 ([log](evidence/pool-xfs-raid5.log)) and RAID6 ([log](evidence/pool-xfs-raid6.log)) also passed the complete workload. All three completed logs use the historical pool-block source snapshot. |
| Linux members: baseline cloud kernel | PASS on `6.12.117+deb13-cloud-amd64`: 512/4096 sectors, reduced capacity, raw finite-resource adapter checks, mirror/RAID5/RAID6, native and translated data, replacement, two-group growth/migration and every independent maximum-loss combination. Native/block/pool ublk I/O, fsync and daemon-SIGKILL reassembly also pass. Fresh memory-backed null_blk only. [Log](evidence/linux-zoned-baseline.log). |
| Linux members: enhanced generic kernel | PASS on `7.3.4+deb13-amd64`, the same complete Linux-member and ublk matrix. [Log](evidence/linux-zoned-enhanced.log). Each platform includes 58 direct adapter assertions per sector size. These do not test guest-power-loss persistence. |
| Linux adapter: sanitizer and factory regressions | PASS: the adapter and dedicated raw kernel test are instrumented with GCC 14 ASan/UBSan in the enhanced VM; the other linked core objects/CLI remain optimized unsanitized in this run. [Log](evidence/linux-zoned-adapter-asan.log). Fresh complete host builds pass Linux regular-file guards (8), file-zoned regression (21) and frontend regression (83) under [Clang](evidence/core-linux-guards-clang.log) and [GCC ASan/UBSan](evidence/core-linux-guards-asan.log). Existing [file/native/pool](evidence/linux-factory-file-regression.log) and [replacement](evidence/linux-factory-rebuild-regression.log) CLI regressions pass through the new factory. Leak detection disabled for sanitizer runs. |
| Pool zoned frontend: Clang 18, GCC 13 ASan/UBSan, Debian GCC 14 | PASS: 83 focused assertions per compiler, including 75 new pool-dispatch checks for both sector sizes and all three layouts plus existing frontend cases. This supplements the pool-core full suites below. [Clang](evidence/core-pool-frontend-clang.log), [ASan/UBSan](evidence/core-pool-frontend-host-asan.log), [Debian](evidence/core-pool-frontend-debian.log). |
| Pool zoned frontend: baseline cloud kernel | PASS on mirror/RAID5/RAID6: held source write during paused movement, unrelated-zone write completion, ordered flush, SIGUSR2 promotion, acknowledged data after daemon SIGKILL, independently degraded read-only export, and shutdown with an owned request. Client descriptors close after pending I/O fails, before synchronous registration deletion completes. [Log](evidence/pool-ublk-baseline.log), [environment/source verification](evidence/pool-frontend-environment.log), [build record](evidence/pool-frontend-build.log). |
| Pool zoned frontend: enhanced generic kernel | PASS on `7.3.4+deb13-amd64`, all three layouts, repeating the baseline direct-I/O matrix including ordered flush and shutdown of deferred writes. This reruns the initially failing kernel variant after the fix. [Log](evidence/pool-ublk-enhanced.log), [environment/source/binaries](evidence/pool-frontend-enhanced-environment.log). |
| Multi-group Btrfs growth: mirror | PASS on baseline cloud kernel: enroll a new mirror group with the export closed, preserve UUID/prefix extents, grow the actual volume from 1 to 2 GiB, re-export 32 zones, resize mounted Btrfs, write/fsync 1025 MiB with compression disabled, SIGKILL/re-export, verify complete payload hashes and strict pool scrub. This exceeds the original device's entire capacity; it is not a dm-only growth test. That historical snapshot did not implement live enrollment. [Log](evidence/pool-btrfs-mirror.log). XFS results are listed separately above. |
| Multi-group Btrfs growth: RAID5 | PASS on baseline cloud kernel with the same actual 1-to-2 GiB growth, 1025 MiB payload, post-SIGKILL complete hashes and strict pool scrub. [Log](evidence/pool-btrfs-raid5.log). |
| Multi-group Btrfs growth: RAID6 | PASS on baseline cloud kernel with the same actual 1-to-2 GiB growth, 1025 MiB payload, post-SIGKILL complete hashes and strict pool scrub. [Log](evidence/pool-btrfs-raid6.log). All three layouts qualify this bounded offline-enrollment/online-filesystem-resize scenario. Live enrollment is tested separately above. |
| Pool frontend shared worker: native Btrfs regression | PASS on baseline cloud kernel, mirror NativeArray: clean-unmount SIGKILL/re-export, remount, payload hashes and 1-to-2 GiB dm growth. This is a single-array regression, not multi-group growth evidence. [Log](evidence/pool-frontend-native-btrfs-regression.log). |
| Pool frontend shared worker: conventional ext4 regression | PASS on baseline cloud kernel, RAID5 NativeArray: overwrites/fsync, trim, daemon-death recovery, fsck and physical GC. [Log](evidence/pool-frontend-block-ext4-regression.log). |
| Multi-group pool: host Clang 18 O2 | PASS: 413,613 assertions, including 26,880 catalog/allocation/migration crash plus independent group-loss scenarios, 2,845 resumable pool-format faults, read-only catalog fencing, full-zone append bounds, and all preceding core matrices. [Log](evidence/core-pool-clang.log), [source](evidence/source-pool.sha256). |
| Multi-group pool: GCC 13 ASan/UBSan O1 | PASS: 413,613 assertions on the same pool-core snapshot, including all catalog/format fault matrices and previous core cases. Host LeakSanitizer disabled. [Log](evidence/core-pool-host-asan.log), [build flags](evidence/pool-build.log). |
| Multi-group pool: host CLI | PASS on mirror/RAID5/RAID6: stable volume growth, move pause/resume/cancel, unrelated writes, reordered discovery, missing-group isolation, and every independent maximum-loss combination across three groups (8/27/216). [Log](evidence/pool-file-host.log). |
| Multi-group pool: Debian GCC 14 O2 | PASS: 413,613 assertions on the enhanced generic guest, including all pool/core fault matrices. The separate-process CLI also passed all three layouts and all independent maximum-loss combinations. [Core log](evidence/core-pool-debian.log), [CLI log](evidence/pool-file-debian.log). |
| Multi-group pool: Debian GCC 14 build | PASS: fresh strict O2 build of all core sources, tests, CLI and ublk target. [Environment, manifest verification and binary hashes](evidence/pool-environment.log), [flags](evidence/pool-build.log). Runtime results are recorded separately. |
| Native maintenance final: host Clang 18 O2 | PASS: 318,827 assertions, including 23,040 maintenance lifecycle crash/member-loss scenarios, 2,310 maintenance-to-replacement enrollment faults with absent original members, the one-spare/one-open-zone foreground-remap boundary, and all preceding fault matrices. [Log](evidence/core-maintenance-clang.log). |
| Native maintenance final: GCC 13 ASan/UBSan O1 | PASS: 318,827 assertions on the same final source, including lifecycle and preemption faults; host LeakSanitizer disabled. [Log](evidence/core-maintenance-host-asan.log), [build record](evidence/maintenance-build.log). |
| Native maintenance final: Debian GCC 14 O2 | PASS: 318,827 assertions on the enhanced generic guest, including all eight recorded fault matrices, maintenance preemption and finite-resource foreground remapping. [Log](evidence/core-maintenance-debian.log). |
| Native maintenance final: protected zoned XFS | PASS on enhanced generic kernel for scrub and intra-group relocation on mirror/RAID5/RAID6: foreground fsync, concurrent 1-to-2 GiB dm growth, job completion, maximal-loss read-only mounts and native/block scrubs. [Scrub mirror](evidence/maintenance-scrub-mirror.log), [RAID5](evidence/maintenance-scrub-raid5.log), [RAID6](evidence/maintenance-scrub-raid6.log); [relocation mirror](evidence/maintenance-rebalance-mirror.log), [RAID5](evidence/maintenance-rebalance-raid5.log), [RAID6](evidence/maintenance-rebalance-raid6.log); [environment/source hashes](evidence/maintenance-environment.log). |
| Native maintenance final: Debian CLI | PASS on all three layouts, including independent-process zone steps and absent-member replacement preemption. [Log](evidence/maintenance-file-debian.log). |
| Native scrub/relocation: initial host Clang 18 O2 | PASS: 309,114 assertions, including 23,040 new maintenance lifecycle crash/member-loss scenarios and all preceding fault matrices. Tests cover persisted pause/cancel/progress, foreground mutation, restart, corrupt scratch rejection and measured stripe-I/O bounds. [Log](evidence/core-maintenance-initial-clang.log). |
| Native scrub/relocation: independent CLI processes | PASS on mirror/RAID5/RAID6: paused foreground native/block writes, completion, one process per durable zone step, cancellation, strict scrub, every maximal-loss member set and replacement preemption with the old member absent. [Log](evidence/maintenance-file.log). |
| Native maintenance: replacement preemption and resource boundary | PASS: 2,310 crash-before/after, torn, dropped and I/O-error enrollment scenarios, with original failed members absent. Checks durable preemption, reconstructed data, completion and scrub; also verifies foreground remapping with one spare band and a one-open-zone limit. [Log](evidence/maintenance-preemption.log). |
| Native maintenance: initial GCC 13 ASan/UBSan and Debian GCC 14 | PASS: 309,114 assertions each before the replacement-preemption addition; host LeakSanitizer disabled. [ASan/UBSan](evidence/core-maintenance-initial-host-asan.log), [Debian](evidence/core-maintenance-initial-debian.log), [initial source](evidence/source-maintenance-initial.sha256). |
| Native maintenance: initial protected XFS | PASS on enhanced generic kernel: scrub and intra-group relocation under foreground fsync plus 1-to-2 GiB dm growth, followed by maximal-loss read-only mounts and strict scrubs. All three layouts passed. [Scrub mirror](evidence/maintenance-initial-scrub-mirror.log), [RAID5](evidence/maintenance-initial-scrub-raid5.log), [RAID6](evidence/maintenance-initial-scrub-raid6.log); [relocation mirror](evidence/maintenance-initial-rebalance-mirror.log), [RAID5](evidence/maintenance-initial-rebalance-raid5.log), [RAID6](evidence/maintenance-initial-rebalance-raid6.log). These initial runs precede the replacement-preemption refinement. |
| Protected native XFS: shared-array exports | PASS on enhanced generic `7.3.4+deb13-amd64`, mirror/RAID5/RAID6: both metadata and realtime devices use the protected array; partial-startup rollback preserves an occupied second device; clean-unmount daemon-death recovery; absent-member reconstruction, fsync during rebuilding, 1-to-2 GiB dm growth; one maximal-loss read-only mount per layout (one missing member for mirror/RAID5, two for RAID6), retaining the rebuilt member; native and block scrub. [Mirror](evidence/protected-xfs-mirror.log), [RAID5](evidence/protected-xfs-raid5.log), [RAID6](evidence/protected-xfs-raid6.log), [environment/source hashes](evidence/protected-xfs-environment.log). |
| Shared-export frontend: single-device ext4 regression | PASS on enhanced generic kernel, conventional RAID5: foreground overwrite/fsync during native rebuild, completed rebuild, trim, clean-unmount daemon death, read-only fsck, physical GC and remount/hash checks. [Log](evidence/protected-xfs-ext4-regression.log). |
| Shared native/block views: host Clang 18 O2 | PASS: 236,189 assertions, including all preceding fault matrices, lease ownership/bypass rejection, concurrent native append and block GC, view reopening and array restart. [Log](evidence/core-protected-xfs-clang.log). |
| Shared native/block views: GCC 13 ASan / UBSan O1 | PASS: 236,189 assertions with the same fault matrices and shared-view cases; host LeakSanitizer disabled. [Log](evidence/core-protected-xfs-host-asan.log), [build flags and binary hashes](evidence/protected-xfs-build.log). |
| Shared native/block views: Debian GCC 14 O2 | PASS: 236,189 assertions on the enhanced generic guest, including all six fault matrices and shared-view concurrency/recovery. [Log](evidence/core-protected-xfs-debian.log); source and binaries verified in the environment record above. |
| Incremental rebuild scanning: host Clang 18 O2 | PASS: 236,075 assertions, retaining all six recorded fault matrices and adding measured stripe-I/O bounds, long/corrupt prefixes, scan restarts, foreground mutations during final verification and one-step-per-process metadata repair/replacement; [log](evidence/core-scan-clang.log). |
| Incremental rebuild scanning: GCC 13 ASan / UBSan O1 | PASS: 236,075 assertions with the same matrices and incremental-scan tests; host LeakSanitizer disabled. [log](evidence/core-scan-host-asan.log). |
| Incremental rebuild scanning: Debian GCC 14 O2 | PASS: 236,075 assertions on the generic baseline kernel; the log includes verification of the source manifest. [log](evidence/core-scan-debian.log), [build/source verification](evidence/rebuild-scan-build.log). |
| Incremental rebuild scanning: separate-process native CLI | PASS on mirror/RAID5/RAID6: original pause/recovery cases plus a 3 MiB payload and tail, repeated `native-step` across prefixes larger than a scan quantum, strict scrub and every maximum-tolerance member-loss combination; [log](evidence/rebuild-scan-file.log). |
| Incremental rebuild scanning: CLI ASan / UBSan | PASS for the same three-layout long-prefix and member-loss cases under the GCC 13 debug sanitizer build; host LeakSanitizer disabled. [log](evidence/rebuild-scan-file-asan.log). |
| Incremental rebuild scanning: Btrfs, generic baseline | PASS on mirror/RAID5/RAID6 with foreground fsync, concurrent 1-to-2 GiB dm-linear growth, completed rebuilding, remount/hash verification and strict native scrub; [log](evidence/rebuild-scan-btrfs.log). |
| Incremental rebuild scanning: ext4, generic baseline | PASS on conventional RAID5 with foreground overwrite/fsync, completed rebuilding, trim, daemon-death recovery, read-only fsck, physical GC and remount/hash verification; [log](evidence/rebuild-scan-ext4.log). |
| Incremental rebuild scanning: native XFS, generic enhanced | PASS on `7.3.4+deb13-amd64` for mirror/RAID5/RAID6: foreground fsync, concurrent 1-to-2 GiB dm growth, completed rebuilding, remount/hash verification and strict scrub; [log](evidence/rebuild-scan-xfs-generic.log), [kernel/configuration, tools and source verification](evidence/rebuild-scan-enhanced-environment.log). XFS metadata still uses the separate guest loopfile. |
| Native member rebuild: preceding host Clang 18 O2 | PASS: 233,215 assertions, including 1,988 interrupted enrollment/data/tail cases, 2,065 foreground append/reset/finish cuts during rebuilding, 16,570 native placement fault/member-loss scenarios and 36,630 conventional block fault/member-loss scenarios; [log](evidence/core-rebuild-clang.log). |
| Native member rebuild: preceding GCC 13 ASan / UBSan O1 | PASS: 233,215 assertions, including the same rebuild and foreground-failure cases as the preceding Clang suite; LeakSanitizer disabled for the host sandbox. [log](evidence/core-rebuild-host-asan.log). |
| Native member rebuild: preceding Debian GCC 14 O2 | PASS: 233,215 assertions on the generic baseline guest, including the same rebuild, foreground-failure, resource-recovery and block fault matrices; [log](evidence/core-rebuild-debian.log). |
| Native member rebuild: separate-process CLI under ASan / UBSan | PASS on mirror/RAID5/RAID6: enrollment with the old member absent, durable pause/resume, writes to both native and translated volumes, strict scrub, stale-member quarantine and every maximum-tolerance member-loss combination; [log](evidence/rebuild-file-asan.log). Preceding GCC 13 debug build, host LeakSanitizer disabled. |
| Native member rebuild: initial host core snapshot | PASS: 223,862 assertions under both Clang O2 and GCC 13 ASan/UBSan O1 before the additional foreground-fault/open-zone-resource cases; [Clang](evidence/core-rebuild-initial-clang.log), [sanitizers](evidence/core-rebuild-initial-asan.log). |
| Filesystem I/O during native member rebuild | PASS: ext4 and conventional XFS each on mirror/RAID5/RAID6. A paused enrollment is mounted, fsync traffic starts, then copying resumes; completion, hashes, read-only fsck, GC and remount pass. [ext4 RAID5](evidence/rebuild-ext4-raid5.log), [other five combinations](evidence/rebuild-conventional.log). |
| Zoned XFS during native member rebuild | PASS on enhanced profile for mirror/RAID5/RAID6: foreground fsync plus concurrent 1-to-2 GiB dm-linear growth, completed rebuilding, remount/hash checks and strict native scrub; [log](evidence/rebuild-zoned-xfs.log). Conventional XFS metadata is still on the separate guest loopfile for these zoned tests. |
| Btrfs during native member rebuild, generic baseline | PASS on `6.12.117+deb13-amd64` for mirror/RAID5/RAID6: foreground fsync, concurrent 1-to-2 GiB dm-linear growth, completed rebuilding, remount/hash checks and strict native scrub. Uses the preceding rebuild source including interrupted-open recovery; [log](evidence/rebuild-generic-btrfs.log), [versions/configuration and source verification](evidence/rebuild-generic-environment.log). |
| Conventional ext4 during member rebuild, generic baseline | PASS on RAID5 with the preceding rebuild source: foreground fsync during copying, completion, trim, daemon-death recovery, read-only fsck, physical GC and remount/hash checks; [log](evidence/rebuild-generic-ext4.log). |
| Conventional translation: host Clang 18 O2 | PASS: 213,081 assertions, including 36,630 physical block overwrite/discard/GC crash/member-loss scenarios and maximum-admitted-capacity churn; [log](evidence/core-block-clang.log). |
| Conventional translation: host GCC 13 ASan / UBSan | PASS: 213,081 assertions at O1, LeakSanitizer disabled for the host sandbox; [log](evidence/core-block-host-asan.log). |
| Conventional translation: Debian GCC 14 O2 | PASS: 213,081 assertions with the same 36,630 block fault/member-loss scenarios; [log](evidence/core-block-debian.log). |
| Conventional ext4 and XFS | PASS on enhanced guest kernel, each on mirror/RAID5/RAID6: random overwrites/fsync, trim, killed-daemon reassembly, read-only filesystem checks, physical GC and another remount/hash check. Both filesystem data and metadata use the translated volume. [ext4 mirror](evidence/block-ext4-mirror.log), [remaining five combinations](evidence/block-filesystems.log). |
| Conventional member-file CLI | PASS: 80 batched overwrites per layout, automatic physical GC, discard, separate-process recovery and all maximum-tolerance member-loss combinations; [log](evidence/block-file.log). |
| Persistent native snapshot: Debian GCC 14 core suite | PASS: 110,223 assertions, including 1,950 checkpoint crash/member-loss, 1,505 interrupted replacement/resume and 16,480 native append/remap/reset/finish crash/member-loss scenarios; [log](evidence/core-persistent-debian.log) |
| Persistent native snapshot: host GCC 13 / Clang 18 | PASS: 110,223 assertions each; [ASan/UBSan log](evidence/core-persistent-host-asan.log), [Clang release log](evidence/core-persistent-clang.log) |
| Persistent native member files | PASS: separate-process full-stripe/tail write and reopen, named volume reset/growth, and permitted member loss on mirror/RAID5/RAID6; [log](evidence/native-file.log) |
| Persistent native zoned XFS | PASS on enhanced kernel for mirror, RAID5 and RAID6: daemon SIGKILL, re-export from the same files, remount/hash verification, concurrent fsync and 1-to-2 GiB dm growth; [RAID5](evidence/native-xfs-raid5.log), [mirror/RAID6](evidence/native-xfs-mirror-raid6.log). Final atomic shutdown handling also passed a [RAID5 repeat](evidence/native-xfs-shutdown-check.log). |
| Persistent native Btrfs | PASS on baseline kernel for mirror, RAID5 and RAID6 with the same persistence and filesystem growth checks; [log](evidence/native-btrfs.log) |
| Ungraceful guest restart | PASS: acknowledged RAID5 full stripe plus tail recovered from member files after direct reboot without guest sync, with each one-member omission; independently generated payload and strict scrub; [log](evidence/native-guest-restart.log). QEMU and host storage were not power-cut. |
| Persistent file-array acceptance | PASS: separate-process create/write/reopen, replacement/resume, consecutive repair and supported member loss for mirror, RAID5 and RAID6; [log](evidence/file-array.log) |
| Earlier full ASan / UBSan / LeakSanitizer run | PASS in the VM with all three enabled: 21,398 assertions on the earlier checkpoint-only revision; [log](evidence/sanitizers-vm.log) |
| Earlier focused ASan / UBSan / LeakSanitizer run | PASS: file adapter (21), physical zones (157), native placement (145), native volumes (196); [log](evidence/native-sanitizers-vm.log). That revision’s full fault matrix ran with ASan/UBSan on the host, without LeakSanitizer. |
| Persistent native adapter ASan / UBSan / LeakSanitizer | PASS in VM: persistent zoned files (21 assertions) and replicated native tails (25); [log](evidence/native-persistent-sanitizers.log). |
| Zoned ublk feature negotiation | PASS: flags mask 510 on baseline, 2097151 on enhanced; ZONED and USER_COPY negotiated explicitly |
| Zoned frontend operations | Report/open/close/finish/reset, sequential I/O, overwrite rejection and filesystem append workloads exercised |
| Earlier volatile baseline Btrfs through dm-linear | PASS for small-payload smoke only (does not qualify appended-zone allocation; see live-control ENOSPC above): format/mount/remount, fsync workload, failed target reload, 1 GiB to 2 GiB online growth with concurrent writes, payload checks; [log](evidence/btrfs-baseline.log) |
| Earlier volatile zoned XFS | PASS: separate ordinary VM-backed metadata, format/mount/remount, 1 GiB to 2 GiB realtime growth under concurrent writes, payload checks; [log](evidence/xfs-enhanced.log) |
| Enhanced Btrfs | **NOT QUALIFIED** on both enhanced cloud and generic `7.3.4+deb13` kernels: first 1 MiB fsync remained waiting in `cow_file_range`. The cloud run reproduced on fresh ublk and independent memory-backed null_blk; [cloud ublk evidence](evidence/btrfs-enhanced-gap.log), [null_blk evidence](evidence/nullblk-enhanced-gap.log). The generic recheck used the final incremental-GC daemon and reproduced the wait with a 150-second timeout; [probe log](evidence/btrfs-generic-enhanced-gap.log), [kernel stack](evidence/btrfs-generic-enhanced-stack.log), [wrapper](evidence/btrfs-generic-enhanced-probe.sh), [clean reboot verification](evidence/btrfs-generic-enhanced-cleanup.log). |
| Direct zoned ublk size update | **NOT QUALIFIED:** update returned success and capacity doubled, but kernel `nr_zones` remained 16 instead of 32; original payload/pointer preserved; [log](evidence/direct-grow-enhanced.log) |
| Daemon death | Kernel removed the unmounted scratch device after SIGKILL; subsequent open failed promptly with ENOENT; no replay enabled; [log](evidence/daemon-death.log) |

The preceding persistent native core evidence corresponds to [this source manifest](evidence/source-persistent.sha256).
That manifest pins the native snapshot before conventional translation; files changed
by later work are expected to differ. The block-translation snapshot is
[source-block.sha256](evidence/source-block.sha256). The initial native rebuild
filesystem runs and 223,862-assertion core runs correspond to
[source-rebuild-initial.sha256](evidence/source-rebuild-initial.sha256). The
233,215-assertion source, including foreground-fault and open-zone-resource
recovery cases, is [source-rebuild.sha256](evidence/source-rebuild.sha256). The
preceding generic-baseline Btrfs/ext4 rebuild runs and GCC 14 core suite use that
snapshot. The incremental-scan implementation and publication-resume fix are
pinned by [source-scan.sha256](evidence/source-scan.sha256). The shared-array
protected-XFS snapshot is [source-protected-xfs.sha256](evidence/source-protected-xfs.sha256).
The native scrub/relocation extension is [source-maintenance.sha256](evidence/source-maintenance.sha256).
The pool translation/shared-export snapshot is [source-pool-block.sha256](evidence/source-pool-block.sha256).
The product/core-test sources are identical for the full Clang run, sanitizer
runs and fresh GCC 14 guest builds. The process-level script was strengthened
without product-code changes to migrate all backing zones after GC, and rerun.
The [build record](evidence/pool-block-build.log) records compiler flags and scope.

The Linux adapter snapshot is [source-linux-zoned.sha256](evidence/source-linux-zoned.sha256).
Both guests verify every entry: [baseline](evidence/linux-zoned-baseline-source-check.log),
[enhanced](evidence/linux-zoned-enhanced-source-check.log).
The [build record](evidence/linux-zoned-build.log) distinguishes fully rebuilt host
binaries, reused unchanged guest core objects and the adapter-only guest sanitizer
scope. It supplements the earlier full core fault suites; no new full-suite count
is claimed for this snapshot.

The later multi-group pool snapshot is [source-pool.sha256](evidence/source-pool.sha256).
The subsequent deferred-request pool frontend is [source-pool-frontend.sha256](evidence/source-pool-frontend.sha256);
verify it with `sha256sum -c docs/evidence/source-pool-frontend.sha256` from the repository root.
The initial failed frontend is pinned separately by [source-pool-frontend-initial.sha256](evidence/source-pool-frontend-initial.sha256).
Historical manifests intentionally differ from current source.
The older `source-native.sha256` describes the preceding in-memory native revision.
The persistent tests exercise zoned emulators backed by regular files, not actual
host-managed disks. Earlier single-array growth tests expose an already allocated
native volume through dm-linear. The later mirror pool-growth test instead
enrolls another group and extends the actual extent map, with the export closed
for enrollment. Neither path proves live in-daemon group enrollment.
The earlier native-XFS harness uses a separate guest metadata loopfile. The
protected-XFS harness instead uses a 512 MiB translated metadata volume and a
2 GiB native realtime volume on the same array. Its degraded mounts use
`ro,norecovery`, with both exports and member adapters opened read-only.

The preceding block snapshot was compiled with host GCC `13.3.0-6ubuntu2~24.04.1`
at `-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer`, host Clang
`18.1.3 (1ubuntu1)` at O2, and guest GCC 14 at O2. Each full suite passed 213,081
assertions. LeakSanitizer was disabled for the host full suite; the separate VM
LeakSanitizer evidence above covers the earlier file/tail adapters, not the new
block translation. The unprivileged block-file integration used host GCC 13 O2.

Conventional tests use 64 MiB ext4 and 512 MiB XFS volumes over the persistent
native backend. They include filesystem metadata/journals, unlike the separate
metadata loopfile in the earlier zoned-XFS tests. A clean unmount precedes daemon
SIGKILL; these runs do not claim live mounted-filesystem power-cut recovery or
kernel request replay. Synchronous GC can pause for a substantial time in TCG;
these are correctness experiments, not throughput or latency qualification.
The in-memory suite additionally fills every admitted logical block and exercises
repeated overwrites, discard and GC at that occupancy.

Native rebuilding is tested as a durable enrollment followed by background data
copying. Enrollment is initiated with the export closed; these filesystem tests
do not claim a live in-daemon enrollment RPC. Targets are excluded from ordinary
reads until their per-zone verification/completion is durable. The initial VM
rebuild runs use the pre-refinement snapshot; the subsequent resource fix closes
interrupted physical opens and reclaims orphan bands before copying. The one-open-
zone recovery boundary is covered in the core suite. The later incremental-scan
implementation also bounds prefix, source and final stripe verification per
call. Instrumented tests bound aggregate zoned data reads/writes by
`(members + 2) * quantum`; tail records, CMR publication and zone reports remain
separate costs. Foreground remapping and GC are still synchronous, so this is not
a strict total-I/O or latency qualification.

The Btrfs comparison narrows the enhanced-profile issue beyond the new transport,
but does not establish whether the cause is the kernel, tools, geometry, or the
TCG environment. Do not label it a confirmed upstream kernel defect. The newer
generic-enhanced XFS results do not qualify Btrfs there: the generic Btrfs
recheck also waited in `cow_file_range`. A different maintained enhanced pairing
or a diagnosed and verified fix is still needed before claiming Btrfs support.

For subsequent frontend work, prefer fixed-size hidden zoned devices plus
dm-linear. The direct-growth experiment demonstrates why capacity alone is not
an acceptance test. Successful `dmsetup reload` also does not prove a table is
usable: an unaligned inactive table was accepted during investigation. The
finished test uses a nonexistent target to exercise explicit reload failure and
checks original capacity, subsequent valid growth, and file contents.

## Reproduction and boundaries

Follow [the VM guide](../scripts/vm/README.md). The scripts refuse non-QEMU hosts
and require the explicit disposable-guest marker. They operate only on lab
exports 20–31. The single native filesystem script reserves 28; the protected-XFS
script reserves both 28 and 29. The earlier zoned-XFS experiments use a separate
guest metadata image; protected-XFS runs store metadata on the array itself.
Neither path uses an external cache.

The XFS tools came from the upstream `xfsprogs-6.15.0.tar.xz` release. Build
dependencies included libinih, liburcu, uuid, libblkid, libdevmapper and gettext.
Configure with `--prefix=/opt/xfsprogs-6.15 --disable-nls`; build `mkfs` and
`growfs`. The TCG build was resumed with `OPTIMIZER=-O0 DEBUG=-DNDEBUG` to reduce
compile time; no performance claims use these binaries.

The failing null_blk comparison used configfs with `size=1024`, `zone_size=64`,
`zoned=1`, `memory_backed=1`, `power=1`. The tested kernel names its device after
the configfs object (`/dev/taushora-check`), not `/dev/nullb0`. It reproduced the
same 1 MiB fsync stall under `timeout -k 2 20`. The stalled test guests are
disposable; their filesystem state is not a recovery fixture.

Remaining gates include request identity and kernel replay, physical drive
adapters and real HDD fault behavior, live member replacement administration,
broader pool filesystem/profile qualification, Btrfs single-volume online growth,
automatic cross-group balancing, faster scalable recovery, strict rebuild/maintenance/GC I/O and latency budgets,
broader protected-XFS workloads, enhanced-profile Btrfs, sustained/full-pool
performance, and hardware power-cut campaigns.

## Checkpointed block recovery

[RFC 0020](rfcs/0020-checkpointed-block-recovery.md) adds opt-in block format v3.
The [source snapshot](evidence/source-checkpointed-recovery.sha256) and
[build/scope record](evidence/checkpointed-recovery-build.txt) distinguish this
phase from the earlier live-control qualification. Long fault matrices and
initial filesystem results use the [pre-large-root snapshot](evidence/source-checkpointed-recovery-pre-large.sha256);
final-source checks separately cover the expanded native root limit and reserve.

| Scope | Result |
| --- | --- |
| Array fault/member-loss matrix | [PASS 233,724 assertions](evidence/checkpointed-recovery-array-faults.log), 68,490 scenarios |
| Pool fault/independent-group-loss matrix | [PASS 201,903 assertions](evidence/checkpointed-recovery-pool-faults.log), 33,380 scenarios |
| Final large-root integration | [Clang PASS 28](evidence/checkpointed-recovery-large-summary.log), [ASan/UBSan PASS 28](evidence/checkpointed-recovery-large-asan.log): 600-zone roots beyond the former 8 KiB native limit, maximum member losses and durable replacement intent; [focused compatibility regressions](evidence/checkpointed-recovery-large-native-regression.log) |
| Bounded suffix and malformed summaries | [PASS 94](evidence/checkpointed-recovery-boundaries.log), including 32-record read-only replay and maximum member loss |
| Interrupted formatting | [PASS 12,416](evidence/checkpointed-recovery-format-faults.log), 6,965 format/loss scenarios |
| Focused and legacy paged regressions | [Log](evidence/checkpointed-recovery-regression.log): clean restart/GC, sparse scale, replacement, concurrency, paged-index and paged-block fault matrices; exact individual counts in the build record |
| Separate-process file integration | [Array PASS](evidence/checkpointed-recovery-block-file.log), [pool PASS](evidence/checkpointed-recovery-pool-block-file.log), all three layouts with native checksums paged |
| GCC dynamic ASan/UBSan | **NOT PASSED**: allocator crash reproduced by a [standalone probe](evidence/checkpointed-recovery-gcc-asan-allocator-probe.cpp) without project code; [probe failure](evidence/checkpointed-recovery-gcc-asan-allocator-probe.log), [debugger trace](evidence/checkpointed-recovery-gcc-asan-gdb.log). The [same probe passes Clang](evidence/checkpointed-recovery-clang-allocator-probe.log) |
| GCC static ASan/UBSan | All eight pre-large-root cases passed 450,004 assertions. [Log](evidence/checkpointed-recovery-gcc-static.log) |
| Clang ASan/UBSan focused suite | [PASS](evidence/checkpointed-recovery-clang-asan-focused.log): boundaries, interrupted formatting, block/GC, scale, rebuild, concurrency and paged-index faults. [Full array PASS 233,724](evidence/checkpointed-recovery-clang-asan-array.log), [pool PASS 201,903](evidence/checkpointed-recovery-clang-asan-pool.log); leak detection disabled |
| Legacy physical block | [PASS 102,859](evidence/checkpointed-recovery-legacy-physical.log), including 36,630 overwrite/discard/GC fault-plus-loss scenarios |
| Debian GCC 14 | [PASS](evidence/checkpointed-recovery-debian-focused.log): boundaries, interrupted formatting, clean/GC, replacement and concurrency; CLI/ublk hashes recorded |
| Baseline ext4, mirror | [PASS](evidence/checkpointed-recovery-ext4-mirror.log), opt-in checkpointed format plus paged native checksums: random overwrite/fsync, trim, daemon-death recovery, fsck and physical GC |
| Baseline ordinary XFS, RAID6 pool | [PASS](evidence/checkpointed-recovery-pool-xfs-raid6.log): two-group translation, random overwrite/fsync, trim, daemon-death recovery, xfs_repair and cross-group GC |
| Final Debian build and core checks | [PASS](evidence/checkpointed-recovery-debian-final.log): large summaries, boundaries, block/GC, rebuild and native checksum geometry; final CLI/ublk hashes recorded |
| Final binary, baseline kernel incremental GC | [PASS](evidence/checkpointed-recovery-baseline-gc.log): all three layouts, native and paired pool exports, saturated GC, concurrent direct reads, flush, HDD-only restart oracle and strict scrub |
| Final binary, enhanced kernel incremental GC | [PASS](evidence/checkpointed-recovery-enhanced-gc.log): all three layouts, native and paired pool exports, saturated GC, concurrent disjoint direct reads, ordered flush, HDD-only restart oracle and strict scrub |
| Final binary, enhanced kernel cache faults | [PASS](evidence/checkpointed-recovery-enhanced-cache.log): all three layouts in native and paired pool mode, one-slot cache pressure, corruption/short-read fallback, absent-cache restart, SIGKILL, foreign-role refusal and HDD scrub |
| Final binary, enhanced paired pool | [PASS](evidence/checkpointed-recovery-enhanced-paired.log): all three layouts, frozen zoned source, translated metadata and unrelated-zone progress, ordered flush, migration resume, SIGKILL, independent degraded exports and pending-request shutdown |
| Final binary, baseline ext4 RAID5 | [PASS](evidence/checkpointed-recovery-ext4-raid5.log): checkpointed format, paged native checksums, random overwrite/fsync, trim, daemon-death recovery, fsck and physical GC. The filesystem fixture does not itself exceed an 8192-byte summary; that boundary is covered by the separate large-summary tests |

The new bound counts BlockVolume historical record reads: zero on clean open,
at most 32 after interrupted map publication. It does not bound native assembly,
index traversal, total I/O or latency. Full scrub remains separate.


## Larger replacement members

A native array now accepts a replacement with additional physical zones when
the sector size, per-zone geometry and open/active limits match. Its persistent
zone count continues to bound band addresses, growth, tail records and index
placement. A user must run a compatible reader once a larger member is enrolled.
[Source manifest](evidence/source-larger-replacement.sha256).

The baseline Debian 6.12.117 VM exercised two groups per layout with paired
zoned and translated ublk exports. Each group started with 12-zone members.
The test enrolled empty 16-zone candidates in one slot for mirror/RAID5 and two
slots for RAID6. It checked concurrent writes, persistent pause, SIGKILL,
reassembly, rebuild completion, scrub and independent maximum losses in both
groups (4, 9 and 36 combinations respectively).
The same binaries passed all three layouts on the enhanced Debian 7.3.4 VM.
[Baseline log](evidence/larger-replacement-baseline.log),
[enhanced log](evidence/larger-replacement-enhanced.log).

Separate-process checks start with 10-zone members and accept 14-zone candidates.
A 9-zone member and a larger candidate with a different zone length are rejected
before enrollment. The enhanced VM also retired every original member in turn,
reopened each roster, grew from eight to nine logical zones and refused the
tenth to preserve the original spare. Native and translated payloads matched
the oracle under every maximum member-loss combination in all three layouts.
[All-slot test](evidence/larger-replacement-all-slots.log),
[baseline file test](evidence/larger-replacement-file.log).

The paired tests use CLI SHA256
`571b715c419f1eb28f742d4843e50398ee508bbe01fc07d896746356d0e2ae57` and
ublk SHA256 `c374ed7c9d736f95b988e6a5b33eb759fc15032b22f6cfe35f00905cb50351f6`.
The Debian build replaces the native array object in the RFC 0022 static library
and relinks both executables. These experiments used disposable regular-file
members under QEMU.

## Planned live pool member replacement

[RFC 0021](rfcs/0021-live-pool-member-replacement.md) describes healthy-member
enrollment and deferred foreground mutations during metadata/map reconstruction.
The [source manifest](evidence/source-live-replacement.sha256) identifies this
phase separately from the frozen RFC 0020 binaries. The [initial block-only
harness snapshot](evidence/source-live-replacement-block.sha256) has identical
production code; the later script adds an optional paired-export mode. No new
format is introduced.

| Scope | Measured result |
| --- | --- |
| Combined core suite, final overlap gate | [PASS 5,818](evidence/live-replacement-all-core.log): four cases, including enrollment faults and durable-step restarts; the concurrency case requires a foreground commit during the enrolled rebuild. [ASan/UBSan overlap PASS 85](evidence/live-replacement-overlap-asan.log) |
| Sequential and concurrent core behavior | [Clang PASS 1,477](evidence/live-replacement-clang.log), [Clang ASan/UBSan PASS 1,477](evidence/live-replacement-clang-asan.log): all three layouts, both target-group positions, pause/resume, finite foreground mutation, GC/read/write concurrency, migration exclusion and maximum target-group loss |
| Restart after every durable rebuild step | [PASS 1,404 assertions / 324 scenarios](evidence/live-replacement-restarts.log), [ASan/UBSan PASS](evidence/live-replacement-restarts-asan.log): HDD-only reassembly, protected index preparation, continued rebuild and new durable writes |
| Enrollment persistence faults | [PASS 2,939 assertions / 210 scenarios](evidence/live-replacement-enrollment-faults.log), [ASan/UBSan PASS](evidence/live-replacement-enrollment-faults-asan.log): crashes before/after, torn writes, dropped writes and I/O errors at every enrollment persistence event; recovery retains prior acknowledged data |
| Control and existing translated concurrency regression | [PASS 40 + 14](evidence/live-replacement-control-regression.log); socket tests require host AF_UNIX access outside the restricted sandbox |
| CI partition | [PASS](evidence/live-replacement-shards.log): 83 registered cases assigned exactly once to eight shards; this checks partitioning, not a remote CI run |
| ThreadSanitizer, deterministic overlap | [PASS 85](evidence/live-replacement-tsan.log): foreground commit during active enrollment/rebuild, concurrent GC and reads, all three layouts and both target groups; Clang 18 instrumented binary, baseline VM, per-process ASLR disabled, no suppressions |
| Debian frontend build | [PASS](evidence/live-replacement-debian-build.log), CLI/ublk SHA256 recorded; later test-only additions are compiled separately |
| Debian GCC 14, final core suite | [PASS 5,818](evidence/live-replacement-debian-core.log): all four new cases including the deterministic-overlap gate |
| Active conventional pool export, both kernels | [Baseline PASS](evidence/live-replacement-baseline-block.log), [enhanced PASS](evidence/live-replacement-enhanced-block.log): mirror/RAID5/RAID6, both group positions, persistent pause across SIGKILL/reassembly, concurrent writes/flush/reads and 4/9/36 independent maximum-loss combinations; identical Debian CLI/ublk binaries |
| Enhanced paired zoned/block export | [PASS](evidence/live-replacement-enhanced-paired.log): all layouts and both groups, native and translated writes submitted during enrollment, durable pause/reassembly, foreground rebuild traffic, scrub and 4/9/36 independent maximum-loss combinations for both volume types |
| Baseline paired zoned/block export | [PASS](evidence/live-replacement-baseline-paired.log): the same all-layout/both-group enrollment-traffic, paused restart and independent maximum-loss suite on the baseline kernel |

Sanitizer results above disable leak detection and use no race suppressions.
Healthy planned replacement is distinct from repairing an already failed live
session. Continuous hotspot writes can repeatedly invalidate native verification;
these results do not establish starvation-free completion or strict latency bounds.

## RFC 0023 acceptance, 2026-12-12

The guest was Debian 13.8 under QEMU with TCG (the host user had no KVM access), 8 vCPUs and
8 GiB, booted into the generic 6.12.121 (baseline) and 7.3.4 Backports (enhanced) kernels.
The CLI, the lab and the adapter test were built on the host from c3c375f with io_uring enabled,
plus the two harness fixes below, and copied into the guest. Zoned XFS used xfsprogs 6.15.0
built from the kernel.org tarball; fsx and fsstress came from xfstests-dev 7164121.
[Environment, flags and binary hashes](evidence/s1-acceptance-environment.txt).

Two harness defects were fixed before these runs:

- Since the clang-tidy cleanup (4cbe80d) replaced `std::endl`, the lab wrote its `ready; pid=`
  line without flushing. Every harness that redirects the daemon's output to a file and waits for
  that line timed out. The lab now unit-buffers stdout.
- `linux-zoned.py` gave each array and pool member one 8 MiB conventional zone. The native
  journal needs at least 4 MiB, 1 MiB-aligned, after the checksum arena, and that does not fit
  for RAID5 or RAID6. Those members now get two. Its pool loop also rebound `args`, so the
  4096-byte adapter run failed before it could pass `--require-uring`.

TCG is slow and has no real device timing: these runs test ordering, error paths and recovery,
not throughput. They do not cover physical disks or power loss.

### io_uring queue backend on null_blk (S1-10)

| Run | Result |
|---|---|
| `linux-zoned.py --require-uring`, baseline kernel | PASS, 14 cases: the adapter test (99 assertions each, io_uring queue) at 512- and 4096-byte sectors, then mirror, RAID5 and RAID6 arrays (reopen, every tolerated loss combination, replacement with pause and resume, reset and reuse) and two-group pools at both sector sizes. [Log](evidence/s1-10-null-blk.log) |
| The same with `--ublk`, through the lab | PASS, 15 cases, adding the four-member RAID5 `--pool-block` export with `max_open=128`. Same log |

### Asynchronous ublk export (S1-16)

The native export now serves each ublk tag as one asynchronous `volume_request`, so a
queue keeps many tags in flight. The request's `done` callback only records the
completion; the queue thread commits the tag to Linux later. The export advertises
`UBLK_ATTR_VOLATILE_CACHE | UBLK_ATTR_FUA`, except in a D8 (`per_request_durability`)
build, which advertises neither. It never sets `UBLK_F_USER_RECOVERY`. A poisoned
array, or for a pool export a poisoned group, fails every request with EIO and makes
the daemon stop the device. A killed daemon leaves Linux to fail I/O and remove the
disk. Known deviation: a FLUSH, or the commit of a FUA write, stalls the whole queue
while it runs; no tag starts or is committed meanwhile (RFC 0023 7.5). Without a kernel,
the `native ublk tags` core case covers out-of-order, duplicate and stale completions,
invalid requests, a short payload, and faults (an I/O error and a power cut) while FUA
writes are in flight.

| Run | Result |
|---|---|
| `ublk-async.sh` zoned Btrfs, baseline kernel | PASS on mirror, RAID5 and RAID6: `write back` and FUA in sysfs, QD16 verified zoned fio, fsx (buffered and O_DIRECT), fsstress, SIGKILL under fsync load (the writer stopped on EIO, the disk was removed, EIO in the mount), and every fsynced file intact after reassembly. [Log](evidence/s1-16-baseline.log) |
| `ublk-async.sh` zoned Btrfs, D8 build, baseline kernel | PASS on RAID5 with `EXPECT_D8=1`: `write through`, FUA 0, and the same checks. Same log |
| `ublk-async.sh` zoned XFS, enhanced kernel | PASS on mirror, RAID5 and RAID6, with the same checks. [Log](evidence/s1-16-enhanced.log) |
| `native-stripe-ublk.sh`, baseline kernel | PASS: 11 MiB of direct 1 MiB writes, flush, dsync, abrupt daemon exit, durable fresh assembly, QD16 direct reads. [Log](evidence/s1-16-baseline.log) |
| `native-filesystem.sh` | PASS for Btrfs on mirror, RAID5 and RAID6 (baseline) and for XFS on mirror and RAID5 (enhanced): killed-daemon reopen, remount, concurrent fsync and 1-to-2 GiB dm-linear growth. Both logs |
| `protected-xfs.sh`, enhanced kernel | PASS on mirror, RAID5 and RAID6: both XFS devices on one array, killed-daemon recovery, rebuild under fsync, 1-to-2 GiB realtime growth and a maximum-loss read-only mount. [Log](evidence/s1-16-enhanced.log) |

To repeat these runs (tool installation is in [the VM guide](../scripts/vm/README.md)):

```sh
# Baseline 6.12 kernel: zoned Btrfs
sudo FSTESTS=$PWD/xfstests-dev bash tests/integration/ublk-async.sh ./shora ./ublk-lab btrfs raid5
# Enhanced kernel and xfsprogs 6.15: zoned XFS
sudo FSTESTS=$PWD/xfstests-dev MKFS_XFS=/path/to/mkfs.xfs \
  bash tests/integration/ublk-async.sh ./shora ./ublk-lab xfs raid5
# Regressions over the same binary
sudo bash tests/integration/native-stripe-ublk.sh ./shora ./ublk-lab
sudo bash tests/integration/native-filesystem.sh ./shora ./ublk-lab btrfs raid5
sudo bash tests/integration/protected-xfs.sh ./shora ./ublk-lab raid5 /path/to/mkfs.xfs /path/to/xfs_growfs
```

Each `ublk-async.sh` run must end with its final `PASS:` line, and must print the
`PASS fsx smoke`, `PASS fsstress smoke` and `PASS a killed daemon fails the device`
lines. A `SKIP` for fsx or fsstress means xfstests was not built, and the run does
not count toward acceptance. The kill line names the device outcome it saw: `EIO from
the device`, or `disk already removed (ENOENT/ENXIO)`, which counts only when the disk
was gone after the read. The writer must stop on EIO, and an O_DIRECT read in the
mount must fail with EIO. Every wait and tool run in the script has a time limit.

## S1.5 zone limits and recovery

On 2026-12-16 a disposable x86-64 QEMU 8.2.2 TCG guest ran Linux 7.0.0-44-generic
with 4 vCPUs and 3,584 MiB RAM. The guest used an initramfs, memory-backed
null_blk and disposable file members. The Clang 18 Release build enabled
`--uring=y --ublk_lab=y`. Both scripts returned success.
[Guest output and hashes](evidence/s15-ublk-zone-limits.log) ·
[Build and run instructions](../scripts/vm/README.md#linux-host-managed-adapter-acceptance).

| Test | Observed result |
|---|---|
| [Linux adapter and array](../tests/integration/linux-zoned.py) with `--ublk` and `--require-uring` | 17 PASS lines. Both 512-byte and 4Kn adapters exercised io_uring. Array and pool tests included replacement, reopen and loss combinations. The four-member RAID5 pool block case used 128 physical open slots and no active limit. |
| Native mirror on null_blk | With member limits of 8/8, sysfs reported 6/6. A closed partial zone on a sibling volume reduced both to 5. The last open succeeded, an extra open failed, and reset and reuse preserved the sibling's bytes. |
| [Four-member native and paired devices](../tests/integration/native-zone-limits.py) | Four PASS lines. With unlimited file members, RAID0, RAID10, RAID5 and RAID6 exposed 128/128 standalone and 123/123 paired. With all 123 data slots open the metadata device still accepted a direct write and fsync. Data and metadata matched after reopening. |
| RAID5 with three data shards | A 1 MiB physical zone yielded 4 MiB logical length and 3 MiB capacity. The kernel reported both correctly. Three 1 MiB writes succeeded and a write into the padding failed. |

In an earlier run Linux rejected `SET_PARAMS` when the limit exceeded the exported
volume's zone count. Both reported limits are now capped by that count. The Linux
regressions above passed with the cap in place.

The paired device test above does not mount a filesystem. The next experiment
uses the paired devices as an XFS filesystem.

## S1.5 four-drive matrix

On 2026-12-18 the [guest test](../tests/integration/native-four-drive.py)
passed all twelve cases in one boot. Each case used four fresh sparse tmpfs
file members in an isolated QEMU 8.2.2 TCG guest, 4 vCPUs and 6 GiB RAM.
Linux 7.0.0-44-generic ran fio 3.36, xfsprogs 7.2.0 and btrfs-progs 6.6.3.
[JSONL measurements and hashes](../benchmarks/results/s15-four-drive.jsonl) ·
[Reproduction](../scripts/vm/README.md#s15-four-drive-matrix) ·
[Counter definitions](../benchmarks/README.md#s15-b-publication-and-durability-accounting).

The 32 MiB physical zones yielded 128/128 MiB length/capacity on RAID0,
64/64 on RAID10 and RAID6, and 128/96 on RAID5. Each data volume had 130
zones. The kernel advertised 128 open and active zones for raw and Btrfs.
For XFS, the same array supplied the zoned realtime device and a translated
512 MiB metadata device. Reserving 22 zones for metadata left 106 slots.
RAID0 provides no redundancy for either device. The separate zone-boundary
test above checks that writes into the RAID5 padding fail.

Each row is a single guest run under shared host load. Do not rank layouts
or extrapolate HC620 throughput from these times. fio requested direct
libaio I/O at QD16, 64 sequential 1 MiB writes with end_fsync, then 64
sequential 1 MiB reads. It requested zbd mode on raw exports. The table
shows fio bandwidth and completion latency p99. With 64 operations this
percentile represents the slowest bucket. The JSON includes observed depth
and IOPS. The native counters cover the first export from assembly through
clean shutdown, including mkfs, mount and unmount for filesystems and an
extra 4 KiB O_DSYNC write on the second zone for raw. All file members
used inline queues. The ublk transport itself uses io_uring.

| Layout | Target | Write MiB/s | Read MiB/s | Write / read p99 ms | Reopen s | Rebuild s | 4 KiB reads | Rebuild read p99 ms |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| RAID0 | Raw | 17.81 | 16.82 | 1351 / 1602 | 1.50 | — | — | — |
| RAID0 | XFS | 18.53 | 16.28 | 935 / 1451 | 4.57 | — | — | — |
| RAID0 | Btrfs | 6.98 | 7.57 | 2164 / 3506 | 1.61 | — | — | — |
| RAID10 | Raw | 8.33 | 9.44 | 3876 / 2802 | 1.12 | — | — | — |
| RAID10 | XFS | 7.25 | 6.84 | 2433 / 4245 | 2.14 | 39.26 | 742 | 367.8 |
| RAID10 | Btrfs | 7.38 | 15.99 | 2399 / 1267 | 0.83 | 31.11 | 878 | 134.8 |
| RAID5 | Raw | 14.11 | 16.86 | 1938 / 1070 | 0.97 | — | — | — |
| RAID5 | XFS | 9.48 | 13.64 | 1971 / 1736 | 3.03 | 32.42 | 651 | 285.6 |
| RAID5 | Btrfs | 7.29 | 12.43 | 2533 / 1804 | 1.77 | 32.09 | 618 | 252.6 |
| RAID6 | Raw | 18.37 | 39.58 | 1502 / 667 | 0.26 | — | — | — |
| RAID6 | XFS | 20.04 | 36.85 | 935 / 591 | 0.85 | 28.93 | 961 | 101.4 |
| RAID6 | Btrfs | 19.10 | 32.42 | 784 / 684 | 0.44 | 27.58 | 1015 | 60.4 |

Reopen time starts just before starting a fresh daemon and ends at device
readiness for raw or completion of the filesystem mount. It includes
readiness polling and excludes data verification. Raw used a clean restart.
For each filesystem, after a clean fio session the test remounted, wrote
and overwrote a file, fsynced it, renamed it, fsynced the directory and
killed the daemon with SIGKILL while mounted. All eight remounts preserved
the expected filename, both 4 KiB halves and the entire fio payload.
This exercises process loss with the guest still running.

For each redundant filesystem, the test replaced member zero, paused
the job, started the export and resumed the job with SIGUSR2. Rebuild time
covers resume through the observed completion message. A foreground
reader issued one verified 4 KiB direct read at a time with a 251-block
stride, sleeping 20 ms between reads. The nearest-rank p99 excludes sleeps
and byte comparisons. All six cases reported restored redundancy and
matched the files again on a fresh mount with the replacement.

### Btrfs small-volume retest

The [original 32-zone stall](evidence/s15-btrfs-small.log) reproduced on
Debian Backports with the same four-drive RAID5 geometry, 128 MiB length
and 96 MiB writable capacity per zone. On 2026-12-18 we ran the
[small-volume cases](../scripts/vm/README.md#small-zoned-btrfs-volumes)
in disposable QEMU guests with a shared Debian 13.8 userspace, btrfs-progs
6.14 and fio 3.39. All used the default DUP metadata and system profiles.
[Versions, hashes, results and blocked stacks](evidence/s15-btrfs-retest.log).

| Kernel | Default open/active 0/0 | With `--finite-zone-limits` |
|---|---|---|
| Debian 6.12.121+deb13-amd64 | 8 passed | 8 passed |
| Backports 7.3.4+deb13-amd64 | RAID5 stalled at 16 and 32 zones | 8 passed |
| Ubuntu 7.0.0-44-generic | RAID5 stalled at 16 and 32 zones | 8 passed |

Each group of eight covers 16 and 32 zones on RAID0, RAID10, RAID5 and
RAID6. Each pass includes a 16 MiB buffered write with final fsync, a
separate 16 MiB direct write with final fsync and direct read, a synced
rename, and full byte checks after daemon SIGKILL and reassembly. A
130-zone RAID0 control passed on Backports with the default 128/128 limits.

With zero limits (unlimited), the four stalled guests still showed fio in
`cow_file_range` under `btrfs_sync_file` when a 100-second guest watchdog
fired. Independent memory-backed null_blk devices reproduced the wait
with 128/96 and 64/64 MiB geometry on both 7.x kernels. Limiting open
zones alone also completed the null_blk 1 MiB fsync probe at 128/96 MiB.

For standalone `--native` lab exports, specify `--finite-zone-limits` on
every start to advertise at most 15/15 or 31/31 on these volumes. This
preserves all addressable zones and the existing metadata profile. The
underlying kernel cause remains open. These results cover fresh standalone
volumes. Pool exports, dm-linear growth, HC620 performance and physical
power loss require separate validation.

## S1.5 pool and block recovery

On 2026-12-18, the write-back build at `e9d1204` passed these tests with the
updated harnesses. [Run log, toolchain and hashes](evidence/s15-pool-writeback.log)
· [Reproduction](../scripts/vm/README.md#s15-pool-and-block-regression).
The CLI ran separate processes on fresh sparse files. Three isolated QEMU
8.2.2 TCG guests ran the ublk tests on Linux 7.0.0-44-generic with 4 vCPUs
and 6 GiB RAM each. Each tested queue advertised write back and FUA.
The paired tests drove the zoned and translated devices directly.

| Coverage | Four members per group | Original profiles |
|---|---:|---:|
| Three-group growth, pause, cancellation, migration, unordered discovery and missing-group isolation | 4 | 3 |
| Capacity-weighted balance, pause, cancellation and restart from the catalog | 4 | 3 |
| Translated overwrite, discard, GC, migration of all five backing zones and scrub | 4 | 3 |
| Live native and paired migration under ublk | 8 | 6 |
| Live automatic balance under paired ublk | 4 | 3 |
| Incremental GC under ublk, single array and paired pool | 8 | 6 |
| External record-cache loss under ublk, single array and paired pool | 8 | 6 |
| Total | 40 | 30 |

Four-member groups used RAID0, RAID10, RAID5 and RAID6. A pool with two
such groups has eight member files. The original profiles use mirror ×2,
RAID5 ×3 and RAID6 ×4. Another 21 focused core tests covered commit ordering,
faults and recovery, including failure of a pool FLUSH.

**Migration and balance.** A paused source write stayed queued while other
zones and the paired block device progressed. A later FLUSH on the zoned
device waited for the source write. After resume, SIGKILL and reassembly,
the destination mapping and acknowledged bytes matched. Cancellation after
shutdown left no pending write visible. In the balance test, one SIGKILL
preserved a paused move. A second, after completion and fsync on both
devices, preserved the new data placement, pinned block extents, volume
UUIDs and contents.

The file tests and live balance enumerated independent loss sets per group.
RAID0 used intact members only. RAID10 omitted one member from each pair
(0/2 and 1/3), RAID5 omitted one and RAID6 omitted two. This yields 1, 16,
16 and 36 two-group combinations respectively, including the intact RAID0
control. The three-group file test checked 1, 64, 64 and 216. Two losses
on different RAID10 pairs are a read-recovery check. The replacement budget
remains one member per campaign.

**GC.** The pressure phase required nonzero copies, reclaimed zones,
deferred requests and concurrent reads outside the overwrite range. The
test collected the counters at clean shutdown, checked every block on
reopen, overwrote the entire volume again, issued fsync and killed the
daemon. A fresh export matched every 4 KiB block. Shutdown with an active
writer and a final strict scrub also passed.

For each four-member layout the single-array and paired-pool runs recorded
the same step, copy and reclaim counts. Each step followed one deferral.
The read columns count completed 4 KiB requests concurrent with pressure.
These are coverage counters. Scheduling and host load affect read counts.

| Layout | Blocks checked per restart | GC steps | Records copied | Zones reclaimed | Single-array reads | Paired-pool reads |
|---|---:|---:|---:|---:|---:|---:|
| RAID0 | 1,280 | 540 | 533 | 3 | 528 | 457 |
| RAID10 | 640 | 335 | 331 | 3 | 258 | 265 |
| RAID5 | 960 | 419 | 413 | 3 | 342 | 351 |
| RAID6 | 640 | 335 | 331 | 3 | 325 | 274 |

**External-cache loss.** Each test exercised one-slot hits, corruption
fallback and cache disablement on truncation. In each four-member case
the first cache session recorded five hits, four misses, six writes, one
corruption and one I/O error, and ended with the cache disabled. The test
verified the overwrite and discard after restarting without the cache. It
then attached a new cache, completed an fsync and an O_DSYNC write, killed
the daemon and deleted the cache before reassembly. Only member files supplied the recovered data. Attempting to
use a member as cache disabled caching. The paired variants also checked
read-only recovery. This concerns the disposable translated record cache.
The optional RAM file cache is independent.

These runs cover process crashes, omitted members and disposable cache files.
Physical media failure, SSD power loss and HC620 performance require separate
hardware evidence.
