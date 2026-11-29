#!/bin/bash
# Exercise dm-writecache on a newly created loop slice and file-backed array.
set -euo pipefail
[[ $(id -u) == 0 && -f /etc/taushora-disposable-vm && $(cat /sys/class/dmi/id/sys_vendor) == QEMU ]]
cli=$(realpath "${1:?CLI binary}")
daemon=$(realpath "${2:?ublk binary}")
table=$(realpath "${3:?writecache-table.py}")
modprobe ublk_drv
origin=/dev/ublkb27
[[ ! -e $origin && ! -e /dev/ublkc27 ]]
td=$(mktemp -d /var/tmp/tau-writeback.XXXXXXXX)
cd "$td"
mkdir mount
target=tau-writeback-$$
members=()
for i in 0 1 2 3; do
    members+=("$td/member$i")
    "$cli" native-member-create "${members[-1]}" 8 48 64
done
"$cli" native-array-create-rotating raid5 lab 45 "${members[@]}"
"$cli" pool-create lab "${members[@]}"
"$cli" pool-volume-create block 36 "${members[@]}"
"$cli" pool-block-create-packed block 98304 "${members[@]}"
"$daemon" --disposable-vm 27 --pool-block block "${members[@]}" >daemon.log 2>&1 &
pid=$!
cache=
clean() {
    umount mount
    dmsetup message "$target" 0 flush_on_suspend
    dmsetup reload "$target" --table "0 $(blockdev --getsz "$origin") linear $origin 0"
    dmsetup suspend "$target"
    read -r _ _ kind err total free writing _ < <(dmsetup status "$target")
    [[ $kind == writecache && $err == 0 && $total == "$free" && $writing == 0 ]]
    dmsetup resume "$target"
    dmsetup remove "$target"
    losetup -d "$cache"
    cache=
}
finish() {
    local rc=$?
    if ((rc)); then echo "Retained test fixture and log in $td" >&2; cat daemon.log >&2; return; fi
    kill -TERM "$pid"; wait "$pid"
    cd /
    rm -r -- "$td"
}
trap finish EXIT
for ((i=0;i<500;i++)); do
    kill -0 "$pid"
    if [[ -b $origin ]] && grep -q "pid=$pid" daemon.log; then break; fi
    sleep .1
done
[[ -b $origin ]]
dd if=/dev/urandom of=expected bs=1M count=12 status=none
for fs in ext4 xfs btrfs; do
    for profile in legacy window early; do
        case $fs in
            ext4) mkfs.ext4 -Fq -E nodiscard,lazy_itable_init=0,lazy_journal_init=0 "$origin" ;;
            xfs) mkfs.xfs -f -K "$origin" >/dev/null ;;
            btrfs) mkfs.btrfs -f -K -d single -m single "$origin" >/dev/null ;;
        esac
        truncate -s 8M "cache-$fs-$profile"
        cache=$(losetup --find --show --sector-size 4096 "cache-$fs-$profile")
        config=$(python3 "$table" "$origin" "$cache" --profile "$profile")
        dmsetup create "$target" --table "$config"
        udevadm settle
        mount "/dev/mapper/$target" mount
        dd if=expected of=mount/payload bs=1M oflag=direct conv=fsync status=none
        dd if=expected of=mount/payload bs=4K skip=47 seek=43 count=1 oflag=direct,dsync conv=notrunc status=none
        clean
        opts=ro
        if [[ $fs == btrfs ]]; then opts=ro,rescue=nologreplay,nodiscard; fi
        mount -t "$fs" -o "$opts" "$origin" mount
        cp expected oracle
        dd if=expected of=oracle bs=4K skip=47 seek=43 count=1 conv=notrunc status=none
        cmp oracle mount/payload
        umount mount
        echo "PASS $fs/$profile drained to origin using $config"
    done
done
