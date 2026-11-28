#!/bin/bash
set -euo pipefail
test "$(id -u)" = 0
test -f /etc/taushora-disposable-vm
test "$(cat /sys/class/dmi/id/sys_vendor)" = QEMU
cd /home/lab/incremental-gc
for n in 20 21; do test ! -e /dev/ublkb$n; test ! -e /dev/ublkc$n; done
test ! -e /dev/mapper/taushora-lab
pids=()
cleanup() {
    set +e
    for pid in "${pids[@]}"; do kill -TERM "$pid" 2>/dev/null; done
    for ((i=0;i<100;i++)); do
        alive=0
        for pid in "${pids[@]}"; do if kill -0 "$pid" 2>/dev/null; then alive=1; fi; done
        if test "$alive" = 0; then break; fi
        sleep .1
    done
    for pid in "${pids[@]}"; do kill -KILL "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; done
}
trap cleanup EXIT
uname -a
for n in 20 21; do
    build/ublk --disposable-vm "$n" > "btrfs-probe-$n.log" 2>&1 &
    pids+=("$!")
    for ((i=0;i<100;i++)); do
        kill -0 "${pids[-1]}"
        if test -b /dev/ublkb$n && grep -q "pid=${pids[-1]}$" "btrfs-probe-$n.log"; then break; fi
        sleep .1
    done
    test -b /dev/ublkb$n
done
set +e
timeout -k 10 150 bash tests/integration/btrfs-growth.sh
status=$?
set -e
echo "Btrfs generic enhanced probe exit=$status"
if test "$status" != 0; then
    ps -eo pid,ppid,stat,wchan:32,comm
    dmesg --level=err,warn | tail -60
fi
exit "$status"
