#!/bin/bash
# Ordinary filesystems on translated pool volumes; new disposable file members only.
set -euo pipefail
test "$(id -u)" = 0
test -f /etc/taushora-disposable-vm
test "$(cat /sys/class/dmi/id/sys_vendor)" = QEMU
cli=$(realpath "${1:?CLI binary}")
daemon=$(realpath "${2:?ublk binary}")
filesystem=${3:?ext4 or xfs}
layout=${4:?mirror, raid5 or raid6}
cache_mode=${5:-none}
case "$cache_mode" in none|cache) ;; *) exit 1;; esac
case "$filesystem" in ext4) blocks=16384; logical_zones=12;; xfs) blocks=131072; logical_zones=40;; *) exit 1;; esac
# The legacy native checksum checkpoint and the new paged-map root share a
# bounded checkpoint. Keep headroom for the root while retaining >2x the
# exported 512 MiB capacity for GC; the advertised block volume is unchanged.
if test "$filesystem" = xfs && test "${TAUSHORA_PAGED_MAP:-0}" = 1 && test "${TAUSHORA_PAGED_CHECKSUMS:-0}" != 1; then logical_zones=39; fi
case "$layout" in mirror) width=2; zone_mib=32;; raid5) width=3; zone_mib=16;; raid6) width=4; zone_mib=16;; *) exit 1;; esac
native_create=native-array-create
if test "${TAUSHORA_PAGED_CHECKSUMS:-0}" = 1; then native_create=native-array-create-paged; fi
modprobe ublk_drv
device=/dev/ublkb29
test ! -e "$device"
scratch=$(mktemp -d /var/tmp/taushora-pool-block-fs.XXXXXX)
mnt=$scratch/mount
mkdir "$mnt"
pid=
first=(); second=(); cache_args=()
cleanup() {
    local status=$?
    set +e
    if mountpoint -q "$mnt"; then umount "$mnt" || { echo "Retained mounted experiment: $scratch"; return; }; fi
    if test -n "$pid"; then kill -TERM "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; fi
    if test "$status" != 0; then cat "$scratch/daemon.log"; fi
    rm -f "${first[@]}" "${second[@]}" "$scratch/daemon.log" "$scratch/checksums" "$scratch/cache"
    rmdir "$mnt" "$scratch"
}
trap cleanup EXIT
for ((i=0;i<width;i++)); do
    first+=("$scratch/a-$i"); second+=("$scratch/b-$i")
    "$cli" native-member-create "${first[-1]}" "$zone_mib" "$((logical_zones+6))"
    "$cli" native-member-create "${second[-1]}" "$zone_mib" "$((logical_zones+6))"
done
"$cli" "$native_create" "$layout" first "$((logical_zones+4))" "${first[@]}"
"$cli" "$native_create" "$layout" second "$((logical_zones+4))" "${second[@]}"
"$cli" pool-create block-fs "${first[@]}"
"$cli" pool-add-group "${first[@]}" --new "${second[@]}"
args=("${first[@]}" --group "${second[@]}")
"$cli" pool-volume-create filesystem "$logical_zones" "${args[@]}"
map_command=pool-block-create
if test "${TAUSHORA_PAGED_MAP:-0}" = 1; then map_command=pool-block-create-paged; fi
if test "${TAUSHORA_CHECKPOINTED_RECOVERY:-0}" = 1; then map_command=pool-block-create-checkpointed; fi
"$cli" "$map_command" filesystem "$blocks" "${args[@]}"
if test "$cache_mode" = cache; then
    "$cli" cache-file-create "$scratch/cache" 8
    cache_args=(--cache-file "$scratch/cache")
fi
start_backend() {
    "$daemon" --disposable-vm 29 "${cache_args[@]}" --pool-block filesystem "${args[@]}" >> "$scratch/daemon.log" 2>&1 &
    pid=$!
    for ((i=0;i<1800;i++)); do
        kill -0 "$pid"
        if test -b "$device" && test "$(blockdev --getsz "$device" 2>/dev/null || true)" = "$((blocks*8))" &&
            grep -q "pid=$pid$" "$scratch/daemon.log"; then return; fi
        sleep .1
    done
    echo 'Pool block export readiness timed out'; return 1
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
if test "$cache_mode" = cache; then rm "$scratch/cache"; fi
start_backend
mount "$device" "$mnt"
sha256sum -c "$scratch/checksums"
test ! -e "$mnt/discarded"
umount "$mnt"
if test "$filesystem" = ext4; then e2fsck -fn "$device"; else xfs_repair -n "$device"; fi
kill -TERM "$pid"; wait "$pid"; pid=
"$cli" pool-block-gc filesystem "${args[@]}"
"$cli" pool-block-scrub filesystem "${args[@]}"
start_backend
mount "$device" "$mnt"
sha256sum -c "$scratch/checksums"
umount "$mnt"
kill -TERM "$pid"; wait "$pid"; pid=
echo "PASS: pool conventional $filesystem on $layout; two-group translated storage, random overwrite/fsync, trim, daemon-death recovery, fsck and cross-group GC; cache mode=$cache_mode (cache mode removes the complete external cache before recovery)"
