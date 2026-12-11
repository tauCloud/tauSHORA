#!/bin/bash
# RFC 0023 S1-16 acceptance: the native ublk export on the asynchronous array API. Destructive only to
# new file members created here and the reserved QEMU ublk ID 28.
#
#   ublk-async.sh CLI UBLK btrfs|xfs mirror|raid5|raid6
#
# Environment: MKFS_XFS (zoned-capable mkfs.xfs, default the 6.15 build of docs/vm-validation.md),
# FSTESTS (a built xfstests checkout providing ltp/fsx and ltp/fsstress; otherwise fsx and fsstress
# on PATH; without either the smoke runs are reported as SKIP), EXPECT_D8=1 for a lab built with
# per_request_durability (no volatile cache, no FUA attribute).
#
# Checks: queue attributes in sysfs; a QD16 verified zoned fio run on the raw device; a zoned
# filesystem mount with fsx and fsstress smoke runs; SIGKILL of the daemon under fsync load, after
# which the device and the mount return errors; every write acknowledged by fsync before the kill
# survives a fresh assembly.
set -euo pipefail
test "$(id -u)" = 0
test -f /etc/taushora-disposable-vm
test "$(cat /sys/class/dmi/id/sys_vendor)" = QEMU
cli=$(realpath "${1:?CLI binary}")
daemon=$(realpath "${2:?ublk binary}")
filesystem=${3:?btrfs or xfs}
layout=${4:?mirror, raid5 or raid6}
mkfs_xfs=${MKFS_XFS:-/home/lab/xfsprogs-6.15.0/mkfs/mkfs.xfs}
case "$filesystem" in
    btrfs) command -v mkfs.btrfs >/dev/null ;;
    xfs) test -x "$mkfs_xfs" ;;
    *) exit 2 ;;
esac
case "$layout" in mirror) width=2; zone_mib=64;; raid5) width=3; zone_mib=32;; raid6) width=4; zone_mib=32;; *) exit 2;; esac
tool() {
    if test -n "${FSTESTS-}" && test -x "$FSTESTS/ltp/$1"; then echo "$FSTESTS/ltp/$1"; else command -v "$1" || true; fi
}
fsx=$(tool fsx)
fsstress=$(tool fsstress)
modprobe ublk_drv
id=28
device=/dev/ublkb$id
queue=/sys/block/ublkb$id/queue
test ! -e "$device" && test ! -e /dev/ublkc$id
scratch=$(mktemp -d /var/tmp/taushora-ublk-async.XXXXXX)
mnt=$scratch/mount
mkdir "$mnt"
pid=
writer=
metadata=
members=()
# Bounded waits only: a child that will not exit is killed, and one stuck in the kernel is reported, never
# waited for. A zombie counts as exited (it is reaped by the final wait).
alive() {
    local state
    state=$(awk '{print $3}' "/proc/$1/stat" 2>/dev/null) || return 1
    test -n "$state" && test "$state" != Z
}
await_exit() {
    local i
    for ((i=0;i<$2*10;i++)); do alive "$1" || return 0; sleep .1; done
    return 1
}
# stop_process PID SIGNAL SECONDS: the child's exit status, or 125 if it survived SIGKILL.
stop_process() {
    kill -"$2" "$1" 2>/dev/null || true
    if ! await_exit "$1" "$3"; then
        echo "process $1 ignored SIG$2 for $3 s; killing it"
        kill -KILL "$1" 2>/dev/null || true
        await_exit "$1" 30 || { echo "process $1 survived SIGKILL"; return 125; }
    fi
    local status=0
    wait "$1" || status=$?
    return "$status"
}
cleanup() {
    local status=$?
    set +e
    if test -n "$writer"; then stop_process "$writer" TERM 10; fi
    if mountpoint -q "$mnt"; then timeout 60 umount "$mnt" || umount -l "$mnt"; fi
    if test -n "$pid"; then stop_process "$pid" TERM 120; fi
    if test -n "$metadata"; then losetup -d "$metadata"; fi
    if test "$status" != 0; then cat "$scratch/daemon.log"; echo "Retained test files in $scratch"; return; fi
    rm -rf -- "$scratch"
}
trap cleanup EXIT
for ((i=0;i<width;i++)); do
    members+=("$scratch/member-$i")
    "$cli" native-member-create "${members[-1]}" "$zone_mib" 34
done
"$cli" native-array-create "$layout" ublk-async 32 "${members[@]}"
"$cli" native-volume-create filesystem 32 "${members[@]}"
start_backend() {
    "$daemon" --disposable-vm $id --native filesystem "${members[@]}" >> "$scratch/daemon.log" 2>&1 &
    pid=$!
    for ((i=0;i<300;i++)); do
        kill -0 "$pid"
        if test -b "$device" && grep -q "pid=$pid$" "$scratch/daemon.log"; then return; fi
        sleep .1
    done
    echo 'Native export readiness timed out'; return 1
}
# After the daemon died: Linux fails and removes the disk, then the DEAD registration is deleted.
await_removal() {
    for ((i=0;i<300;i++)); do
        test -e /dev/ublkc$id || return 0
        if test ! -e "$device"; then "$daemon" --disposable-vm $id --delete-dead 2>/dev/null || true; fi
        sleep .1
    done
    test ! -e /dev/ublkc$id
}
mount_fs() {
    if test "$filesystem" = btrfs; then mount "$device" "$mnt";
    else mount -t xfs -o rtdev="$device" "$metadata" "$mnt"; fi
}
start_backend
uname -a
# 1. Queue attributes (RFC 0023 2.7): a volatile write cache with FUA, neither in the D8 build.
for attribute in zoned write_cache fua nr_requests max_hw_sectors_kb chunk_sectors; do
    printf '%s=%s\n' "$attribute" "$(cat "$queue/$attribute")"
done
test "$(cat "$queue/zoned")" = host-managed
if test "${EXPECT_D8-}" = 1; then
    test "$(cat "$queue/write_cache")" = 'write through'; test "$(cat "$queue/fua")" = 0
else
    test "$(cat "$queue/write_cache")" = 'write back'; test "$(cat "$queue/fua")" = 1
fi
# 2. Many tags in flight: QD16 zoned writes with verification, then the zones are reset.
timeout 1800 fio --name=async --filename="$device" --zonemode=zbd --max_open_zones=8 --direct=1 --ioengine=libaio \
    --iodepth=16 --rw=randwrite --bs=128k --io_size=256M --verify=crc32c --do_verify=1 --output="$scratch/fio.txt"
grep -E 'IOPS|lat \(usec\)' "$scratch/fio.txt" | head -4
blkzone reset "$device"
# 3. A zoned filesystem, with fsx and fsstress smoke runs.
if test "$filesystem" = btrfs; then
    mkfs.btrfs -f -O zoned "$device"
else
    truncate -s 512M "$scratch/metadata.img"
    metadata=$(losetup --find --show "$scratch/metadata.img")
    "$mkfs_xfs" -f -r rtdev="$device",zoned=1 "$metadata"
fi
mount_fs
if test -n "$fsx"; then
    timeout 1800 "$fsx" -q -N 20000 -l 16777216 -o 131072 -S 1 "$mnt/fsx.file"
    timeout 1800 "$fsx" -q -N 5000 -l 16777216 -o 131072 -S 2 -Z -r 4096 -w 4096 -t 4096 "$mnt/fsx.direct"
    echo 'PASS fsx smoke (buffered and O_DIRECT)'
else
    echo 'SKIP fsx: set FSTESTS to a built xfstests checkout'
fi
if test -n "$fsstress"; then
    mkdir "$mnt/stress"
    timeout 3600 "$fsstress" -d "$mnt/stress" -n 2000 -p 4 -s 1 > "$scratch/fsstress.log"
    rm -rf "$mnt/stress"
    echo 'PASS fsstress smoke'
else
    echo 'SKIP fsstress: set FSTESTS to a built xfstests checkout'
fi
sync -f "$mnt"
umount "$mnt"
mount_fs
# 4. SIGKILL under fsync load. A file is acknowledged once its data and directory are fsynced; the
# writer must then stop on EIO, nothing else (not ENOSPC, not EROFS).
mkdir "$mnt/kill"
python3 - "$mnt/kill" "$scratch/acked" <<'PY' &
import errno, hashlib, os, sys
directory, acked = sys.argv[1], sys.argv[2]
with open(acked, 'w') as log:
    for i in range(100000):
        data = os.urandom(1 << 20)
        path = os.path.join(directory, f'f{i}')
        try:
            with open(path, 'wb') as f:
                f.write(data); f.flush(); os.fsync(f.fileno())
            fd = os.open(directory, os.O_RDONLY)
            try: os.fsync(fd)
            finally: os.close(fd)
        except OSError as e:
            print(f'writer stopped after {i} files: {e}', flush=True)
            sys.exit(0 if e.errno == errno.EIO else f'the writer failed with {errno.errorcode.get(e.errno)}, not EIO')
        log.write(f'{hashlib.sha256(data).hexdigest()}  {path}\n'); log.flush()
sys.exit('the writer never saw an error')
PY
writer=$!
for ((i=0;i<600;i++)); do
    test "$(wc -l < "$scratch/acked" 2>/dev/null || echo 0)" -ge 8 && break
    alive "$writer"
    sleep .1
done
test "$(wc -l < "$scratch/acked")" -ge 8
kill -KILL "$pid"
await_exit "$pid" 30
wait "$pid" 2>/dev/null || true; pid=
# The writer stops by itself on EIO; SIGKILL after 120 s fails the test.
writer_status=0
await_exit "$writer" 120 || echo 'the writer did not stop within 120 s'
stop_process "$writer" KILL 10 || writer_status=$?
writer=
test "$writer_status" = 0
# The device fails without hanging (a quiesced device awaiting user recovery would hang: exit 124). A
# direct read must report EIO; ENOENT or ENXIO count only when the disk is gone afterwards (removed).
set +e
timeout 60 dd if="$device" of=/dev/null bs=4k count=1 iflag=direct status=none 2> "$scratch/dd.err"
read_status=$?
set -e
cat "$scratch/dd.err"
if test "$read_status" = 0 || test "$read_status" = 124; then
    echo "a direct read of the device returned $read_status after the daemon died"; exit 1
elif grep -q 'Input/output error' "$scratch/dd.err"; then
    device_result='EIO from the device'
elif test ! -e "$device" && grep -Eq 'No such file or directory|No such device' "$scratch/dd.err"; then
    device_result='disk already removed (ENOENT/ENXIO)'
else
    echo 'the device failed with neither EIO nor removal'; exit 1
fi
# The mount sees EIO: an O_DIRECT read of an acknowledged file must reach the dead device. Exit 5 is EIO,
# 3 any other error, 0 a success. A new write and fsync is tried too, and only reported.
first=$(awk 'NR==1 {print $2}' "$scratch/acked")
set +e
timeout 60 python3 - "$first" <<'PY'
import errno, mmap, os, sys
buffer = mmap.mmap(-1, 1 << 20)
try:
    fd = os.open(sys.argv[1], os.O_RDONLY | os.O_DIRECT)
    os.preadv(fd, [buffer], 0)
except OSError as e:
    print(f'mount read: {e}')
    sys.exit(5 if e.errno == errno.EIO else 3)
sys.exit(0)
PY
mount_status=$?
timeout 60 python3 -c 'import os,sys; f=open(sys.argv[1],"wb"); f.write(b"x"*4096); f.flush(); os.fsync(f.fileno())' \
    "$mnt/after-kill"
fsync_status=$?
set -e
echo "read_status=$read_status mount_status=$mount_status fsync_status=$fsync_status"
test "$mount_status" = 5
test "$fsync_status" != 0 && test "$fsync_status" != 124
timeout 120 umount "$mnt" || umount -l "$mnt"
await_removal
echo "PASS a killed daemon fails the device: writer stopped on EIO, $device_result, EIO in the mount, disk removed"
# 5. A fresh assembly keeps every acknowledged write.
start_backend
mount_fs
sha256sum --quiet -c "$scratch/acked"
echo "PASS $(wc -l < "$scratch/acked") fsynced files intact after reassembly"
umount "$mnt"
stop_process "$pid" TERM 120; pid=
grep -E '^native_(staging|read) ' "$scratch/daemon.log" || true
"$cli" native-scrub "${members[@]}"
test ! -e "$device"
echo "PASS: async ublk $filesystem on native $layout; attributes, QD16 zoned fio, fsx/fsstress smoke, SIGKILL fails the device, acknowledged writes survive"
