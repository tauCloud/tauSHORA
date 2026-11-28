#!/bin/bash
# Conventional filesystem acceptance on new persistent emulated SMR members.
set -euo pipefail
test "$(id -u)" = 0
test -f /etc/taushora-disposable-vm
test "$(cat /sys/class/dmi/id/sys_vendor)" = QEMU
cli=$(realpath "${1:?CLI binary}")
daemon=$(realpath "${2:?ublk binary}")
filesystem=${3:?ext4 or xfs}
layout=${4:?mirror, raid5 or raid6}
rebuild=${5:-}
test -z "$rebuild" || test "$rebuild" = rebuild
case "$filesystem" in ext4) blocks=16384; logical_zones=12;; xfs) blocks=131072; logical_zones=40;; *) exit 1;; esac
case "$layout" in mirror) width=2; zone_mib=32;; raid5) width=3; zone_mib=16;; raid6) width=4; zone_mib=16;; *) exit 1;; esac
native_create=native-array-create
if test "${TAUSHORA_PAGED_CHECKSUMS:-0}" = 1; then native_create=native-array-create-paged; fi
modprobe ublk_drv
device=/dev/ublkb29
test ! -e "$device"
scratch=$(mktemp -d /var/tmp/taushora-block-fs.XXXXXX)
mnt=$scratch/mount
mkdir "$mnt"
pid=
writer=
retired=
members=()
cleanup() {
    local status=$?
    set +e
    if test -n "$writer"; then kill "$writer" 2>/dev/null; wait "$writer" 2>/dev/null; fi
    if mountpoint -q "$mnt"; then umount "$mnt" || { echo "Cleanup retained mounted experiment: $scratch"; return; }; fi
    if test -n "$pid"; then kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; fi
    if test "$status" != 0; then cat "$scratch/daemon.log"; fi
    rm -f "${members[@]}" "$scratch/daemon.log" "$scratch/checksums" "$scratch/writer-ready"
    if test -n "$retired"; then rm -f "$retired"; fi
    rmdir "$mnt" "$scratch"
}
trap cleanup EXIT
for ((i=0;i<width;i++)); do
    members+=("$scratch/member-$i")
    "$cli" native-member-create "${members[-1]}" "$zone_mib" "$((logical_zones + 2))"
done
"$cli" "$native_create" "$layout" block-fs "$logical_zones" "${members[@]}"
"$cli" native-volume-create filesystem "$logical_zones" "${members[@]}"
map_command=block-create
if test "${TAUSHORA_PAGED_MAP:-0}" = 1; then map_command=block-create-paged; fi
if test "${TAUSHORA_CHECKPOINTED_RECOVERY:-0}" = 1; then map_command=block-create-checkpointed; fi
"$cli" "$map_command" filesystem "$blocks" "${members[@]}"
start_backend() {
    "$daemon" --disposable-vm 29 --block filesystem "${members[@]}" >> "$scratch/daemon.log" 2>&1 &
    pid=$!
    # Reassembly verifies the on-disk log before exposing a device; TCG can be slow.
    for ((i=0;i<1800;i++)); do
        kill -0 "$pid"
        if test -b "$device" && test "$(blockdev --getsz "$device" 2>/dev/null || true)" = "$((blocks * 8))" &&
            grep -q "pid=$pid$" "$scratch/daemon.log"; then return; fi
        sleep .1
    done
    echo 'Conventional export readiness timed out'; return 1
}
start_backend
uname -a
test "$(blockdev --getss "$device")" = 4096
test "$(cat /sys/block/ublkb29/queue/zoned)" = none
if test "$filesystem" = ext4; then
    mkfs.ext4 -F -b 4096 -E nodiscard,lazy_itable_init=0,lazy_journal_init=0 "$device"
else
    mkfs.xfs -f -K "$device"
fi
mount "$device" "$mnt"
python3 - "$mnt" <<'PY'
import os, sys
from pathlib import Path
root = Path(sys.argv[1])
with (root / 'preserved').open('w+b') as f:
    f.write(bytes(range(256)) * 4096)
    f.flush(); os.fsync(f.fileno())
    for i in range(16):
        f.seek((i * 13 % 256) * 4096)
        f.write(bytes([i + 53]) * 4096)
        f.flush(); os.fsync(f.fileno())
with (root / 'discarded').open('wb') as f:
    f.write(b'x' * (1024 * 1024)); f.flush(); os.fsync(f.fileno())
(root / 'discarded').unlink()
fd = os.open(root, os.O_DIRECTORY); os.fsync(fd); os.close(fd)
PY
sha256sum "$mnt/preserved" > "$scratch/checksums"
fstrim -v "$mnt"
umount "$mnt"
kill -KILL "$pid"; wait "$pid" 2>/dev/null || true; pid=
for ((i=0;i<100;i++)); do if test ! -e "$device"; then break; fi; sleep .1; done
test ! -e "$device"
if test "$rebuild" = rebuild; then
    retired=${members[0]}
    members[0]=$scratch/replacement
    "$cli" native-member-create "${members[0]}" "$zone_mib" "$((logical_zones + 2))"
    "$cli" native-replace 0 "${members[0]}" "${members[@]:1}"
    "$cli" native-pause "${members[@]}"
    "$cli" native-inspect "${members[@]}"
fi
start_backend
mount "$device" "$mnt"
sha256sum -c "$scratch/checksums"
test ! -e "$mnt/discarded"
if test "$rebuild" = rebuild; then
    python3 - "$mnt" "$scratch/writer-ready" <<'PY' &
import os, sys, time
from pathlib import Path
with (Path(sys.argv[1]) / 'during-rebuild').open('w+b') as f:
    f.write(bytes(16 * 4096)); f.flush(); os.fsync(f.fileno())
    Path(sys.argv[2]).write_text('ready')
    for i in range(128):
        f.seek((i % 16) * 4096); f.write(bytes([i + 7]) * 4096)
        f.flush(); os.fsync(f.fileno()); time.sleep(.02)
PY
    writer=$!
    for ((i=0;i<600;i++)); do
        kill -0 "$writer"
        if test -f "$scratch/writer-ready"; then break; fi
        sleep .1
    done
    test -f "$scratch/writer-ready"
    kill -USR2 "$pid"
    wait "$writer"; writer=
    for ((i=0;i<6000;i++)); do
        kill -0 "$pid"
        if grep -q 'native member rebuild completed' "$scratch/daemon.log"; then break; fi
        sleep .1
    done
    grep -q 'native member rebuild completed' "$scratch/daemon.log"
    python3 - "$mnt" <<'PY'
import sys
from pathlib import Path
assert (Path(sys.argv[1]) / 'during-rebuild').read_bytes() == b''.join(bytes([119 + i]) * 4096 for i in range(16))
PY
    sha256sum "$mnt/during-rebuild" >> "$scratch/checksums"
    sha256sum -c "$scratch/checksums"
fi
umount "$mnt"
if test "$filesystem" = ext4; then e2fsck -fn "$device"; else xfs_repair -n "$device"; fi
kill -TERM "$pid"; wait "$pid"; pid=
"$cli" block-gc filesystem "${members[@]}"
"$cli" block-scrub filesystem "${members[@]}"
start_backend
mount "$device" "$mnt"
sha256sum -c "$scratch/checksums"
umount "$mnt"
kill -TERM "$pid"; wait "$pid"; pid=
echo "PASS: conventional $filesystem on persistent $layout; random overwrite/fsync, trim, daemon-death recovery, fsck and physical GC"
if test "$rebuild" = rebuild; then echo "PASS: $filesystem $layout foreground fsync during native physical member rebuild"; fi
