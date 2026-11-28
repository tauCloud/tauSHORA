#!/bin/bash
# Fresh file members in a marked disposable QEMU VM. Paired pool data/metadata.
set -euo pipefail
test "$(id -u)" = 0
test -f /etc/taushora-disposable-vm
test "$(cat /sys/class/dmi/id/sys_vendor)" = QEMU
cli=$(realpath "${1:?CLI binary}")
daemon=$(realpath "${2:?ublk binary}")
layout=${3:?mirror, raid5 or raid6}
mkfs_xfs=${4:-/home/lab/xfsprogs-6.15.0/mkfs/mkfs.xfs}
grow_xfs=${5:-/home/lab/xfsprogs-6.15.0/growfs/xfs_growfs}
test -x "$mkfs_xfs"; test -x "$grow_xfs"
case "$layout" in mirror) width=2; zone_mib=64;; raid5) width=3; zone_mib=32;; raid6) width=4; zone_mib=32;; *) exit 1;; esac
modprobe ublk_drv
data=/dev/ublkb28
metadata=/dev/ublkb29
test ! -e "$data"; test ! -e "$metadata"
scratch=$(mktemp -d /var/tmp/taushora-pool-xfs.XXXXXX)
mnt=$scratch/mount
mkdir "$mnt"
pid=; writer=
first=(); second=()
cleanup() {
    local status=$?
    set +e
    if test -n "$writer"; then kill "$writer" 2>/dev/null; wait "$writer" 2>/dev/null; fi
    if mountpoint -q "$mnt"; then umount "$mnt" || { echo "Retained mounted experiment: $scratch"; return; }; fi
    if test -n "$pid"; then kill -TERM "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; fi
    if test "$status" != 0; then cat "$scratch/daemon.log"; fi
    rm -f "${first[@]}" "${second[@]}" "$scratch/daemon.log" "$scratch/before.json" "$scratch/after.json" "$scratch/checksums" "$scratch/writer-ready"
    rmdir "$mnt" "$scratch"
}
trap cleanup EXIT
for ((i=0;i<width;i++)); do
    first+=("$scratch/a-$i"); second+=("$scratch/b-$i")
    "$cli" native-member-create "${first[-1]}" "$zone_mib" 50
    "$cli" native-member-create "${second[-1]}" "$zone_mib" 50
done
"$cli" native-array-create "$layout" first 48 "${first[@]}"
"$cli" native-array-create "$layout" second 48 "${second[@]}"
"$cli" pool-create filesystem "${first[@]}"
"$cli" pool-volume-create metadata 22 "${first[@]}"
"$cli" pool-block-create metadata 131072 "${first[@]}"
"$cli" pool-volume-create data 16 "${first[@]}"
"$cli" pool-inspect "${first[@]}" > "$scratch/before.json"
args=("${first[@]}")
start_backend() {
    local sectors=$1
    "$daemon" --disposable-vm 28 --pool-xfs data metadata "${args[@]}" >> "$scratch/daemon.log" 2>&1 &
    pid=$!
    for ((i=0;i<6000;i++)); do
        kill -0 "$pid"
        if test -b "$data" && test -b "$metadata" &&
            test "$(blockdev --getsz "$data" 2>/dev/null || true)" = "$sectors" &&
            test "$(blockdev --getsz "$metadata" 2>/dev/null || true)" = 1048576 &&
            grep -q "paired native/block exports ready; pid=$pid$" "$scratch/daemon.log"; then return; fi
        sleep .1
    done
    echo 'Pool XFS export readiness timed out'; return 1
}
wait_absent() {
    for ((i=0;i<300;i++)); do if test ! -e "$data" && test ! -e "$metadata"; then return; fi; sleep .1; done
    echo 'Pool XFS exports remained'; return 1
}
stop_backend() { kill -TERM "$pid"; wait "$pid"; pid=; wait_absent; }
mount_fs() { mount -t xfs -o "rtdev=$data" "$metadata" "$mnt"; }
start_backend 2097152
uname -a
"$mkfs_xfs" -f -r "rtdev=$data,zoned=1" "$metadata"
mount_fs
python3 - "$mnt" <<'PY'
import os, sys
from pathlib import Path
root=Path(sys.argv[1])
with (root/'preserved').open('wb') as f:
    f.write(bytes(range(256))*4096); f.flush(); os.fsync(f.fileno())
for i in range(24):
    with (root/f'metadata-{i}').open('wb') as f:
        f.write(bytes([i])*4096); f.flush(); os.fsync(f.fileno())
fd=os.open(root,os.O_RDONLY|os.O_DIRECTORY); os.fsync(fd); os.close(fd)
PY
sha256sum "$mnt/preserved" "$mnt"/metadata-* > "$scratch/checksums"
umount "$mnt"; stop_backend
"$cli" pool-add-group "${first[@]}" --new "${second[@]}"
args=("${first[@]}" --group "${second[@]}")
"$cli" pool-grow-volume data 16 "${args[@]}"
"$cli" pool-inspect "${args[@]}" > "$scratch/after.json"
python3 - "$scratch/before.json" "$scratch/after.json" <<'PY'
import json,sys
before,after=[{v['name']:v for v in json.load(open(p))['volumes']} for p in sys.argv[1:]]
assert before['metadata']==after['metadata']
a,b=before['data'],after['data']
assert a['uuid']==b['uuid'] and a['extents']==b['extents'][:16]
assert len(b['extents'])==32 and all(e['group']==1 for e in b['extents'][16:])
PY
start_backend 4194304
mount_fs
sha256sum -c "$scratch/checksums"
python3 - "$mnt" "$scratch/writer-ready" <<'PY' &
import os,sys,time
from pathlib import Path
with (Path(sys.argv[1])/'concurrent').open('wb') as f:
    for i in range(32):
        f.write(bytes([i])*4096); f.flush(); os.fsync(f.fileno())
        if not i: Path(sys.argv[2]).write_text('ready')
        time.sleep(.1)
PY
writer=$!
for ((i=0;i<6000;i++)); do kill -0 "$writer"; if test -f "$scratch/writer-ready"; then break; fi; sleep .1; done
test -f "$scratch/writer-ready"
"$grow_xfs" -r "$mnt"
wait "$writer"; writer=
python3 - "$mnt" <<'PY'
import hashlib,os,random,sys
from pathlib import Path
root=Path(sys.argv[1]); assert (root/'concurrent').read_bytes()==b''.join(bytes([i])*4096 for i in range(32))
chunk=random.Random(83271).randbytes(1024*1024); expected=hashlib.sha256()
with (root/'expanded').open('wb') as f:
    for i in range(1025):
        f.write(chunk); expected.update(chunk)
        if i%128==0: print(f'expanded payload: {i+1} MiB',flush=True)
    f.flush(); os.fsync(f.fileno())
print(f'expanded payload sha256: {expected.hexdigest()}',flush=True)
PY
sha256sum "$mnt/concurrent" "$mnt/expanded" >> "$scratch/checksums"
umount "$mnt"
kill -KILL "$pid"; wait "$pid" 2>/dev/null || true; pid=
wait_absent
start_backend 4194304
mount_fs
sha256sum -c "$scratch/checksums"
umount "$mnt"; stop_backend
"$cli" pool-block-scrub metadata "${args[@]}"
echo "PASS: XFS pool $layout; protected paired metadata/realtime exports, stable actual 1-to-2 GiB growth onto a new group, online filesystem resize, 1025 MiB payload beyond original capacity, SIGKILL re-export and complete hashes, strict pool/block scrub"
