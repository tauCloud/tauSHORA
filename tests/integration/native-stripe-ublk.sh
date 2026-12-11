#!/bin/bash
set -euo pipefail
[[ $(id -u) == 0 && -f /etc/taushora-disposable-vm && $(cat /sys/class/dmi/id/sys_vendor) == QEMU ]]
cli=$(realpath "${1:?CLI binary}")
daemon=$(realpath "${2:?ublk binary}")
layout=${4:-raid0}
case "$layout" in raid0|raid10|raid5) ;; *) echo "unsupported test layout" >&2; exit 2;; esac
# The array stages full stripes itself (RFC 0023 S1-12b); a small batch exercises size-closed batches.
cache_options=()
if [[ ${3-} == --small-batches ]]; then
    cache_options+=(--native-batch-mib 4)
fi
modprobe ublk_drv
for n in 28 29; do
    [[ ! -e /dev/ublkb$n && ! -e /dev/ublkc$n ]]
done
td=$(mktemp -d /var/tmp/taushora-stripe.XXXXXXXX)
cd "$td"
mkdir members
members=()
for i in 0 1 2 3; do
    members+=("$td/members/disk$i")
    "$cli" native-member-create "${members[-1]}" 4 16 64
done
"$cli" native-array-create "$layout" scratch 12 "${members[@]}"
"$cli" native-volume-create data 6 "${members[@]}"
"$cli" native-volume-create meta 5 "${members[@]}"
"$cli" block-create meta 2048 "${members[@]}"
p=
finish() {
    local rc=$?
    if [[ -n $p ]]; then
        kill -TERM "$p" 2>/dev/null || true
        wait "$p" || true
    fi
    if ((rc == 0)); then
        cd /
        rm -r -- "$td"
    else
        echo "Retained test files in $td"
    fi
}
trap finish EXIT
start() {
    "$daemon" --disposable-vm 28 "$@" --xfs data meta "${members[@]}" > daemon.log 2>&1 &
    p=$!
    for ((i=0;i<500;i++)); do
        kill -0 "$p" || { cat daemon.log; return 1; }
        if grep -qx "paired native/block exports ready; pid=$p" daemon.log && [[ -b /dev/ublkb28 && -b /dev/ublkb29 ]]; then
            cat /sys/class/block/ublkb28/queue/{zoned,write_cache,fua,max_hw_sectors_kb}
            return 0
        fi
        sleep .1
    done
    cat daemon.log
    return 1
}
start "${cache_options[@]}"
grep -q 'write back' /sys/class/block/ublkb28/queue/write_cache
grep -qx 1 /sys/class/block/ublkb28/queue/fua
dd if=/dev/urandom of=expected bs=1M count=11 status=none
dd if=expected of=/dev/ublkb28 bs=1M count=10 oflag=direct conv=fsync status=none
dd if=expected of=/dev/ublkb28 bs=1M skip=10 seek=10 count=1 oflag=direct,dsync status=none
kill -KILL "$p"
wait "$p" || true
p=
for n in 28 29; do
    for ((i=0;i<300;i++)); do
        [[ -e /dev/ublkc$n ]] || break
        if [[ ! -e /dev/ublkb$n ]]; then
            "$daemon" --disposable-vm "$n" --delete-dead 2>/dev/null || true
        fi
        sleep .1
    done
    [[ ! -e /dev/ublkc$n ]]
done
start
dd if=/dev/ublkb28 of=actual bs=1M count=11 iflag=direct status=none
sha256sum expected actual
cmp expected actual
fio --name=seq --filename=/dev/ublkb28 --size=11M --rw=read --bs=1M --iodepth=16 --direct=1 --ioengine=libaio --readonly --output-format=json --output=read.json
kill -TERM "$p"
wait "$p"
p=
cat daemon.log
[[ ! -e /dev/ublkb28 && ! -e /dev/ublkb29 ]]
echo 'PASS 11 MiB direct 1 MiB writes, flush, dsync, abrupt daemon exit, durable fresh assembly, QD16 direct reads'
