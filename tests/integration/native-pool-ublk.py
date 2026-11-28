#!/usr/bin/env python3
"""Destructive only to new file members and reserved export 30 in a disposable VM."""
from concurrent.futures import ThreadPoolExecutor
import json
import mmap
import os
import random
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time

assert os.geteuid() == 0
assert Path('/etc/taushora-disposable-vm').is_file()
assert Path('/sys/class/dmi/id/sys_vendor').read_text().strip() == 'QEMU'
cli, daemon = map(lambda p: str(Path(p).resolve()), sys.argv[1:3])
device = Path('/dev/ublkb30')
assert not device.exists() and not Path('/dev/ublkc30').exists()
subprocess.run(['modprobe', 'ublk_drv'], check=True)


def run(*args):
    result = subprocess.run([cli, *map(str, args)], capture_output=True, check=True)
    return result.stdout


def joined(groups):
    args = []
    for group in groups:
        if args:
            args.append('--group')
        args.extend(map(str, group))
    return args


def wait_removed():
    for _ in range(300):
        if not device.exists():
            return
        time.sleep(.1)
    raise RuntimeError('export remained after daemon exit')


def direct_write(fd, offset, value):
    with mmap.mmap(-1, 4096) as buf:
        buf[:512] = bytes([value]) * 512
        return os.pwrite(fd, memoryview(buf)[:512], offset)


def direct_read(fd, offset):
    with mmap.mmap(-1, 4096) as buf:
        assert os.preadv(fd, [memoryview(buf)[:512]], offset) == 512
        return buf[:512]


profiles = [('mirror', 2, 1), ('raid5', 3, 1), ('raid6', 4, 2)]
wide = os.environ.get('TAUSHORA_WIDE_RAID6') == '1'
if wide:
    profiles = [('raid6', width, 2) for width in range(4, 9)]

for layout, width, tolerance in profiles:
    with tempfile.TemporaryDirectory(prefix='taushora-pool-ublk-', dir='/var/tmp') as tmp:
        root = Path(tmp)
        groups = [[root / f'g{g}-m{m}' for m in range(width)] for g in range(2)]
        process = None
        fd = None
        workers = ThreadPoolExecutor(max_workers=3)
        log = (root / 'daemon.log').open('w+')

        def start(mode, members):
            global process
            process = subprocess.Popen([daemon, '--disposable-vm', '30', mode, 'v', *joined(members)], stdout=log, stderr=subprocess.STDOUT)
            for _ in range(600):
                assert process.poll() is None, 'daemon exited during startup'
                log.flush()
                if device.exists() and f'pid={process.pid}\n' in (root / 'daemon.log').read_text():
                    return
                time.sleep(.1)
            raise RuntimeError('export startup timeout')

        try:
            for g, members in enumerate(groups):
                for member in members:
                    run('native-member-create', member, 1, 12)
                run('native-array-create-paged' if wide else 'native-array-create', layout, f'g{g}', 10, *members)
            run('pool-create', 'lab', *groups[0])
            run('pool-add-group', *groups[0], '--new', *groups[1])
            args = joined(groups)
            run('pool-volume-create', 'v', 4, *args)
            seed = root / 'seed'
            # Paged arrays created by the CLI use a 64 KiB stripe unit.
            # Cross a full stripe so degraded reads exercise P/Q and the tail.
            payload = (random.Random(width).randbytes((width - 2) * 65536 + 512)
                       if wide else bytes([41]) * 512)
            # Each CLI input is bounded to 192 KiB, including on wide arrays.
            chunk_size = 192 * 1024
            for offset in range(0, len(payload), chunk_size):
                seed.write_bytes(payload[offset:offset + chunk_size])
                run('pool-write', 'v', offset // 512, seed, *args)
            info = json.loads(run('pool-inspect', *args))
            length = info['groups'][0]['zone_blocks'] * info['groups'][0]['block_size']
            target = info['groups'][1]['id']
            run('pool-move-start', 'v', 0, target, *args)
            run('pool-move-pause', *args)
            start('--pool', groups)
            fd = os.open(device, os.O_RDWR | os.O_DIRECT)
            blocked = workers.submit(direct_write, fd, len(payload), 43)
            time.sleep(.3)
            assert not blocked.done(), 'source mutation must wait for migration'
            other = workers.submit(direct_write, fd, length, 47)
            assert other.result(timeout=30) == 512, 'unrelated zone must keep progressing'
            assert not blocked.done()
            barrier = workers.submit(os.fsync, fd)
            time.sleep(.3)
            assert not barrier.done(), 'flush must not pass the earlier deferred write'
            os.kill(process.pid, signal.SIGUSR2)
            assert blocked.result(timeout=180) == 512
            barrier.result(timeout=30)
            assert direct_read(fd, 0) == payload[:512]
            assert direct_read(fd, len(payload)) == bytes([43]) * 512
            assert direct_read(fd, length) == bytes([47]) * 512
            os.close(fd)
            fd = None
            process.kill()
            process.wait(timeout=30)
            process = None
            wait_removed()
            assert run('pool-read', 'v', 0, len(payload) // 512 + 1, *args) == payload + bytes([43]) * 512
            info = json.loads(run('pool-inspect', *args))
            assert info['move'] is None and info['volumes'][0]['extents'][0]['group'] == 1
            survivors = [g[tolerance:] for g in groups]
            if wide:
                # A missing pair of data shards in this fixed-width P/Q layout.
                assert run('pool-read', 'v', 0, len(payload) // 512, *joined(survivors)) == payload
            start('--pool-read-only', survivors)
            assert subprocess.check_output(['blockdev', '--getro', str(device)]).strip() == b'1'
            fd = os.open(device, os.O_RDONLY | os.O_DIRECT)
            assert direct_read(fd, 0) == payload[:512]
            assert direct_read(fd, len(payload)) == bytes([43]) * 512
            assert direct_read(fd, length) == bytes([47]) * 512
            os.close(fd)
            fd = None
            process.terminate()
            assert process.wait(timeout=30) == 0
            process = None
            wait_removed()
            # Start another paused move and terminate with an owned write tag.
            run('pool-move-start', 'v', 0, info['groups'][0]['id'], *args)
            run('pool-move-pause', *args)
            start('--pool', groups)
            fd = os.open(device, os.O_RDWR | os.O_DIRECT)
            pending = workers.submit(direct_write, fd, len(payload) + 512, 53)
            time.sleep(.3)
            assert not pending.done()
            process.terminate()
            try:
                pending.result(timeout=10)
                raise AssertionError('stopped deferred write unexpectedly succeeded')
            except OSError:
                pass
            # Baseline synchronous DEL_DEV waits for the last client reference.
            os.close(fd)
            fd = None
            assert process.wait(timeout=30) == 0, 'stop must drain owned deferred tags'
            process = None
            wait_removed()
            run('pool-move-cancel', *args)
            assert run('pool-read', 'v', len(payload) // 512 + 1, 1, *args) == bytes(512)
            run('pool-scrub', *args)
            print(f'PASS: {layout} width={width} pool ublk; deferred source write, unrelated-zone progress, ordered flush, resumed migration, acknowledged data after SIGKILL and independently degraded read-only export and pending-request shutdown', flush=True)
        except BaseException:
            log.flush()
            print((root / 'daemon.log').read_text(), file=sys.stderr, flush=True)
            raise
        finally:
            # Stop the kernel export before joining potentially deferred writers.
            if process is not None and process.poll() is None:
                process.terminate()
                if fd is not None:
                    os.close(fd)
                    fd = None
                try:
                    process.wait(timeout=30)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=30)
            workers.shutdown(wait=True)
            if fd is not None:
                os.close(fd)
            log.close()
            wait_removed()
