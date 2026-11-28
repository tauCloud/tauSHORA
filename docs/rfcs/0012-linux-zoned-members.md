# RFC 0012: Linux host-managed member adapter

Status: experimental Linux block-device path. VM null_blk validation is separate
from physical HM-SMR drive, controller and power-cut qualification.

`LinuxZonedDevice` implements the same data/metadata split as the file emulator.
`open_zoned_members` dispatches regular files to `FileZonedDevice` and block
nodes to this adapter. Native, translated block and pool CLI operations use this
factory, including replacement enrollment. The VM-only ublk frontend uses it
as well; this does not remove that frontend's disposable-VM guard.

## Admission and layout

The adapter obtains a kernel-exclusive, direct-I/O descriptor and an advisory
lock, checks the opened descriptor's type, and admits only a whole host-managed
disk. Partitions, host-aware/conventional disks, missing resource limits,
unsupported zone types and irregular usable sequential geometry are rejected.
Sector sizes are 512 or 4096 bytes; physical sectors must be a power of two no
larger than 4096. A scan is limited to 65536 total zones. Sequential zones have
uniform length and capacity; one shortened final fragment can be excluded.
The conventional zones must form a prefix large enough for two 4096-byte labels
and `Store::media_size`. Native tails impose additional capacity requirements
when an array is created. This is intentionally a restricted device profile.

Only `linux-member-create --confirm-empty PATH` initializes a member. It checks
that the entire conventional prefix is zero and every sequential zone, including
an ignored final fragment, is empty. It refuses existing data and does not reset
zones on the user's behalf. A full conventional-prefix scan may take time.
The resulting disk is an experimental member, not an automatically importable
filesystem. Native array creation is a separate operation.

Two independently framed, checksummed bootstrap copies store format version,
member UUID, optional sysfs WWID and device geometry. Each is written, flushed
and read back. One valid copy permits assembly; conflicting valid copies reject
assembly. Geometry and any available WWID must match discovery. Resource limits
come from the current kernel rather than the bootstrap; the native array still
checks its own persisted geometry. No WWID means the UUID is the identity; this
cannot detect an offline bit-for-bit clone by hardware identity alone.

The metadata view starts after both labels and ends at the conventional-prefix
boundary. The data view starts at the first sequential zone and presents only
full usable zones. Native offsets are relative to these views, never whole-disk
LBAs. Existing file-emulator media formats remain unchanged.

## I/O and recovery contract

All reads/writes use aligned bounce buffers with `O_DIRECT`. Metadata supports
short arbitrary-byte writes through a sector-rounded read/modify/write under
the shared descriptor mutex. This is required by Store's variable-length
preparation and certificate records; it does not claim sector atomicity.
Data writes must be sector aligned, start at the kernel's current write pointer,
and fit in one zone's writable capacity. Transfers are limited to 2 MiB.

Zone reports and open/close/finish/reset operate through Linux ioctls. Reported
full-zone pointers normalize to writable capacity, regardless of the kernel's
full-zone sentinel. Read-only/offline zones reject reports. Finite open/active
limits are checked before transitions that increase usage, then enforced again
by the kernel. This adapter admission does not implement a global pool resource
scheduler. A physical reset makes no promise to erase old bytes.

Flush calls `fsync` on the shared block descriptor. A failed/short write, failed
zone mutation or failed flush poisons both views until reopening. Potentially
submitted writes are never automatically retried. Reads remain available for
reconstruction; successful write pointers alone do not establish durability.
Native recovery must reconcile its committed mapping/checksums with kernel
pointers after reopening. A forked child cannot mutate the inherited adapter.
An independently created device-node alias cannot bypass another adapter's
kernel-exclusive claim. Kernel claims coordinate cooperating exclusive users;
this does not fence privileged software issuing non-exclusive raw writes.
Exclusivity is local to the kernel and is not distributed fencing.

## Validation and remaining work

`tests/integration/linux-zoned.py` accepts binaries, never an existing device.
It requires root in a marked disposable QEMU VM, creates memory-backed null_blk
configurations named `taushora-linux-*`, and removes its configurations on exit.
The C++ adapter test checks the same guard and only accepts those configurations.
It exercises finite budgets, reduced zone capacity, metadata RMW, real kernel
write pointers, exclusive aliases, fork fencing and bootstrap corruption.
CLI tests exercise separate-process assembly, stripes/tails, translated writes,
member loss, replacement and reset/reuse at both sector sizes. Multi-group tests
add groups, grow volumes, pause/resume migration and enumerate independent
maximum member loss in both groups. With `--ublk PATH`, the harness also checks
native, translated and pool kernel I/O, fsync and recovery after killing the
daemon, using reserved export 31.

Memory-backed null_blk does not preserve data across guest reboot or power loss.
These tests cannot qualify firmware flushes, physical-sector tears, controller
cache behavior, multipath/failover, hotplug/timeouts, real-drive performance or
drive resource scheduling. Production error policy, scalable metadata and
physical hardware acceptance remain release gates.


Four 4Kn SAS HC620 drives with firmware A10B passed the Linux zone-management
sequence and reset-pointer readback. The paged-checksum RAID6 test verified
a native stripe plus tail, translated data and discard, every pair of
surviving members, and both scrubs. Each degraded process received exactly
two member paths. All drives remained powered and physically connected.
[Hardware inventory](../evidence/m0-hc620-inventory.log) and
[RAID6 qualification record](../evidence/hc620-raid6-acceptance.log).
