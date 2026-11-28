#!/bin/bash
# Destructive only to newly created file members and a reserved QEMU ublk ID.
set -euo pipefail
test "$(id -u)" = 0
test -f /etc/taushora-disposable-vm
test "$(cat /sys/class/dmi/id/sys_vendor)" = QEMU
cli=$(realpath "${1:?CLI binary}")
daemon=$(realpath "${2:?ublk binary}")
filesystem=${3:?btrfs or xfs}
layout=${4:?mirror, raid5 or raid6}
mkfs_xfs=${5:-/home/lab/xfsprogs-6.15.0/mkfs/mkfs.xfs}
grow_xfs=${6:-/home/lab/xfsprogs-6.15.0/growfs/xfs_growfs}
rebuild=${7:-}
test -z "$rebuild" || test "$rebuild" = rebuild
case "$filesystem" in
    btrfs) case "$(uname -r)" in 6.12.*) ;; *) echo 'Use the qualified baseline kernel for Btrfs'; exit 2;; esac;;
    xfs) test -x "$mkfs_xfs"; test -x "$grow_xfs";;
    *) exit 1;;
esac
case "$layout" in mirror) width=2; zone_mib=64;; raid5) width=3; zone_mib=32;; raid6) width=4; zone_mib=32;; *) exit 1;; esac
modprobe ublk_drv
device=/dev/ublkb28
name=taushora-native-validation
test ! -e "$device"
test ! -e /dev/mapper/$name
scratch=$(mktemp -d /var/tmp/taushora-native-fs.XXXXXX)
mnt=$scratch/mount
mkdir "$mnt"
pid=
metadata=
writer=
retired=
members=()
cleanup() {
    local status=$?
    set +e
    if test -e /dev/mapper/$name; then dmsetup clear "$name" 2>/dev/null; dmsetup resume "$name" 2>/dev/null; fi
    if test -n "$writer"; then kill "$writer" 2>/dev/null; wait "$writer" 2>/dev/null; fi
    if mountpoint -q "$mnt"; then umount "$mnt" || { echo "Cleanup retained mounted experiment: $scratch"; return; }; fi
    if test -e /dev/mapper/$name; then dmsetup remove "$name" || { echo "Cleanup retained active mapping: $scratch"; return; }; fi
    if test -n "$pid"; then kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; fi
    if test -n "$metadata"; then losetup -d "$metadata"; fi
    if test "$status" != 0; then cat "$scratch/daemon.log"; fi
    rm -f "${members[@]}" "$scratch/metadata.img" "$scratch/daemon.log" "$scratch/checksums" "$scratch/writer-ready"
    if test -n "$retired"; then rm -f "$retired"; fi
    rmdir "$mnt" "$scratch"
}
trap cleanup EXIT
for ((i=0;i<width;i++)); do
    members+=("$scratch/member-$i")
    "$cli" native-member-create "${members[-1]}" "$zone_mib" 34
done
"$cli" native-array-create "$layout" native-fs 32 "${members[@]}"
"$cli" native-volume-create filesystem 32 "${members[@]}"
start_backend() {
    "$daemon" --disposable-vm 28 --native filesystem "${members[@]}" >> "$scratch/daemon.log" 2>&1 &
    pid=$!
    for ((i=0;i<300;i++)); do
        kill -0 "$pid"
        if test -b "$device" && test "$(blockdev --getsz "$device" 2>/dev/null || true)" = 4194304 &&
            grep -q "pid=$pid$" "$scratch/daemon.log"; then return; fi
        sleep .1
    done
    echo 'Native export readiness timed out'; return 1
}
make_mapping() { printf '0 %s linear %s 0\n' "$1" "$device" | dmsetup create "$name"; }
mount_fs() {
    if test "$filesystem" = btrfs; then mount /dev/mapper/$name "$mnt";
    else mount -t xfs -o rtdev=/dev/mapper/$name "$metadata" "$mnt"; fi
}
start_backend
uname -a
blkzone report -c 2 "$device"
make_mapping 2097152
if test "$filesystem" = btrfs; then
    mkfs.btrfs -f -O zoned /dev/mapper/$name
else
    truncate -s 512M "$scratch/metadata.img"
    metadata=$(losetup --find --show "$scratch/metadata.img")
    "$mkfs_xfs" -f -r rtdev=/dev/mapper/$name,zoned=1 "$metadata"
fi
mount_fs
python3 - "$mnt" <<'PY'
import os, sys
from pathlib import Path
root = Path(sys.argv[1])
with (root / 'preserved').open('wb') as f:
    f.write(bytes(range(256)) * 4096)
    f.flush(); os.fsync(f.fileno())
PY
sha256sum "$mnt/preserved" > "$scratch/checksums"
umount "$mnt"
dmsetup remove "$name"
kill -KILL "$pid"; wait "$pid" 2>/dev/null || true; pid=
for ((i=0;i<100;i++)); do if test ! -e "$device"; then break; fi; sleep .1; done
test ! -e "$device"
if test "$rebuild" = rebuild; then
    retired=${members[0]}; members[0]=$scratch/replacement
    "$cli" native-member-create "${members[0]}" "$zone_mib" 34
    "$cli" native-replace 0 "${members[0]}" "${members[@]:1}"
    "$cli" native-pause "${members[@]}"
    "$cli" native-inspect "${members[@]}"
fi
start_backend
make_mapping 2097152
mount_fs
sha256sum -c "$scratch/checksums"
python3 - "$mnt" "$scratch/writer-ready" <<'PY' &
import os, sys, time
from pathlib import Path
with (Path(sys.argv[1]) / 'concurrent').open('wb') as f:
    for i in range(32):
        f.write(bytes([i]) * 4096)
        f.flush(); os.fsync(f.fileno())
        if i == 0: Path(sys.argv[2]).write_text('ready')
        time.sleep(.02)
PY
writer=$!
if test "$rebuild" = rebuild; then
    for ((i=0;i<600;i++)); do
        kill -0 "$writer"
        if test -f "$scratch/writer-ready"; then break; fi
        sleep .1
    done
    test -f "$scratch/writer-ready"
    kill -USR2 "$pid"
fi
dmsetup suspend "$name"
printf '0 4194304 linear %s 0\n' "$device" | dmsetup reload "$name"
dmsetup resume "$name"
if test "$filesystem" = btrfs; then btrfs filesystem resize max "$mnt"; else "$grow_xfs" -r "$mnt"; fi
wait "$writer"; writer=
if test "$rebuild" = rebuild; then
    for ((i=0;i<6000;i++)); do
        kill -0 "$pid"
        if grep -q 'native member rebuild completed' "$scratch/daemon.log"; then break; fi
        sleep .1
    done
    grep -q 'native member rebuild completed' "$scratch/daemon.log"
fi
sha256sum -c "$scratch/checksums"
python3 - "$mnt" <<'PY'
import sys
from pathlib import Path
assert (Path(sys.argv[1]) / 'concurrent').read_bytes() == b''.join(bytes([i]) * 4096 for i in range(32))
PY
sha256sum "$mnt/concurrent" >> "$scratch/checksums"
umount "$mnt"
mount_fs
sha256sum -c "$scratch/checksums"
umount "$mnt"
dmsetup remove "$name"
kill -TERM "$pid"; wait "$pid"; pid=
"$cli" native-scrub "${members[@]}"
echo "PASS: $filesystem on persistent native $layout; killed-daemon reopen, remount, concurrent fsync and 1-to-2 GiB dm growth"
if test "$rebuild" = rebuild; then echo "PASS: native $filesystem $layout foreground fsync and dm growth during physical member rebuild"; fi
