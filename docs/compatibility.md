# Platform compatibility and feasibility

Status: proposed engineering baseline. Source review date: 2026-11-20.
Upstream support is evidence for feasibility, not a tauSHORA qualification result.

## Deployment profiles

Debian 13 ships a Linux 6.12 series kernel and GCC 14.2 as its default compiler.
Use Debian 13 userspace in both profiles below.
[Debian release notes](https://www.debian.org/releases/trixie/release-notes/whats-new.en.html)

The user accepts upgrading the kernel for native XFS. Keep the baseline profile
for compatibility and begin Btrfs qualification immediately; Btrfs is no longer
a deferred integration target. Both filesystems are initial native RAID gates.

| Profile | Intended use | Qualification boundary |
| --- | --- | --- |
| Baseline | Development, native zoned RAID experiments, Btrfs integration, and later translated block volumes | Stock Debian 13 kernel and configuration; no native zoned XFS promise |
| Enhanced | Primary native XFS deployment and growth experiments | A maintained newer kernel and matching filesystem tools, pinned after M0 tests; evaluate supported Debian backports first |

Do not equate a minimum feature version with a recommended production kernel.
Record exact package versions, kernel configuration, device firmware, and test
results for every supported release. Never silently upgrade the host kernel.

## Native XFS and Btrfs

XFS native zoned support starts with Linux 6.15 and xfsprogs 6.15; it requires
`CONFIG_XFS_FS` and `CONFIG_XFS_RT`. Its zoned realtime data area needs randomly
writable metadata storage, either suitable leading conventional zones or a
separate device. The upstream guide labels the feature experimental and lists
limitations including reflink, quotas, and persistent preallocation. Validate
the exact chosen versions instead of promising full conventional-XFS behavior.
[XFS zoned guide](https://zonedstorage.io/docs/filesystems/xfs)

Consequently, use a protected **HDD-backed** conventional metadata volume plus
a zoned data volume for the first tauSHORA XFS integration. Qualify the internal
conventional-prefix variant separately. An external SSD/Optane-only metadata
device is excluded by project policy. Without sufficient HDD conventional space,
that XFS configuration needs a qualified HDD-backed random-write adapter; external
caches cannot substitute for it. Conventional XFS on the later translation layer
is a different configuration and does not require native zoned support.

Btrfs has zoned mode since Linux 5.12. Its allocation constraints and feature
matrix differ from conventional Btrfs; qualification will use a single exported
tauSHORA volume with redundancy below the filesystem. Do not stack Btrfs RAID
profiles over tauSHORA as the default design.
[Btrfs zoned documentation](https://btrfs.readthedocs.io/en/latest/Zoned-mode.html)

| Filesystem | Native zoned volume | Conventional translated volume |
| --- | --- | --- |
| XFS | Primary target, enhanced profile, explicit metadata layout | Primary conventional filesystem test |
| Btrfs | Early required target on baseline and enhanced profiles | Additional integration test |
| ext4 | Not a native zoned target | Required target after the translation milestone |

On Debian 13 Backports `7.3.4+deb13-amd64`, mirror and RAID5 both passed a
1 MiB fsync, remount and digest check on a 4 GiB Btrfs export with 64 zones of
64 MiB. Both layouts waited in `cow_file_range` on a 16-zone export of 1 GiB.
A 4 GiB mirror with just 16 larger zones also timed out. With the explicit
Btrfs metadata profile `mkfs.btrfs -m single`, the 1 GiB, 16-zone mirror and
RAID5 exports both passed the same fsync, remount and digest checks. The
underlying native layouts supplied the redundancy in those runs. [Backports geometry results](evidence/btrfs-backports-geometry.log).

For small standalone native Btrfs exports on Backports, use
`--finite-zone-limits --native VOLUME FILE...` on every lab start. The
[four-drive retest](vm-validation.md#btrfs-small-volume-retest) kept the
default DUP metadata and system profiles on both 16 and 32 zones. This
option changes the limits reported at registration and requires no reformat.
It does not change dm-linear, pool or paired XFS exports.

On the Backports 1 GiB single-metadata fixture, a dm-linear reload using
ordinary suspend triggered a Btrfs unfreeze error and a read-only mount.
With `dmsetup suspend --nolockfs`, target I/O still suspended for reload;
invalid reload and premature filesystem growth were rejected, and the valid
2 GiB expansion, concurrent fsync and remount passed. Stable passed the
same growth checks with ordinary suspend and default metadata.
[VM acceptance results](evidence/m0-m5-vm-acceptance.log).

Mount, recovery, repair tooling, discard/reset behavior, and online growth must
be tested independently. A successful format and mount is insufficient.

## Local block frontend

Use Linux ublk as the first userspace block frontend. Linux v6.12 already defines
`UBLK_F_ZONED`, zone operations, and zoned parameters. Its driver requires the
user-copy mode for zoned devices and does not enable zero-copy support. Probe
negotiated features and the actual Debian kernel configuration at runtime.
[v6.12 UAPI](https://github.com/torvalds/linux/blob/v6.12/include/uapi/linux/ublk_cmd.h),
[v6.12 driver](https://github.com/torvalds/linux/blob/v6.12/drivers/block/ublk_drv.c)

The v6.12 interface does not provide live capacity update; v6.16 defines
`UBLK_U_CMD_UPDATE_SIZE`. This alone does not establish safe live growth of a
zoned device: zone count, report ranges, block-layer zone resources, and the
filesystem must all update correctly.
[v6.16 UAPI](https://github.com/torvalds/linux/blob/v6.16/include/uapi/linux/ublk_cmd.h)

M0 must compare two growth paths:

1. Fixed-size hidden zoned ublk devices, assembled into a public dm-linear
   volume. Add an extent and reload the mapping with a bounded I/O suspension.
   Verify preservation of existing zone state and successful upper-layer growth.
2. Direct ublk volume capacity updates on an enhanced kernel. Verify zoned
   revalidation rather than inferring it from the ordinary-block resize command.

Prefer the first path if it passes, because it separates physical pool expansion
from frontend capacity mutation. Public device identity must remain stable. If
neither path passes, existing-volume online growth is blocked; adding a new
volume is only a limited alternative, not completion of that requirement.
A kernel change would require a separate design decision and maintenance budget.

The stronger live-control experiment now finds a baseline Btrfs gap: dm reports
the expanded capacity and zone count, and filesystem resize succeeds, but a
payload exceeding the old capacity fails ENOSPC. The matching Debian 6.12.117
source updates capacity without refreshing Btrfs's cached zone count; allocation
is bounded by that cache. See the [measured failure and source audit](vm-validation.md#live-pool-administration).
The earlier small-payload resize smoke tests did not establish usable appended
capacity. Offline re-export/mount/resize evidence remains separate. A Btrfs
device-add experiment with another protected pool volume is a limited alternative
and does not close the single-volume online-growth requirement.

Daemon restart recovery also needs a semantic test. Blindly reissuing a zone
append can allocate a second location. Begin with conservative failure of
uncertain in-flight requests; add replay only when durable transaction identity
and the frontend's request identity establish safe reconciliation.

Since RFC 0023 the ublk lab takes the conservative path. Writes complete before
they are durable, so a daemon's death loses completed but unflushed data, as
power loss would. The lab therefore never sets `UBLK_F_USER_RECOVERY`: when the
daemon exits, or the array is poisoned, the device fails with I/O errors and is
removed, and no new daemon is attached under a live mount (RFC 0023 section 2.7).
Exports advertise a volatile write cache and FUA, except in the D8 build. The VM
acceptance runs of this behaviour (S1-16) passed; see
[VM validation](vm-validation.md#rfc-0023-acceptance-2026-12-12).

## Partitioning and logical volumes

Linux removed partition-table support for host-managed zoned devices in 5.5.
Writing a GPT is not a supported way to partition the native RAID export.
Use whole-zone logical volumes with relative LBAs and translated zone reports.
[Linux zoned partition support](https://zonedstorage.io/docs/linux/part)

dm-linear preserves zoned properties when the mapped devices have compatible
zone models and sizes and every extent is zone aligned. It is a candidate
implementation for exported slices and growth, subject to the tests above.
[Zoned dm-linear constraints](https://zonedstorage.io/docs/device-mapper/dm-linear)

Ordinary GPT partitions belong on **conventional translated volumes**. Within
the native pool, allocate disjoint volumes instead: some for XFS, some for Btrfs,
some for raw zoned applications, and some for the native object engine. Pool
metadata owns that allocation; a filesystem does not own the entire pool.

## Existing components and alternatives

| Component | Planned role | Boundary |
| --- | --- | --- |
| ublk / libublksrv | Userspace block export | Pin a tested userspace revision; probe kernel capabilities |
| Linux zoned block UAPI / libzbd | Device discovery and zone management | Abstract the adapter; do not invent ATA/SCSI passthrough as the normal I/O path |
| liburing | Storage completion I/O | Separate from PACE socket readiness |
| dm-linear | Candidate logical volume assembly | Not RAID, not random-write translation |
| dm-zoned | Conventional translation reference and performance baseline | Does not implement the proposed native RAID layer |
| In-memory fault simulator, persistent adapter, and null_blk | Recovery model, reproducible restart tests, and kernel zone conformance | RAM media images model durability; hardware power-cut tests remain necessary |

dm-zoned already demonstrates translation using conventional zones or a regular
device for buffering and metadata. Benchmark it before committing to a custom
translation format; custom work is justified by shared redundancy, failure
recovery, allocation, and native-object integration requirements.
[Kernel dm-zoned documentation](https://docs.kernel.org/admin-guide/device-mapper/dm-zoned.html)

Do not assume existing md RAID or arbitrary device-mapper targets preserve zone
semantics. The upstream device-mapper support list is restricted; tauSHORA must
implement and test its own redundant virtual-zone contract.
[Zoned device-mapper support](https://zonedstorage.io/docs/device-mapper)

## Native zone limits (format v8)

Native format v8 arrays enforce logical open and active zone caps when a request is admitted (RFC 0023
section 3.3). Creation records them, and `shora native-inspect` reports them as `logical_max_open`,
`logical_max_active` and `reserved_spares`. With `h(x) = min(3, x / 4)`, a finite limit `x` gives
`x - h(x)` open or `x - max(1, h(x))` active zones. A zero limit means the member imposes no cap
on that resource and gives a default logical cap of 128. That includes file-backed members, so arrays on
file members now refuse a 129th open or active zone with a resource error where earlier formats had no
limit. Implicitly and explicitly open zones count as open. Every zone that is neither empty nor full
counts as active, closed partial zones included, so finish or reset zones that no longer take writes.
`reserved_spares` is `min(2, physical zones - logical zones)` spare bands that a zone's first band
never takes, so a remap always finds one.

### What the ublk lab exports

At registration, the native backend starts with the **stored** caps. A finite physical active
limit must still leave one slot for remapping, or two during rebuild. Use the smaller of that
physical remainder and the stored active cap. A paired XFS export reserves every non-data zone
against both caps. A standalone export accounts for open and active zones outside its volume,
including closed partial zones. A depleted budget fails registration because zero would
advertise an unlimited resource. Both fields fit the volume's zone count and open ≤ active.
The initial conservative budget lasts until re-export.

On the tested kernels, Linux reports a limit equal to the volume's zone
count as zero (unlimited). The optional `--finite-zone-limits` flag for
`--native` caps each advertised limit at the zone count minus one. Tighter
budgets still apply. A one-zone volume or a volume with every zone active
cannot meet this constraint and registration fails. The flag changes
neither the addressable zones nor the persisted array caps.

| Physical open / active | v8 default | Native export with room for the full limit |
|---|---|---|
| 8 / 8 | 6 / 6 | 6 / 6, or 4 / 4 with two zones reserved for paired metadata |
| 128 / 128 | 125 / 125 | 125 / 125 |
| 128 / 0 | 125 / 128 | 125 / 128 |
| 0 / 0 | 128 / 128 | 128 / 128 |
| 4 / 4 | 3 / 3 | 2 / 2 while rebuilding |

Pool exports have no per-group limit in the Linux request interface. For a writable export,
each group's configured logical zone count, including catalog and migration space, must fit
its own v8 open and active caps with two physical active slots available for replacement.
Zoned and paired pool exports also require physically unlimited members. Conventional
read-only exports consume no additional slots. The same checks apply to live group additions.

## Required M0 evidence

- Kernel configuration and ublk feature negotiation on both profiles.
- Zone reports, sequential writes, reset/open/close/finish, append completion
  addresses, flush/FUA, and out-of-range rejection through each proposed layer.
- Early Btrfs format, mount, workload and remount; HDD-backed XFS metadata/data
  pairing on the enhanced profile, followed by both layouts at M2.
- Existing-volume expansion under concurrent I/O, including failure during
  mapping reload and filesystem growth; no claim based solely on pool size.
- Device disappearance and daemon death without duplicate append or exposure of
  uncommitted data; document whether a remount is needed for initial recovery.
- Real SATA/SAS HM-SMR capabilities, including conventional zones, geometry,
  open-zone limits, and write-pointer behavior after reset or power loss.

These are release gates, not tests already performed in this planning change.
