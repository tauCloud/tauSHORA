# Disposable VM laboratory

No integration script is a host hardware test. They require root, a QEMU DMI
vendor and `/etc/taushora-disposable-vm` inside the guest. The ublk frontend
exports only requested IDs 20–31 and never opens physical disks. Its default
anonymous-file backend is volatile. `--native VOLUME FILE...` instead assembles
persistent file-backed `stripe_array` members; `--block VOLUME FILE...` exposes
conventional translation over those members. Both persistent modes test recovery.

Provision Debian 13 with QEMU, an overlay of the official genericcloud image,
and a cloud-init seed containing an ephemeral SSH key. Use user networking with
SSH bound to `127.0.0.1`; do not bridge the guest onto the LAN. KVM is optional;
TCG works. Allocate 2 vCPUs, 2 GiB RAM and a 12 GiB overlay. Verify the image
against the official SHA512SUMS before booting. Keep images, keys and guest logs
outside the repository. Exact versions used are in `docs/vm-validation.md`.

`python3 scripts/vm/create.py --image IMAGE --sha512 OFFICIAL_DIGEST
--directory NEW_DIRECTORY` automates checksum verification, key/seed/overlay
creation and boot. The directory must not exist. Wait for the guest marker
`/var/tmp/taushora-ready` before compiling. A different `--port` permits a second
independent guest. Shut down through guest `sudo poweroff` when finished.

Install inside the guest:

```sh
sudo apt-get update
sudo apt-get install -y g++ make liburing-dev linux-image-amd64 \
  btrfs-progs xfsprogs fio dmsetup kmod
sudo touch /etc/taushora-disposable-vm
sudo modprobe ublk_drv
sudo modprobe null_blk nr_devices=0
```

Installing a kernel does not select the running kernel. Before baseline tests,
boot the installed Debian 6.12 generic kernel through the guest bootloader and
record `uname -r` plus its `/boot/config-*`. The genericcloud image initially
boots a cloud kernel; the image name does not qualify the generic kernel variant.
The recorded generic-baseline rebuild runs used `6.12.117+deb13-amd64`.

Build with the optional xmake target:

```sh
xmake f --ublk_lab=y
xmake shora_ublk_lab
```

For a minimal guest without xmake, build and link the core sources as well:

```sh
g++ -std=c++20 -Wall -Wextra -Werror -O2 -pthread -Iinclude \
  apps/lab/main.cpp $(find src -name '*.cpp' -print) -luring -o ublk-lab
sudo ./ublk-lab --disposable-vm 20
```

Run another instance on ID 21, then run:

```sh
sudo bash tests/integration/btrfs-growth.sh
```

The script erases **only the disposable exports 20 and 21**. It tests zone
management, overwrite rejection, Btrfs formatting/remount, dm-linear extension
under a concurrent fsync workload, filesystem resize, and payload verification.
Stop the daemons with SIGTERM after unmounting/removing the test mapping. The
daemon deletes its own kernel ublk device. Unexpected daemon death deliberately
has no replay/recovery policy; it is not the future persistent frontend.

Enhanced-profile work requires booting a separately installed newer kernel and
matching xfsprogs in the guest. Never upgrade the host as part of these tests.

For XFS, run `tests/integration/xfs-zoned.sh MKFS_XFS XFS_GROWFS` as root in the
guest, with matching zoned-capable tools. The script creates a disposable
conventional metadata image on the guest disk and uses exports 20/21 for realtime
data. This is a platform experiment, not protected array metadata qualification.

To compare direct growth, start a fresh ID 22–31 with `--probe-grow`, then run
`tests/integration/direct-growth.sh ID DAEMON_PID` as guest root. SIGUSR1 requests
one expansion to 2 GiB. The script verifies the old payload and checks the
kernel's zone count, not just capacity. Exit 2 records an unqualified growth
path. On the tested enhanced kernel, the capacity updated but zone count did
not; use the demonstrated dm-linear path for subsequent work.

For persistent filesystem acceptance, build `shora` and the frontend, then run
inside the marked guest:

```sh
sudo bash tests/integration/native-filesystem.sh /path/to/shora /path/to/ublk-lab btrfs raid5
sudo bash tests/integration/native-filesystem.sh /path/to/shora /path/to/ublk-lab xfs mirror /path/to/mkfs.xfs /path/to/xfs_growfs
```

Repeat with mirror, RAID5 and RAID6. Btrfs uses the qualified baseline kernel;
zoned XFS uses the enhanced kernel and tools. The script creates its own member
files, exports ID 28, validates daemon-death reassembly and remount, then grows a
dm-linear view over existing capacity during fsync writes. Cleanup removes only
its own files after successful unmount and device removal. Native startup may
reclaim a DEAD ublk registration only when its marker, UID and exited owner PID
match; it never takes over a live export.

### Asynchronous native export (RFC 0023 S1-16)

The native export serves each ublk tag as one asynchronous `volume_request`, so a
queue keeps many tags in flight. It advertises a volatile write cache with FUA
(`queue/write_cache` is `write back`, `queue/fua` is `1`), except in a
`per_request_durability` (D8) build, which advertises neither. It never sets
`UBLK_F_USER_RECOVERY`: if the daemon dies or the array is poisoned, I/O fails
with EIO and the disk is removed.

fsx and fsstress come from a built xfstests checkout (Debian packages neither):

```sh
sudo apt-get install -y git make gcc autoconf automake libtool pkg-config \
  uuid-dev libattr1-dev libacl1-dev libaio-dev liburing-dev xfslibs-dev fio
git clone --depth 1 https://git.kernel.org/pub/scm/fs/xfs/xfstests-dev.git
make -C xfstests-dev -j2        # builds xfstests-dev/ltp/fsx and ltp/fsstress
```

Build the frontend against a fresh core library and run, as guest root. The
guest links the packaged liburing (`-luring`). A host build without liburing-dev
instead uses the repository copy:
`-Ilocal/liburing/include ... local/liburing/lib/liburing.a`.

```sh
g++ -std=c++20 -Wall -Wextra -Werror -O2 -pthread -Iinclude \
  apps/lab/main.cpp build/linux/x86_64/release/libtau_shora.a -luring -o ublk-lab
sudo FSTESTS=$PWD/xfstests-dev bash tests/integration/ublk-async.sh ./shora ./ublk-lab btrfs raid5
sudo FSTESTS=$PWD/xfstests-dev MKFS_XFS=/path/to/mkfs.xfs \
  bash tests/integration/ublk-async.sh ./shora ./ublk-lab xfs raid5
sudo bash tests/integration/native-stripe-ublk.sh ./shora ./ublk-lab
```

`ublk-async.sh` reserves ID 28 and creates its own file members. It checks the
queue attributes in sysfs, runs a verified QD16 zoned fio job on the raw device,
formats a zoned Btrfs, or zoned XFS with a loop-image metadata device, and runs
fsx (buffered and O_DIRECT) and fsstress on the mount; without them it prints
`SKIP`. It then SIGKILLs the daemon under a fsync workload. The writer must stop
on EIO. A direct read of the device must fail with EIO without hanging; ENOENT or
ENXIO also count, but only when the disk is gone afterwards, and the PASS line
says which happened. An O_DIRECT read in the mount must fail with EIO, and the
disk must go away. Every wait and tool run is time-limited. A fresh assembly must keep every file whose
fsync returned. Set `EXPECT_D8=1` for a D8 lab, which expects `write through` and
`fua` 0. Btrfs uses the baseline 6.12 kernel; zoned XFS uses the enhanced kernel
and the xfsprogs 6.15 build.

`tests/integration/native-guest-restart.py prepare CLI NEW_DIRECTORY` creates a
separate acknowledged-write fixture. After an intentionally ungraceful reboot of
this disposable guest, run its `verify` mode with the same CLI and directory.
It checks independent expected bytes with each permitted single-member loss.
This is a guest-cache-loss test; the host/QEMU remain running.

Conventional ext4/XFS acceptance uses
`tests/integration/block-filesystem.sh CLI UBLK ext4|xfs mirror|raid5|raid6`.
It reserves ID 29 and creates new file members. Both filesystem data and metadata
are stored on the translated device. Tests include random overwrite/fsync, trim,
daemon-death reassembly, read-only filesystem checks and post-GC remount. Manual
exports use `--block VOLUME FILE...`; the volume must first be formatted by the
CLI's `block-create` command. There is no live translated-volume growth yet.

Append `rebuild` as argument 5 of `block-filesystem.sh`, or argument 7 of
`native-filesystem.sh` (after the XFS tool paths), to include member rebuilding.
The script enrolls a new member while the export is closed, persists a pause,
then re-exports and mounts. Once a foreground fsync workload is running, SIGUSR2
resumes copying in the daemon's control thread. It verifies job completion and
payloads; the native script also grows the dm-linear view during the copy.
This validates foreground I/O during rebuilding, not a live enrollment RPC.

For example, on the baseline kernel:

```sh
sudo bash tests/integration/native-filesystem.sh /path/to/shora /path/to/ublk-lab btrfs raid5 "" "" rebuild
sudo bash tests/integration/block-filesystem.sh /path/to/shora /path/to/ublk-lab ext4 raid5 rebuild
```

To protect both devices of zoned XFS on the same array, use the enhanced generic
kernel and run:

```sh
sudo bash tests/integration/protected-xfs.sh /path/to/shora /path/to/ublk-lab mirror /path/to/mkfs.xfs /path/to/xfs_growfs
```

Repeat for `raid5` and `raid6`. This reserves IDs 28/29 and creates new regular-file
members. The frontend's `--xfs DATA METADATA FILE...` mode exports two distinct
volumes from one array; `--xfs-read-only` accepts surviving members for a
`ro,norecovery` mount. Both volumes must exist, and metadata must already be
formatted with `block-create`. The script performs that setup itself, including
a startup rollback test with the second ID occupied. It then checks fsync and
realtime growth during rebuilding and one maximal-loss read-only recovery per
layout. The previous `native-filesystem.sh ... xfs` experiment remains useful
for transport comparison but keeps its separate unprotected metadata loopfile.

The same protected-XFS harness accepts `scrub` or `rebalance` as argument 6,
after the XFS tool paths. It starts and pauses a native maintenance job, mounts
both protected exports, then resumes via SIGUSR2 while writing/fsyncing and
growing the realtime dm view. The final maximum-tolerance read-only mount
checks both devices. This mode exercises intra-group band relocation; it does
not create additional redundancy groups.

## S1.5 pool and block regression

All eight scripts below import `tests/integration/pool_matrix.py`. Keep it beside
the scripts when copying them into the guest. Each test creates new sparse file
members. The default profiles remain mirror ×2, RAID5 ×3 and RAID6 ×4.
`--four-drive` selects RAID0, RAID10, RAID5 and RAID6 with **four members per
group**. Append `--layout raid10`, for example, to isolate one four-drive case.
Unset `TAUSHORA_WIDE_RAID6` for this matrix.

The three file tests need only the CLI. Run unprivileged in the checkout.

```sh
set -e
for test in native-pool-file pool-balance-file pool-block-file; do
    python3 "tests/integration/$test.py" ./shora --four-drive
done
```

Run the following only as root in a marked disposable QEMU guest. Use the
write-back build with `--ublk_lab=y`, Python with assertions enabled, kmod,
util-linux `blockdev`, ublk_drv, and unused lab IDs 28–31. Keep `/var/tmp`
available for sparse members. Run the scripts serially within a guest.
The two exports of `--pool-xfs` are exercised directly without formatting.

```sh
set -e
for test in native-pool-ublk pool-paired-ublk live-pool-balance incremental-gc-ublk block-cache-ublk; do
    python3 "tests/integration/$test.py" ./shora ./shora_ublk_lab --four-drive
done
```

Expect 12 file and 28 ublk PASS lines. Omit `--four-drive` for the original
9 file and 21 ublk cases. The [recorded runs](../../docs/vm-validation.md#s15-pool-and-block-recovery)
include both profiles, the observed GC work and cache fault counters.

### RAID10 stall probes

Use the same disposable guest and a write-back build. The GC probe needs
unused ublk ID 30 and the Python helper `pool_matrix.py`. It creates four
new file members per case. Pass `--control PATH` to run an additional
instrumented pre-fix lab binary first. The fixed build must reclaim the
first victim before the second reserve boundary, then pass a full readback
and scrub with the cache removed.

```sh
python3 tests/integration/raid10-gc-progress.py ./shora ./shora_ublk_lab
```

Build the checkpoint probe against the matching Release library with
io_uring enabled. Substitute the actual build output directory as needed.

```sh
clang++ -std=c++20 -O2 -Iinclude -DTAU_SHORA_URING=1 \
    tests/integration/fragmented-checkpoint.cpp build/linux/x86_64/release/libtau_shora.a \
    -luring -pthread -o fragmented-checkpoint
```

Run only in a marked disposable QEMU guest with configfs mounted and devtmpfs
available. The probe creates four memory-backed zoned devices and takes no
device arguments. Check that all 768 leaves match after reassembly, scrub
passes and the cumulative ring write count increases on fragmented rounds.
The kernel's four-millisecond completion delay is synthetic. See the
[paired measurements](../../docs/hc620-stalls.md) for the control build.

Run the probe again with `--paced` to enable a 64-extent target on the
small test arena. Both modes issue the same explicit flushes. Early ticks
must leave the long commit timer alone. In the paced run, a flush on the
fragmented overlay must publish a smaller checkpoint, and the recovered
tree must still pass the full comparison and scrub.

```sh
modprobe null_blk nr_devices=0
./fragmented-checkpoint
./fragmented-checkpoint --paced
```

## Multi-group core and CLI acceptance

The pool tests currently exercise the in-memory simulator and persistent member
files. They can run unprivileged in the guest after building the core/CLI:

```sh
./core-tests 'native multi-group'
./core-tests 'full-zone append'
python3 tests/integration/native-pool-file.py ./shora
```

The file test creates its own temporary members, adds groups, grows volumes,
pauses/resumes/cancels cross-group movement, and reopens after every command.
It checks all independent maximum-loss combinations across three groups and
missing-group isolation. Run the full core suite as well for shared `stripe_array`
and `block_volume` regressions. Record the source manifest and compiler flags.

The `--pool VOLUME GROUPS...` and `--pool-read-only VOLUME GROUPS...` modes export
one zoned pool volume; separate member groups with `--group`. The raw kernel
acceptance uses reserved export 30:

```sh
sudo python3 tests/integration/native-pool-ublk.py ./shora ./ublk-lab
```

It checks deferred source writes, unrelated-zone progress, flush ordering,
resume, SIGKILL recovery, degraded read-only exports and shutdown with a deferred
request. Close client descriptors after their I/O completes/fails; synchronous
baseline deletion waits for them. The original native/block/protected-XFS
scripts validate single arrays and cannot qualify multi-group growth.

The separate baseline Btrfs pool harness enrolls a second group with the export
closed, grows the actual volume from 1 to 2 GiB, re-exports with a new zone count,
resizes the mounted filesystem and writes 1025 MiB with compression disabled:

```sh
sudo bash tests/integration/native-pool-btrfs.sh ./shora ./ublk-lab mirror
```

Repeat with `raid5` and `raid6` and record results individually. This uses export
28 and sparse file members. It proves more than exposing preallocated capacity;
it does not provide live in-daemon group enrollment. A completed successful log
is required before claiming that layout's filesystem growth qualification.

## Linux host-managed adapter acceptance

Build the core and CLI normally, then link the dedicated adapter test against
that exact core library:

```sh
g++ -std=c++20 -O2 -Wall -Wextra -Werror -Iinclude \
  -DTAUSHORA_TEST_REPORT_BUDGET -Wl,--wrap=ioctl \
  tests/integration/linux-device.cpp path/to/libtau_shora.a -pthread -o linux-device
sudo python3 tests/integration/linux-zoned.py ./shora ./linux-device --ublk ./ublk-lab
```

For the separate shoraFS test, build with `--shorafs=y` and include both
`linux-zoned.py` and `shorafs.py` in the guest. Run inside the same
disposable QEMU environment with FUSE enabled.

```sh
sudo python3 tests/integration/linux-zoned.py ./shora ./linux-device --shorafs-only ./shorafs
```

This uses four new memory-backed zoned devices per layout. It checks
exclusive Linux member access, direct staging, an overwrite after fsync,
forced process exit, loss of both cache files and HDD-only reassembly.

For the [95% occupancy test](../../docs/s6-full-v9.md), include
`tests/integration/shorafs-full.py`, `benchmarks/hc620/s6full.py`,
`shora` and `shorafs` in the disposable FUSE guest. Keep the repository
paths or place both Python files in the same directory. The test creates
four temporary file members for each layout and removes all three cache
files before a reversed read-only import. No block devices are required.

```sh
python3 shorafs-full.py --bin /bin --layout raid10
python3 shorafs-full.py --bin /bin --layout raid10 --crash
```

The second invocation kills its own writable FUSE daemon after the
last successful sync and live-byte check. Both invocations verify
every byte after reopening. Omit `--layout` to test all four layouts.
Add `--timings` to emit a `TIMINGS` JSON record for each successful
readback. It pairs the caller's interval summaries with a single
quiescent callback window and the cold digest.
An abrupt process exit leaves the operating system and its caches
running. Actual power-loss tests require separate equipment and a
separate procedure.

To verify the separate [FUSE over io_uring transport](../../docs/shorafs-fuse-uring.md),
include `shorafs-uring.py` and `shorafs.py` on a guest with libfuse
3.18 or newer. Run `python3 shorafs-uring.py /bin --expect fallback`
with `fuse.enable_uring=0` on the disposable guest command line. Boot
the same image with `fuse.enable_uring=1` and use `--expect ring`.
The script checks actual callback transport counters, file contents
and recovery after a killed process. It needs no block devices.

The io_uring backend (RFC 0023 S1-10) is optional. To qualify it, build the core
with it (liburing-dev installed) and add `--require-uring`; the adapter test then
drives ring writes, reads, flushes, the submitted write pointer and helper zone
operations on each null_blk scratch, and the CLI runs use io_uring queues for
their Linux members:

```sh
xmake f -m release --uring=y && xmake -j2 tau_shora shora
g++ -std=c++20 -O2 -Wall -Wextra -Werror -Iinclude \
  -DTAUSHORA_TEST_REPORT_BUDGET -Wl,--wrap=ioctl \
  tests/integration/linux-device.cpp build/linux/x86_64/release/libtau_shora.a \
  -luring -pthread -o linux-device
sudo python3 tests/integration/linux-zoned.py build/linux/x86_64/release/shora ./linux-device --require-uring
```

Without xmake, add `-DTAU_SHORA_URING=1` to the core compilation and `-luring` to
every link.

The script requires the disposable-QEMU marker and root. It loads null_blk with
no default devices, creates its own memory-backed configfs devices, tests both
512/4096 sectors with reduced zone capacities, and removes its configurations.
It accepts no pre-existing block-device argument. With `--ublk` it also tests a
four-member RAID5 pool block export and a mirror with finite zone limits. Check
that sysfs reports 6 open and active slots with physical limits of 8, then 5
with a closed partial zone on a sibling volume. The last open must succeed,
the next must fail, and reset must preserve the sibling's data. Null_blk data survives
process reopen, not guest power loss. See RFC 0012 for admission restrictions and
hardware qualification gaps. Do not substitute host or existing guest disks.

To check both the standalone and paired v8 limits on four file members, reserve
unused lab IDs 28 and 29. Run in a disposable VM with the same ublk prerequisites
and a version of `blkzone` supporting `capacity`.

```sh
sudo python3 tests/integration/native-zone-limits.py ./shora ./ublk-lab
```

Expect four PASS lines for RAID0, RAID10, RAID5 and RAID6. This checks the first
zone's capacity and length, writes and syncs metadata with every advertised data
slot open, verifies the RAID5 padding rejects writes, and reopens both volumes.
Filesystem mount and recovery tests remain separate.

### S1.5 four-drive matrix

Use a disposable QEMU guest with the marker above, a write-back build,
unused ublk IDs 28 and 29, and sparse-file support in `TMPDIR`. The recorded
guest used 6 GiB RAM, tmpfs, Python 3, util-linux with `blkzone capacity`,
fio with libaio and zbd, zoned Btrfs and XFS, and an xfsprogs build accepting
`-r rtdev=...,zoned=1`. Load the filesystem modules if needed. Run as guest
root. Set `MKFS_XFS` to select a non-default formatter.

```sh
python3 tests/integration/native-four-drive.py ./shora ./ublk-lab
# Select one case for diagnosis. Both options can be repeated.
python3 tests/integration/native-four-drive.py ./shora ./ublk-lab --layout raid5 --target xfs
```

Expect twelve JSON result lines in a complete run. Each case creates fresh
file members. The script checks the zone length, writable capacity, open
and active limits, write cache and FUA. It writes and reads 64 MiB with fio
and independently checks every byte after reassembly. Raw tests also check a
direct synchronous write in the next zone. Filesystem tests kill the daemon
after fsync of a file and its renamed directory entry. Kernel device removal
messages during this step are expected. The six redundant filesystem cases
replace member zero, resume an initially paused job under direct read load,
then check restored redundancy and data on a fresh assembly. Allow time for
rebuild. Failure retains the scratch directory in the disposable guest.
See [results and limitations](../../docs/vm-validation.md#s15-four-drive-matrix).

#### Small zoned Btrfs volumes

Use the same disposable guest and write-back build. Only Btrfs tools are
needed alongside fio, util-linux and the ublk setup for these cases.

```sh
for zones in 16 32; do
    python3 tests/integration/native-four-drive.py ./shora ./ublk-lab \
        --small-btrfs "$zones" --finite-zone-limits || exit 1
done
```

Each run covers all four layouts unless restricted with `--layout`. It
checks default DUP metadata and system profiles, both queue limits, a
16 MiB buffered write with final fsync, a separate 16 MiB direct write
and read, and both files plus a synced rename after SIGKILL and reassembly.
The 130-zone suite covers replacement separately.

On Debian 6.12, omit `--finite-zone-limits` to check the default queue.
On Backports 7.3.4 and Ubuntu 7.0, the same control with `--layout raid5`
can block in kernel writeback. Use a fresh VM with a host-side timeout
for each negative control. Capture blocked tasks with SysRq-w from the
guest before discarding it. A userspace timeout alone can leave a stuck
mount. See the [kernel comparison](../../docs/vm-validation.md#btrfs-small-volume-retest).

## Pool block translation and paired XFS

Create the pool's native metadata volume first, then use `pool-block-create`
to format its translated view. `--pool-xfs DATA METADATA GROUPS...` exports the
two views through a single pool session; its read-only counterpart accepts
independent member loss within every group's protection budget.

```sh
./core-tests 'pool block'
python3 tests/integration/pool-block-file.py ./shora
sudo python3 tests/integration/pool-paired-ublk.py ./shora ./ublk-lab
sudo bash tests/integration/native-pool-xfs.sh ./shora ./ublk-lab mirror \
  /path/to/mkfs.xfs /path/to/xfs_growfs
```

The paired raw test reserves IDs 30–31 and checks metadata progress while a
native data request is deferred for migration. The XFS harness reserves IDs
28–29, uses fresh file members, a 512 MiB protected metadata device and an actual
1-to-2 GiB realtime-volume growth onto a new group. Repeat the filesystem test
for RAID5 and RAID6 on the qualified enhanced kernel/xfsprogs profile. It writes
1025 MiB and verifies hashes after daemon death, then scrubs both pool and
translation. Enrollment is offline; mounted XFS resize is online. No filesystem
PASS may be claimed until that layout's full log completes.

Translated pool volumes have a fixed backing-zone count. Close a translated
view before moving its backing zones; finish/cancel a pending move before
reopening it. The paired native data volume can migrate while translated
metadata writes continue. See RFC 0013 for the exact ownership contract.

For ordinary ext4/XFS directly on a translated pool volume (no separate zoned
realtime export), use the baseline-compatible harness on reserved ID 29:

```sh
sudo bash tests/integration/pool-block-filesystem.sh ./shora ./ublk-lab ext4 mirror
sudo bash tests/integration/pool-block-filesystem.sh ./shora ./ublk-lab xfs raid5
```

Run both filesystems on each layout. This checks overwrite/fsync, discard via
trim, daemon restart, filesystem check, pool translation GC and payload hashes;
it does not qualify in-place translated-volume growth.
