#!/bin/bash
# Format only new file members served by this script's own disposable VM exports.
set -euo pipefail
test "$(id -u)" = 0
test -f /etc/taushora-disposable-vm
test "$(cat /sys/class/dmi/id/sys_vendor)" = QEMU
cli=$(realpath "${1:?CLI binary}")
daemon=$(realpath "${2:?ublk binary}")
fstests=$(realpath "${3:?built fstests checkout}")
profile=${4:?btrfs, btrfs-single, xfs, or ext4}
fs=$profile
metadata_options=()
layout=${5:?mirror or raid5}
test -x "$fstests/check"
case "$layout" in
    mirror) width=2; zone_mib=64 ;;
    raid5) width=3; zone_mib=32 ;;
    *) exit 2 ;;
esac
case "$fs" in
    # Both kernel profiles use the same 4 GiB Btrfs device (64 exported zones).
    btrfs) zones=64; mode=(--native data) ;;
    btrfs-single) fs=btrfs; zones=16; metadata_options=(-m single); mode=(--native data) ;;
    xfs)   zones=38; mode=(--xfs data metadata) ;;
    ext4)  zones=8;  mode=(--block data) ;;
    *) exit 2 ;;
esac
modprobe ublk_drv
for n in 28 29; do test ! -e "/dev/ublkb$n"; test ! -e "/dev/ublkc$n"; done
scratch=$(mktemp -d /var/tmp/taushora-fstests.XXXXXXXX)
mnt=$scratch/mount
mkdir "$mnt"
pid=
cleanup() {
    local status=$?
    trap - EXIT
    if mountpoint -q "$mnt"; then umount "$mnt" || exit 1; fi
    if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
        kill -TERM "$pid"
        wait "$pid" || status=1
    fi
    if [ "$status" = 0 ]; then rm -r "$scratch"
    else echo "Retained failed fstests fixture $scratch" >&2; fi
    exit "$status"
}
trap cleanup EXIT

members=()
for ((i=0; i<width; i++)); do
    members+=("$scratch/member-$i")
    "$cli" native-member-create "${members[-1]}" "$zone_mib" "$((zones + 2))"
done
"$cli" native-array-create-paged "$layout" fsqa "$zones" "${members[@]}"
if [ "$fs" = xfs ]; then
    "$cli" native-volume-create data 16 "${members[@]}"
    "$cli" native-volume-create metadata 22 "${members[@]}"
    "$cli" block-create-checkpointed metadata 131072 "${members[@]}"
else
    "$cli" native-volume-create data "$zones" "${members[@]}"
    if [ "$fs" = ext4 ]; then "$cli" block-create-checkpointed data 16384 "${members[@]}"; fi
fi

"$daemon" --disposable-vm 28 "${mode[@]}" "${members[@]}" > "$scratch/daemon.log" 2>&1 &
pid=$!
ready="persistent native file members; pid=$pid"
if [ "$fs" = xfs ]; then ready="paired native/block exports ready; pid=$pid"; fi
for ((i=0; i<1800; i++)); do
    kill -0 "$pid"
    if grep -Fq "$ready" "$scratch/daemon.log"; then break; fi
    sleep .1
done
grep -Fq "$ready" "$scratch/daemon.log"
device=/dev/ublkb28
test -b "$device"
testpath=$PATH
case "$fs" in
    ext4) mkfs.ext4 -F -b 4096 -E nodiscard "$device" ;;
    btrfs) mkfs.btrfs -f -O zoned "${metadata_options[@]}" "$device" ;;
    xfs)
        rtdev=$device
        device=/dev/ublkb29
        test -b "$device"
        xfsp=${XFSPROGS_ROOT:-/home/lab/xfsprogs-6.15.0}
        testpath="$xfsp/mkfs:$xfsp/repair:$xfsp/db:$xfsp/logprint:$xfsp/io:$PATH"
        "$xfsp/mkfs/mkfs.xfs" -f -r "rtdev=$rtdev,zoned=1" "$device"
        ;;
esac
# Supply a private config and no scratch device. All selected tests use TEST_DEV.
{
    printf 'export FSTYP=%q TEST_DEV=%q TEST_DIR=%q RESULT_BASE=%q\n' "$fs" "$device" "$mnt" "$scratch/results"
    if [ "$fs" = xfs ]; then printf 'export USE_EXTERNAL=yes TEST_RTDEV=%q\n' "$rtdev"; fi
} > "$scratch/local.config"
cd "$fstests"
tests=(generic/002 generic/023 generic/024 generic/080)
env -i PATH="$testpath" HOME=/root LC_ALL=C HOST_OPTIONS="$scratch/local.config" \
    ./check "${tests[@]}" 2>&1 | tee "$scratch/run.log"
# check can exit successfully when a test is skipped.
grep -Fxq "Passed all ${#tests[@]} tests" "$scratch/run.log"
if grep -q '^Not run:' "$scratch/run.log"; then exit 1; fi
echo "PASS fstests $profile $layout: ${tests[*]}"
