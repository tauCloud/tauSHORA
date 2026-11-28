#!/usr/bin/env python3
"""Exercise GC pressure, disjoint readers and owned-write shutdown in a QEMU VM."""
from concurrent.futures import ThreadPoolExecutor
import mmap
import os
from pathlib import Path
import random
import re
import signal
import subprocess
import sys
import tempfile
import threading
import time

print("paged_mapping=" + str(os.environ.get("TAUSHORA_PAGED_MAP") == "1" or os.environ.get("TAUSHORA_CHECKPOINTED_RECOVERY") == "1"), flush=True)
print("checkpointed_recovery=" + str(os.environ.get("TAUSHORA_CHECKPOINTED_RECOVERY") == "1"), flush=True)
print("paged_checksums=" + str(os.environ.get("TAUSHORA_PAGED_CHECKSUMS") == "1"), flush=True)
assert os.geteuid() == 0
assert Path('/etc/taushora-disposable-vm').is_file()
assert Path('/sys/class/dmi/id/sys_vendor').read_text().strip() == 'QEMU'
cli, daemon = [str(Path(p).resolve(strict=True)) for p in sys.argv[1:3]]
assert all(not Path(f'/dev/ublk{kind}{n}').exists() for kind in ('b', 'c') for n in (30, 31))
subprocess.run(['modprobe', 'ublk_drv'], check=True)


def run(*args):
    if os.environ.get("TAUSHORA_PAGED_CHECKSUMS") == "1" and args[0] == "native-array-create":
        args = ("native-array-create-paged", *args[1:])
    if os.environ.get("TAUSHORA_CHECKPOINTED_RECOVERY") == "1" and args[0] in ("block-create", "pool-block-create"):
        args = (args[0] + "-checkpointed", *args[1:])
    elif os.environ.get("TAUSHORA_PAGED_MAP") == "1" and args[0] in ("block-create", "pool-block-create"):
        args = (args[0] + "-paged", *args[1:])
    r = subprocess.run([cli, *map(str, args)], capture_output=True)
    if r.returncode:
        raise RuntimeError(r.stderr.decode(errors='replace'))
    return r.stdout


def joined(groups):
    return [str(v) for i, group in enumerate(groups) for v in ((['--group'] if i else []) + group)]


def direct(fd, lba, count, data=None):
    with mmap.mmap(-1, count * 4096) as buf:
        if data is not None:
            buf[:] = data
            assert os.pwrite(fd, buf, lba * 4096) == len(buf)
        else:
            assert os.preadv(fd, [buf], lba * 4096) == len(buf)
        return buf[:]


for layout, width in [('mirror', 2), ('raid5', 3), ('raid6', 4)]:
    for pooled in (False, True):
        with tempfile.TemporaryDirectory(prefix='taushora-gc-', dir='/var/tmp') as tmp:
            root = Path(tmp)
            groups = [[root / f'g{g}-m{i}' for i in range(width)] for g in range(2 if pooled else 1)]
            blocks = 320 if layout == 'mirror' else 640
            oracle = [bytes([i % 239 + 1]) * 4096 for i in range(blocks)]
            block = Path('/dev/ublkb31' if pooled else '/dev/ublkb30')
            process = None
            log = (root / 'daemon.log').open('w+')
            workers = ThreadPoolExecutor(max_workers=2)

            def start():
                global process
                mode, names = ('--pool-xfs', ['data', 'block']) if pooled else ('--block', ['block'])
                process = subprocess.Popen([daemon, '--disposable-vm', '30', mode, *names, *joined(groups)], stdout=log, stderr=subprocess.STDOUT)
                for _ in range(900):
                    if process.poll() is not None:
                        raise RuntimeError((root / 'daemon.log').read_text())
                    if block.exists() and f'pid={process.pid}\n' in (root / 'daemon.log').read_text():
                        return
                    time.sleep(.1)
                raise RuntimeError('export readiness timeout')

            def stop():
                global process
                process.send_signal(signal.SIGTERM)
                assert process.wait(timeout=90) == 0, (root / 'daemon.log').read_text()
                process = None
                for _ in range(300):
                    if all(not Path(f'/dev/ublkb{n}').exists() for n in (30, 31)):
                        return
                    time.sleep(.1)
                raise RuntimeError('export removal timeout')

            try:
                for g, members in enumerate(groups):
                    for member in members:
                        run('native-member-create', member, 1, 12 if pooled else 6)
                    run('native-array-create', layout, f'gc-{g}', 10 if pooled else 5, *members)
                args = joined(groups)
                if pooled:
                    run('pool-create', 'gc-pool', *groups[0])
                    run('pool-add-group', *groups[0], '--new', *groups[1])
                    run('pool-volume-create', 'reserved', 4, *args)
                    run('pool-volume-create', 'block', 5, *args)  # Extents in both groups.
                    run('pool-volume-create', 'data', 1, *args)
                    run('pool-block-create', 'block', blocks, *args)
                else:
                    run('native-volume-create', 'block', 5, *args)
                    run('block-create', 'block', blocks, *args)
                start()
                fd = os.open(block, os.O_RDWR | os.O_DIRECT)
                try:
                    for lba in range(0, blocks, 32):
                        direct(fd, lba, 32, b''.join(oracle[lba:lba+32]))
                    os.fsync(fd)
                finally:
                    os.close(fd)
                done = threading.Event()

                def churn():
                    fd = os.open(block, os.O_RDWR | os.O_DIRECT)
                    try:
                        rng = random.Random(941)
                        for step in range(64):
                            lba = rng.randrange(1, blocks // 32) * 32
                            data = bytes([step + 71]) * (32 * 4096)
                            direct(fd, lba, 32, data)
                            oracle[lba:lba+32] = [data[:4096]] * 32
                            if step % 8 == 0:
                                os.fsync(fd)
                        os.fsync(fd)
                    finally:
                        os.close(fd)
                        done.set()

                def observe():
                    fd = os.open(block, os.O_RDONLY | os.O_DIRECT)
                    reads = 0
                    try:
                        while not done.is_set():
                            assert direct(fd, 0, 1) == oracle[0]
                            reads += 1
                    finally:
                        os.close(fd)
                    return reads

                writing = workers.submit(churn)
                reading = workers.submit(observe)
                writing.result(timeout=1800)
                reads = reading.result(timeout=60)
                assert reads > 0, 'no concurrent reader work'
                stop()
                stats = re.findall(r'block_gc steps=(\d+) copies=(\d+) reclaimed=(\d+) deferrals=(\d+)', (root / 'daemon.log').read_text())[-1]
                steps, copies, reclaimed, deferrals = map(int, stats)
                assert steps and copies and reclaimed and deferrals, stats
                print(f'  {layout} {"pool" if pooled else "native"}: steps={steps} copies={copies} reclaimed={reclaimed} deferrals={deferrals} concurrent_reads={reads}', flush=True)
                start()
                fd = os.open(block, os.O_RDONLY | os.O_DIRECT)
                try:
                    for lba in range(0, blocks, 32):
                        assert direct(fd, lba, 32) == b''.join(oracle[lba:lba+32])
                finally:
                    os.close(fd)
                # Stop with a client issuing owned writes. The client closes its
                # descriptor after EIO, before device deletion finishes.
                writing_started = threading.Event()
                acknowledged = threading.Event()

                def until_stopped():
                    fd = os.open(block, os.O_RDWR | os.O_DIRECT)
                    try:
                        writing_started.set()
                        for _ in range(100000):
                            direct(fd, 1, 1, bytes([251]) * 4096)
                            acknowledged.set()
                    except OSError:
                        return
                    finally:
                        os.close(fd)
                    raise RuntimeError('shutdown writer unexpectedly exhausted its work')

                live = workers.submit(until_stopped)
                assert writing_started.wait(timeout=10)
                time.sleep(.5)
                process.send_signal(signal.SIGTERM)
                live.result(timeout=90)
                assert process.wait(timeout=90) == 0, (root / 'daemon.log').read_text()
                process = None
                if acknowledged.is_set():
                    oracle[1] = bytes([251]) * 4096
                # Ambiguous unacknowledged writes may also survive.
                got = run('pool-block-read' if pooled else 'block-read', 'block', 1, 1, *args)
                assert got == oracle[1] or (not acknowledged.is_set() and got == bytes([251]) * 4096)
                oracle[1] = got
                for lba in range(0, blocks, 32):
                    assert run('pool-block-read' if pooled else 'block-read', 'block', lba, 32, *args) == b''.join(oracle[lba:lba+32])
                run('pool-block-scrub' if pooled else 'block-scrub', 'block', *args)
                print(f'PASS {layout} {"paired pool" if pooled else "native block"}: saturated GC, disjoint direct reads, flush, full HDD-only restart oracle, owned-write shutdown and strict scrub', flush=True)
            finally:
                if process is not None:
                    process.send_signal(signal.SIGTERM)
                    process.wait(timeout=90)
                workers.shutdown(wait=True)
                log.close()
