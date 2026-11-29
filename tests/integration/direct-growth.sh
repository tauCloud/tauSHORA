#!/bin/bash
# Exit 2 means capacity changed without zoned revalidation: not qualified.
set -euo pipefail
test "$(id -u)" = 0
test -f /etc/taushora-disposable-vm
test "$(cat /sys/class/dmi/id/sys_vendor)" = QEMU
id=${1:?Pass a disposable device ID (22..31)}
pid=${2:?Pass its lab daemon PID}
[[ "$id" =~ ^(2[2-9]|3[01])$ && "$pid" =~ ^[0-9]+$ ]]
command=$(tr '\0' ' ' < /proc/"$pid"/cmdline)
[[ "$command" == *"--disposable-vm $id --probe-grow " ]]
device=/dev/ublkb$id
test "$(blockdev --getsz "$device")" = 2097152
test "$(cat /sys/class/block/ublkb"$id"/queue/zoned)" = host-managed
if findmnt -rn -S "$device" | read -r _; then exit 1; fi
scratch=$(mktemp /var/tmp/taushora-direct.XXXXXX)
trap 'rm -f "$scratch"' EXIT
python3 - "$scratch" <<'PY'
import sys
with open(sys.argv[1], 'wb') as f:
    f.write(bytes(range(256)) * 16)
PY
blkzone reset "$device"
dd if="$scratch" of="$device" bs=4096 count=1 oflag=direct conv=notrunc status=none
blockdev --flushbufs "$device"
blkzone report -c 1 "$device"
kill -USR1 "$pid"
for attempt in $(seq 1 100); do
    test "$(blockdev --getsz "$device")" = 4194304 && break
    sleep .1
done
sectors=$(blockdev --getsz "$device")
zones=$(cat /sys/class/block/ublkb"$id"/queue/nr_zones)
printf 'capacity_sectors=%s nr_zones=%s expected_zones=32\n' "$sectors" "$zones"
blkzone report -c 1 "$device"
dd if="$device" bs=4096 count=1 iflag=direct status=none | cmp - "$scratch"
echo 'Existing payload preserved'
if test "$sectors" != 4194304 || test "$zones" != 32; then
    echo 'GROWTH_BLOCKED: direct ublk size update did not revalidate all zones'
    exit 2
fi
blkzone report -o 2097152 -c 1 "$device"
echo 'PASS: raw direct growth; filesystem growth still needs separate qualification'
