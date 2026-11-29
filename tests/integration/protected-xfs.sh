#!/bin/bash
# New regular-file members only; both XFS devices use the same protected array.
set -euo pipefail
test "$(id -u)" = 0
test -f /etc/taushora-disposable-vm
test "$(cat /sys/class/dmi/id/sys_vendor)" = QEMU
cli=$(realpath "${1:?CLI binary}")
daemon=$(realpath "${2:?ublk binary}")
layout=${3:?mirror, raid5 or raid6}
mkfs_xfs=${4:-/home/lab/xfsprogs-6.15.0/mkfs/mkfs.xfs}
grow_xfs=${5:-/home/lab/xfsprogs-6.15.0/growfs/xfs_growfs}
maintenance=${6:-rebuild}
case "$maintenance" in rebuild|scrub|rebalance) ;; *) exit 1;; esac
completion='native member rebuild completed'
if test "$maintenance" != rebuild; then completion='native maintenance completed'; fi
test -x "$mkfs_xfs"; test -x "$grow_xfs"
case "$layout" in mirror) width=2; zone_mib=64; tolerance=1;; raid5) width=3; zone_mib=32; tolerance=1;; raid6) width=4; zone_mib=32; tolerance=2;; *) exit 1;; esac
modprobe ublk_drv
data=/dev/ublkb28
metadata=/dev/ublkb29
name=taushora-protected-xfs
test ! -e "$data"; test ! -e "$metadata"; test ! -e /dev/mapper/$name
scratch=$(mktemp -d /var/tmp/taushora-protected-xfs.XXXXXX)
mnt=$scratch/mount
mkdir "$mnt"
pid=; occupant=; writer=; retired=
members=()
cleanup() {
    local status=$?
    set +e
    if test -e /dev/mapper/$name; then dmsetup clear "$name" 2>/dev/null; dmsetup resume "$name" 2>/dev/null; fi
    if test -n "$writer"; then kill "$writer" 2>/dev/null; wait "$writer" 2>/dev/null; fi
    if mountpoint -q "$mnt"; then umount "$mnt" || { echo "Retained mounted experiment: $scratch"; return; }; fi
    if test -e /dev/mapper/$name; then dmsetup remove "$name" || { echo "Retained active mapping: $scratch"; return; }; fi
    if test -n "$pid"; then kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; fi
    if test -n "$occupant"; then kill "$occupant" 2>/dev/null; wait "$occupant" 2>/dev/null; fi
    if test "$status" != 0; then cat "$scratch/daemon.log" "$scratch/rollback.log" 2>/dev/null; fi
    rm -f "${members[@]}" "$scratch/daemon.log" "$scratch/occupant.log" "$scratch/rollback.log" "$scratch/checksums" "$scratch/writer-ready"
    if test -n "$retired"; then rm -f "$retired"; fi
    rmdir "$mnt" "$scratch"
}
trap cleanup EXIT
for ((i=0;i<width;i++)); do
    members+=("$scratch/member-$i")
    "$cli" native-member-create "${members[-1]}" "$zone_mib" 56
done
"$cli" native-array-create "$layout" protected-xfs 54 "${members[@]}"
"$cli" native-volume-create data 32 "${members[@]}"
"$cli" native-volume-create metadata 22 "${members[@]}"
"$cli" block-create metadata 131072 "${members[@]}"
wait_absent() {
    for ((i=0;i<200;i++)); do
        if test ! -e "$data" && test ! -e "$metadata"; then return; fi
        sleep .1
    done
    echo 'Exports did not disappear'; return 1
}
start_backend() {
    local mode=$1; shift
    "$daemon" --disposable-vm 28 "$mode" data metadata "$@" >> "$scratch/daemon.log" 2>&1 &
    pid=$!
    for ((i=0;i<6000;i++)); do
        kill -0 "$pid"
        if test -b "$data" && test -b "$metadata" &&
            test "$(blockdev --getsz "$data" 2>/dev/null || true)" = 4194304 &&
            test "$(blockdev --getsz "$metadata" 2>/dev/null || true)" = 1048576 &&
            grep -q "paired native/block exports ready; pid=$pid$" "$scratch/daemon.log"; then return; fi
        sleep .1
    done
    echo 'Protected XFS export readiness timed out'; return 1
}
make_mapping() { printf '0 %s linear %s 0\n' "$1" "$data" | dmsetup create "$name"; }
mount_fs() { mount -t xfs -o "${1:-rw},rtdev=/dev/mapper/$name" "$metadata" "$mnt"; }
stop_backend() {
    kill -TERM "$pid"; wait "$pid"; pid=
    wait_absent
}

# If the second ID is occupied, startup must remove only its first new device.
"$daemon" --disposable-vm 29 > "$scratch/occupant.log" 2>&1 &
occupant=$!
for ((i=0;i<300;i++)); do
    kill -0 "$occupant"
    if test -b "$metadata" && grep -q "pid=$occupant$" "$scratch/occupant.log"; then break; fi
    sleep .1
done
test -b "$metadata"
python3 - "$metadata" <<'PY'
import os, sys
fd = os.open(sys.argv[1], os.O_RDWR)
assert os.pwrite(fd, bytes([167]) * 512, 0) == 512
os.fsync(fd); os.close(fd)
PY
if timeout -k 2 60 "$daemon" --disposable-vm 28 --xfs data metadata "${members[@]}" > "$scratch/rollback.log" 2>&1; then
    echo 'Paired startup unexpectedly displaced the occupied device'; exit 1
fi
grep -q 'add device failed' "$scratch/rollback.log"
for ((i=0;i<200;i++)); do if test ! -e "$data"; then break; fi; sleep .1; done
test ! -e "$data"; test -b "$metadata"; kill -0 "$occupant"
python3 - "$metadata" <<'PY'
import os, sys
fd = os.open(sys.argv[1], os.O_RDONLY)
assert os.pread(fd, 512, 0) == bytes([167]) * 512
os.close(fd)
PY
kill -TERM "$occupant"; wait "$occupant"; occupant=
wait_absent
echo 'PASS: partial paired startup rolls back its own device and preserves the occupied device'

start_backend --xfs "${members[@]}"
uname -a
test "$(blockdev --getro "$data")" = 0; test "$(blockdev --getro "$metadata")" = 0
make_mapping 2097152
"$mkfs_xfs" -f -r rtdev=/dev/mapper/$name,zoned=1 "$metadata"
mount_fs
python3 - "$mnt" <<'PY'
import os, sys
from pathlib import Path
root = Path(sys.argv[1])
with (root / 'preserved').open('wb') as f:
    f.write(bytes(range(256)) * 4096); f.flush(); os.fsync(f.fileno())
for i in range(24):
    with (root / f'metadata-{i}').open('wb') as f:
        f.write(bytes([i]) * 4096); f.flush(); os.fsync(f.fileno())
fd = os.open(root, os.O_RDONLY | os.O_DIRECTORY); os.fsync(fd); os.close(fd)
PY
sha256sum "$mnt/preserved" "$mnt"/metadata-* > "$scratch/checksums"
umount "$mnt"; dmsetup remove "$name"
kill -KILL "$pid"; wait "$pid" 2>/dev/null || true; pid=
wait_absent

# Remove the original member from assembly before copying starts. Mounting now
# needs both XFS metadata and realtime data reconstructed from the survivors.
if test "$maintenance" = rebuild; then
    retired=${members[0]}; members[0]=$scratch/replacement
    "$cli" native-member-create "${members[0]}" "$zone_mib" 56
    "$cli" native-replace 0 "${members[0]}" "${members[@]:1}"
    "$cli" native-pause "${members[@]}"
else
    "$cli" native-job-start "$maintenance" "${members[@]}"
    "$cli" native-job-pause "${members[@]}"
fi
start_backend --xfs "${members[@]}"
make_mapping 2097152
mount_fs
sha256sum -c "$scratch/checksums"
python3 - "$mnt" "$scratch/writer-ready" <<'PY' &
import os, sys, time
from pathlib import Path
root = Path(sys.argv[1])
with (root / 'concurrent').open('wb') as f:
    for i in range(32):
        f.write(bytes([i + 31]) * 4096); f.flush(); os.fsync(f.fileno())
        if i == 0: Path(sys.argv[2]).write_text('ready')
        time.sleep(.02)
PY
writer=$!
for ((i=0;i<6000;i++)); do
    kill -0 "$writer"
    if test -f "$scratch/writer-ready"; then break; fi
    sleep .1
done
test -f "$scratch/writer-ready"
kill -USR2 "$pid"
dmsetup suspend "$name"
printf '0 4194304 linear %s 0\n' "$data" | dmsetup reload "$name"
dmsetup resume "$name"
"$grow_xfs" -r "$mnt"
wait "$writer"; writer=
for ((i=0;i<12000;i++)); do
    kill -0 "$pid"
    if grep -q "$completion" "$scratch/daemon.log"; then break; fi
    sleep .1
done
grep -q "$completion" "$scratch/daemon.log"
sha256sum -c "$scratch/checksums"
python3 - "$mnt" <<'PY'
import sys
from pathlib import Path
assert (Path(sys.argv[1]) / 'concurrent').read_bytes() == b''.join(bytes([i + 31]) * 4096 for i in range(32))
PY
sha256sum "$mnt/concurrent" >> "$scratch/checksums"
umount "$mnt"; dmsetup remove "$name"; stop_backend

# One maximal-loss set per layout, retaining the rebuilt member. No writes or
# journal replay are authorized on a degraded read-only assembly.
survivors=("${members[@]:0:width-tolerance}")
start_backend --xfs-read-only "${survivors[@]}"
test "$(blockdev --getro "$data")" = 1; test "$(blockdev --getro "$metadata")" = 1
make_mapping 4194304
mount_fs ro,norecovery
sha256sum -c "$scratch/checksums"
umount "$mnt"; dmsetup remove "$name"; stop_backend
"$cli" native-scrub "${members[@]}"
"$cli" block-scrub metadata "${members[@]}"
echo "PASS: protected native XFS $layout; both devices on the array, killed-daemon recovery, $maintenance under fsync, 1-to-2 GiB growth, and $tolerance-member-loss read-only mount"
