#!/bin/bash
# Pool growth onto newly enrolled groups, only on designated disposable exports.
set -euo pipefail
test "$(id -u)" = 0
test -f /etc/taushora-disposable-vm
test "$(cat /sys/class/dmi/id/sys_vendor)" = QEMU
case "$(uname -r)" in 6.12.*) ;; *) echo 'Use the qualified baseline kernel for Btrfs'; exit 2;; esac
cli=$(realpath "${1:?CLI binary}")
daemon=$(realpath "${2:?ublk binary}")
layout=${3:?mirror, raid5 or raid6}
case "$layout" in mirror) width=2; zone_mib=64;; raid5) width=3; zone_mib=32;; raid6) width=4; zone_mib=32;; *) exit 1;; esac
modprobe ublk_drv
device=/dev/ublkb28
test ! -e "$device"
scratch=$(mktemp -d /var/tmp/taushora-pool-fs.XXXXXX)
mnt=$scratch/mount
mkdir "$mnt"
pid=
writer=
first=()
second=()
cleanup() {
    local status=$?
    set +e
    if test -n "$writer"; then kill "$writer" 2>/dev/null; wait "$writer" 2>/dev/null; fi
    if mountpoint -q "$mnt"; then umount "$mnt" || { echo "Retained mounted experiment: $scratch"; return; }; fi
    if test -n "$pid"; then kill -TERM "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; fi
    if test "$status" != 0; then cat "$scratch/daemon.log"; fi
    rm -f "${first[@]}" "${second[@]}" "$scratch/daemon.log" "$scratch/before.json" "$scratch/after.json" "$scratch/checksums"
    rmdir "$mnt" "$scratch"
}
trap cleanup EXIT
for ((i=0;i<width;i++)); do
    first+=("$scratch/a-$i"); second+=("$scratch/b-$i")
    "$cli" native-member-create "${first[-1]}" "$zone_mib" 34
    "$cli" native-member-create "${second[-1]}" "$zone_mib" 34
done
"$cli" native-array-create "$layout" first 32 "${first[@]}"
"$cli" native-array-create "$layout" second 32 "${second[@]}"
"$cli" pool-create filesystem "${first[@]}"
"$cli" pool-volume-create data 16 "${first[@]}"
"$cli" pool-inspect "${first[@]}" > "$scratch/before.json"
args=("${first[@]}")
start_backend() {
    local sectors=$1
    "$daemon" --disposable-vm 28 --pool data "${args[@]}" >> "$scratch/daemon.log" 2>&1 &
    pid=$!
    for ((i=0;i<600;i++)); do
        kill -0 "$pid"
        if test -b "$device" && test "$(blockdev --getsz "$device" 2>/dev/null || true)" = "$sectors" &&
            grep -q "pid=$pid$" "$scratch/daemon.log"; then return; fi
        sleep .1
    done
    echo 'Pool export startup timed out'; return 1
}
stop_backend() {
    kill -TERM "$pid"; wait "$pid"; pid=
    test ! -e "$device"
}
start_backend 2097152
uname -a
mkfs.btrfs -f -O zoned "$device"
mount -o compress=no,nodiscard "$device" "$mnt"
python3 - "$mnt" <<'PY'
import os, sys
from pathlib import Path
with (Path(sys.argv[1]) / 'preserved').open('wb') as f:
    f.write(bytes(range(256)) * 4096)
    f.flush(); os.fsync(f.fileno())
PY
sha256sum "$mnt/preserved" > "$scratch/checksums"
umount "$mnt"
stop_backend
# Enrollment/growth is offline today; the later filesystem resize runs online.
"$cli" pool-add-group "${first[@]}" --new "${second[@]}"
args=("${first[@]}" --group "${second[@]}")
"$cli" pool-grow-volume data 16 "${args[@]}"
"$cli" pool-inspect "${args[@]}" > "$scratch/after.json"
python3 - "$scratch/before.json" "$scratch/after.json" <<'PY'
import json, sys
before, after = [json.load(open(p))['volumes'][0] for p in sys.argv[1:]]
assert before['uuid'] == after['uuid']
assert before['extents'] == after['extents'][:16]
assert len(after['extents']) == 32 and all(e['group'] == 1 for e in after['extents'][16:])
PY
start_backend 4194304
test "$(cat /sys/block/ublkb28/queue/nr_zones)" = 32
mount -o compress=no,nodiscard "$device" "$mnt"
sha256sum -c "$scratch/checksums"
python3 - "$mnt" <<'PY' &
import os, sys, time
from pathlib import Path
with (Path(sys.argv[1]) / 'concurrent').open('wb') as f:
    for i in range(32):
        f.write(bytes([i]) * 4096)
        f.flush(); os.fsync(f.fileno())
        time.sleep(.02)
PY
writer=$!
btrfs filesystem resize max "$mnt"
wait "$writer"; writer=
btrfs filesystem show --raw "$mnt"
# Write more than the entire original device size, with compression disabled.
# Merely changing reported capacity or growing within the original group cannot pass.
python3 - "$mnt" <<'PY'
import hashlib, os, random, sys
from pathlib import Path
root = Path(sys.argv[1])
assert (root / 'concurrent').read_bytes() == b''.join(bytes([i]) * 4096 for i in range(32))
chunk = random.Random(83271).randbytes(1024 * 1024)
expected = hashlib.sha256()
with (root / 'expanded').open('wb') as f:
    for i in range(1025):
        f.write(chunk); expected.update(chunk)
        if i % 128 == 0: print(f'expanded payload: {i+1} MiB', flush=True)
    f.flush(); os.fsync(f.fileno())
print(f'expanded payload sha256: {expected.hexdigest()}', flush=True)
(root / 'expected').write_text(expected.hexdigest())
with (root / 'expected').open('rb') as f: os.fsync(f.fileno())
PY
sha256sum "$mnt/concurrent" "$mnt/expanded" "$mnt/expected" >> "$scratch/checksums"
umount "$mnt"
kill -KILL "$pid"; wait "$pid" 2>/dev/null || true; pid=
for ((i=0;i<300;i++)); do if test ! -e "$device"; then break; fi; sleep .1; done
test ! -e "$device"
start_backend 4194304
mount -o compress=no,nodiscard "$device" "$mnt"
sha256sum -c "$scratch/checksums"
umount "$mnt"
stop_backend
"$cli" pool-scrub "${args[@]}"
echo "PASS: Btrfs pool $layout; offline group enrollment, stable 1-to-2 GiB volume growth, online filesystem resize with fsync, 1025 MiB payload beyond original device capacity, SIGKILL re-export and complete payload hashes"
