#!/bin/bash
# Disposable M0 XFS experiment, not an array durability qualification.
set -euo pipefail
test "$(id -u)" = 0
test -f /etc/taushora-disposable-vm
test "$(cat /sys/class/dmi/id/sys_vendor)" = QEMU
mkfs=${1:?Pass the qualified mkfs.xfs binary}
growfs=${2:?Pass the matching xfs_growfs binary}
for device in /dev/ublkb20 /dev/ublkb21; do
    test -b "$device"
    test "$(cat /sys/class/block/"${device##*/}"/queue/zoned)" = host-managed
    if findmnt -rn -S "$device" | read -r _; then exit 1; fi
done
name=taushora-xfs-rt
mnt=/mnt/taushora-xfs
test ! -e /dev/mapper/$name
mkdir -p "$mnt"
mountpoint -q "$mnt" && exit 1
scratch=$(mktemp -d /var/tmp/taushora-xfs.XXXXXX)
metadata=
writer=
cleanup() {
    if test -e /dev/mapper/$name; then dmsetup clear "$name" 2>/dev/null || true; dmsetup resume "$name" 2>/dev/null || true; fi
    if test -n "$writer"; then kill "$writer" 2>/dev/null || true; wait "$writer" 2>/dev/null || true; fi
    if mountpoint -q "$mnt"; then umount "$mnt"; fi
    if test -e /dev/mapper/$name; then dmsetup remove "$name"; fi
    if test -n "$metadata"; then losetup -d "$metadata"; fi
    rm -f "$scratch/metadata.img"
    rmdir "$scratch"
}
trap cleanup EXIT
uname -a
"$mkfs" -V
"$growfs" -V
blkzone reset /dev/ublkb20
blkzone reset /dev/ublkb21
printf '0 2097152 linear /dev/ublkb20 0\n' | dmsetup create "$name"
truncate -s 512M "$scratch/metadata.img"
metadata=$(losetup --find --show "$scratch/metadata.img")
"$mkfs" -f -r rtdev=/dev/mapper/$name,zoned=1 "$metadata"
mount -t xfs -o rtdev=/dev/mapper/$name "$metadata" "$mnt"
python3 - <<'PY'
import os
with open('/mnt/taushora-xfs/preserved', 'wb') as f:
    f.write(bytes(range(256)) * 4096)
    f.flush()
    os.fsync(f.fileno())
PY
sha256sum "$mnt/preserved" > /var/tmp/taushora-xfs.sha256
umount "$mnt"
mount -t xfs -o rtdev=/dev/mapper/$name "$metadata" "$mnt"
sha256sum -c /var/tmp/taushora-xfs.sha256
python3 - <<'PY' &
import os, time
with open('/mnt/taushora-xfs/concurrent', 'wb') as f:
    for i in range(100):
        f.write(bytes([i]) * 4096)
        f.flush()
        os.fsync(f.fileno())
        time.sleep(.02)
PY
writer=$!
# The mounted realtime device still has only 262144 filesystem blocks.
if "$growfs" -R 524288 "$mnt"; then
    echo 'XFS accepted growth beyond the current realtime device' >&2
    exit 1
fi
sha256sum -c /var/tmp/taushora-xfs.sha256
dmsetup suspend "$name"
printf '0 2097152 linear /dev/ublkb20 0\n2097152 2097152 linear /dev/ublkb21 0\n' | dmsetup reload "$name"
dmsetup resume "$name"
if ! "$growfs" -r "$mnt"; then
    echo 'GROWTH_BLOCKED: native XFS mounted and remounted, but realtime expansion failed'
    exit 2
fi
wait "$writer"
writer=
sha256sum -c /var/tmp/taushora-xfs.sha256
python3 - <<'PY'
with open('/mnt/taushora-xfs/concurrent', 'rb') as f:
    assert f.read() == b''.join(bytes([i]) * 4096 for i in range(100))
PY
umount "$mnt"
mount -t xfs -o rtdev=/dev/mapper/$name "$metadata" "$mnt"
sha256sum -c /var/tmp/taushora-xfs.sha256
echo 'PASS: XFS zoned realtime, conventional VM metadata, remount and online growth'
