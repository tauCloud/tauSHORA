#!/bin/bash
# Destructive ONLY to the two designated volatile laboratory exports in QEMU.
set -euo pipefail
test "$(id -u)" = 0
test -f /etc/taushora-disposable-vm
test "$(cat /sys/class/dmi/id/sys_vendor)" = QEMU
metadata_options=()
case "${1:-default}" in
    default) ;;
    single) metadata_options=(-m single) ;;
    *) echo 'Expected default or single Btrfs metadata profile' >&2; exit 2 ;;
esac
suspend_options=()
case "${2:-}" in
    '') ;;
    --nolockfs) suspend_options=(--nolockfs) ;;
    *) echo 'Expected --nolockfs or no suspend option' >&2; exit 2 ;;
esac
for device in /dev/ublkb20 /dev/ublkb21; do
    test -b "$device"
    test "$(cat /sys/class/block/"${device##*/}"/queue/zoned)" = host-managed
    if findmnt -rn -S "$device" | read -r _; then
        echo "Refusing mounted lab device: $device" >&2
        exit 1
    fi
done
name=taushora-lab
mountpoint=/mnt/taushora-lab
test ! -e /dev/mapper/$name
mkdir -p "$mountpoint"
mountpoint -q "$mountpoint" && exit 1
writer=
cleanup() {
    if test -e /dev/mapper/$name; then
        dmsetup clear "$name" 2>/dev/null || true
        dmsetup resume "$name" 2>/dev/null || true
    fi
    if test -n "$writer"; then
        kill "$writer" 2>/dev/null || true
        wait "$writer" 2>/dev/null || true
    fi
    if mountpoint -q "$mountpoint"; then umount "$mountpoint"; fi
    if test -e /dev/mapper/$name; then dmsetup remove "$name"; fi
}
trap cleanup EXIT
uname -a
mkfs.btrfs --version
blkzone reset /dev/ublkb20
blkzone reset /dev/ublkb21
blkzone open -o 0 -l 131072 /dev/ublkb20
blkzone close -o 0 -l 131072 /dev/ublkb20
blkzone finish -o 0 -l 131072 /dev/ublkb20
blkzone reset -o 0 -l 131072 /dev/ublkb20
dd if=/dev/zero of=/dev/ublkb20 bs=4096 count=1 oflag=direct conv=notrunc status=none
blkzone report -c 1 /dev/ublkb20
if dd if=/dev/zero of=/dev/ublkb20 bs=4096 count=1 oflag=direct conv=notrunc status=none 2>/dev/null; then
    echo 'Nonsequential overwrite unexpectedly accepted' >&2
    exit 1
fi
blkzone reset /dev/ublkb20
printf '0 2097152 linear /dev/ublkb20 0\n' | dmsetup create "$name"
test "$(blockdev --getsz /dev/mapper/$name)" = 2097152
mkfs.btrfs -f -O zoned "${metadata_options[@]}" /dev/mapper/$name
mount /dev/mapper/$name "$mountpoint"
python3 - <<'PY'
import os
with open('/mnt/taushora-lab/preserved', 'wb') as f:
    f.write(bytes(range(256)) * 4096)
    f.flush()
    os.fsync(f.fileno())
PY
sha256sum "$mountpoint/preserved" > /var/tmp/taushora-preserved.sha256
umount "$mountpoint"
mount /dev/mapper/$name "$mountpoint"
sha256sum -c /var/tmp/taushora-preserved.sha256
python3 - <<'PY' &
import os, time
with open('/mnt/taushora-lab/concurrent', 'wb') as f:
    for i in range(100):
        f.write(bytes([i]) * 4096)
        f.flush()
        os.fsync(f.fileno())
        time.sleep(.02)
PY
writer=$!
dmsetup suspend "${suspend_options[@]}" "$name"
if printf '0 2097152 tau-no-target\n' | dmsetup reload "$name"; then
    echo 'Unknown mapping target unexpectedly accepted' >&2
    exit 1
fi
dmsetup resume "$name"
test "$(blockdev --getsz /dev/mapper/$name)" = 2097152
echo 'PASS: failed mapping reload preserved original capacity'
if btrfs filesystem resize 2G "$mountpoint"; then
    echo 'Btrfs accepted growth beyond the current device' >&2
    exit 1
fi
sha256sum -c /var/tmp/taushora-preserved.sha256
dmsetup suspend "${suspend_options[@]}" "$name"
printf '0 2097152 linear /dev/ublkb20 0\n2097152 2097152 linear /dev/ublkb21 0\n' | dmsetup reload "$name"
dmsetup resume "$name"
test "$(blockdev --getsz /dev/mapper/$name)" = 4194304
btrfs filesystem resize max "$mountpoint"
wait "$writer"
writer=
sha256sum -c /var/tmp/taushora-preserved.sha256
python3 - <<'PY'
with open('/mnt/taushora-lab/concurrent', 'rb') as f:
    assert f.read() == b''.join(bytes([i]) * 4096 for i in range(100))
PY
btrfs filesystem usage "$mountpoint"
umount "$mountpoint"
mount /dev/mapper/$name "$mountpoint"
sha256sum -c /var/tmp/taushora-preserved.sha256
echo 'PASS: Btrfs zoned ublk -> dm-linear, remount, concurrent write and online growth'
