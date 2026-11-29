#!/bin/bash
set -euo pipefail
[[ $(id -u) == 0 && -f /etc/taushora-disposable-vm && $(cat /sys/class/dmi/id/sys_vendor) == QEMU ]]
cli=$(realpath "${1:?CLI binary}")
daemon=$(realpath "${2:?ublk binary}")
modprobe ublk_drv
[[ ! -e /dev/ublkc26 && ! -e /dev/ublkb26 ]]
td=$(mktemp -d /var/tmp/packed-recovery.XXXXXXXX)
cd "$td"
members=()
for i in 0 1 2 3; do
    members+=("$td/member$i")
    "$cli" native-member-create "${members[-1]}" 8 16 64
done
"$cli" native-array-create-rotating raid5 lab 12 "${members[@]}"
"$cli" pool-create lab "${members[@]}"
"$cli" pool-volume-create block 6 "${members[@]}"
"$cli" pool-block-create-packed block 8192 "${members[@]}"
mkdir mount
p=
finish() {
    local rc=$?
    if mountpoint -q mount; then umount mount; fi
    if [[ -n $p ]]; then kill -TERM "$p" || true; wait "$p" || true; fi
    if ((rc == 0)); then cd /; rm -r -- "$td"; else echo "Retained $td"; fi
}
trap finish EXIT
start() {
    "$daemon" --disposable-vm 26 --pool-block block "${members[@]}" > daemon.log 2>&1 &
    p=$!
    for ((i=0;i<300;i++)); do
        kill -0 "$p" || { cat daemon.log; return 1; }
        if [[ -b /dev/ublkb26 ]] && grep -q "pid=$p" daemon.log; then return; fi
        sleep .1
    done
    return 1
}
start
uname -r
cat /sys/class/block/ublkb26/queue/max_hw_sectors_kb
mkfs.ext4 -q -F -m0 -E nodiscard,lazy_itable_init=0,lazy_journal_init=0 /dev/ublkb26
mount /dev/ublkb26 mount
dd if=/dev/urandom of=expected bs=1M count=11 status=none
# Make the directory entry and allocated extents durable before the writes under test.
dd if=/dev/zero of=mount/payload bs=1M count=11 oflag=direct conv=fsync status=none
sync -f mount
dd if=expected of=mount/payload bs=1M oflag=direct conv=notrunc,fsync status=none
dd if=/dev/urandom of=patch bs=4K count=1 status=none
dd if=patch of=expected bs=4K seek=43 conv=notrunc status=none
dd if=patch of=mount/payload bs=4K seek=43 oflag=direct,dsync conv=notrunc status=none
kill -KILL "$p"
wait "$p" || true
p=
umount mount
for ((i=0;i<300;i++)); do
    [[ -e /dev/ublkc26 ]] || break
    if [[ ! -e /dev/ublkb26 ]]; then "$daemon" --disposable-vm 26 --delete-dead 2>/dev/null || true; fi
    sleep .1
done
[[ ! -e /dev/ublkc26 ]]
start
mount -o ro,noload /dev/ublkb26 mount
cmp expected mount/payload
sha256sum expected mount/payload
echo 'PASS packed RAID5 ext4 direct writes, fsync, 4K dsync overwrite and abrupt daemon restart'
