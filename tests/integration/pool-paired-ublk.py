#!/usr/bin/env python3
"""Destructive only to new file members and reserved exports 30 and 31 in a disposable VM."""
from concurrent.futures import ThreadPoolExecutor
import json
import mmap
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time

print("paged_mapping=" + str(os.environ.get("TAUSHORA_PAGED_MAP") == "1" or os.environ.get("TAUSHORA_CHECKPOINTED_RECOVERY") == "1"), flush=True)
print("checkpointed_recovery=" + str(os.environ.get("TAUSHORA_CHECKPOINTED_RECOVERY") == "1"), flush=True)
print("paged_checksums=" + str(os.environ.get("TAUSHORA_PAGED_CHECKSUMS") == "1"), flush=True)
assert os.geteuid() == 0
assert Path('/etc/taushora-disposable-vm').is_file()
assert Path('/sys/class/dmi/id/sys_vendor').read_text().strip() == 'QEMU'
cli, daemon = map(lambda p: str(Path(p).resolve()), sys.argv[1:3])
device = Path('/dev/ublkb30')
metadata = Path('/dev/ublkb31')
assert not device.exists() and not Path('/dev/ublkc30').exists()
assert not metadata.exists() and not Path('/dev/ublkc31').exists()
subprocess.run(['modprobe', 'ublk_drv'], check=True)


def run(*args):
    if os.environ.get("TAUSHORA_PAGED_CHECKSUMS") == "1" and args[0] == "native-array-create":
        args = ("native-array-create-paged", *args[1:])
    if os.environ.get("TAUSHORA_CHECKPOINTED_RECOVERY") == "1" and args[0] in ("block-create", "pool-block-create"):
        args = (args[0] + "-checkpointed", *args[1:])
    elif os.environ.get("TAUSHORA_PAGED_MAP") == "1" and args[0] in ("block-create", "pool-block-create"):
        args = (args[0] + "-paged", *args[1:])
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
        if not device.exists() and not metadata.exists():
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


def block_io(value, write=False):
    fd = os.open(metadata, (os.O_RDWR if write else os.O_RDONLY) | os.O_DIRECT)
    try:
        with mmap.mmap(-1, 4096) as buf:
            if write:
                buf[:] = bytes([value])*4096
                assert os.pwrite(fd, buf, 0) == 4096
                os.fsync(fd)
            assert os.preadv(fd, [buf], 0) == 4096
            assert buf[:] == bytes([value])*4096
    finally:
        os.close(fd)


for layout, width, tolerance in [('mirror', 2, 1), ('raid5', 3, 1), ('raid6', 4, 2)]:
    with tempfile.TemporaryDirectory(prefix='taushora-pool-ublk-', dir='/var/tmp') as tmp:
        root = Path(tmp)
        groups = [[root / f'g{g}-m{m}' for m in range(width)] for g in range(2)]
        process = None
        fd = None
        workers = ThreadPoolExecutor(max_workers=3)
        log = (root / 'daemon.log').open('w+')

        def start(mode, members):
            global process
            process = subprocess.Popen([daemon, '--disposable-vm', '30', mode, 'v', 'metadata', *joined(members)], stdout=log, stderr=subprocess.STDOUT)
            for _ in range(600):
                assert process.poll() is None, 'daemon exited during startup'
                log.flush()
                if device.exists() and metadata.exists() and f'paired native/block exports ready; pid={process.pid}\n' in (root / 'daemon.log').read_text():
                    return
                time.sleep(.1)
            raise RuntimeError('export startup timeout')

        try:
            for g, members in enumerate(groups):
                for member in members:
                    run('native-member-create', member, 1, 12)
                run('native-array-create', layout, f'g{g}', 10, *members)
            run('pool-create', 'lab', *groups[0])
            run('pool-add-group', *groups[0], '--new', *groups[1])
            args = joined(groups)
            run('pool-volume-create', 'v', 4, *args)
            run('pool-volume-create', 'metadata', 5, *args)
            run('pool-block-create', 'metadata', 32, *args)
            seed = root / 'seed'
            seed.write_bytes(bytes([41]) * 512)
            run('pool-write', 'v', 0, seed, *args)
            info = json.loads(run('pool-inspect', *args))
            length = info['groups'][0]['zone_blocks'] * info['groups'][0]['block_size']
            target = info['groups'][1]['id']
            run('pool-move-start', 'v', 0, target, *args)
            run('pool-move-pause', *args)
            start('--pool-xfs', groups)
            fd = os.open(device, os.O_RDWR | os.O_DIRECT)
            blocked = workers.submit(direct_write, fd, 512, 43)
            time.sleep(.3)
            assert not blocked.done(), 'source mutation must wait for migration'
            other = workers.submit(direct_write, fd, length, 47)
            assert other.result(timeout=30) == 512, 'unrelated zone must keep progressing'
            assert not blocked.done()
            block_io(173, write=True)
            assert not blocked.done(), 'metadata progress must not release the frozen data write'
            barrier = workers.submit(os.fsync, fd)
            time.sleep(.3)
            assert not barrier.done(), 'flush must not pass the earlier deferred write'
            os.kill(process.pid, signal.SIGUSR2)
            assert blocked.result(timeout=180) == 512
            barrier.result(timeout=30)
            assert direct_read(fd, 0) == bytes([41]) * 512
            assert direct_read(fd, 512) == bytes([43]) * 512
            assert direct_read(fd, length) == bytes([47]) * 512
            os.close(fd)
            fd = None
            process.kill()
            process.wait(timeout=30)
            process = None
            wait_removed()
            assert run('pool-read', 'v', 0, 2, *args) == bytes([41]) * 512 + bytes([43]) * 512
            assert run('pool-block-read', 'metadata', 0, 1, *args) == bytes([173])*4096
            info = json.loads(run('pool-inspect', *args))
            assert info['move'] is None and next(v for v in info['volumes'] if v['name']=='v')['extents'][0]['group'] == 1
            survivors = [g[tolerance:] for g in groups]
            start('--pool-xfs-read-only', survivors)
            assert subprocess.check_output(['blockdev', '--getro', str(device)]).strip() == b'1'
            assert subprocess.check_output(['blockdev', '--getro', str(metadata)]).strip() == b'1'
            block_io(173)
            fd = os.open(device, os.O_RDONLY | os.O_DIRECT)
            assert direct_read(fd, 0) == bytes([41]) * 512
            assert direct_read(fd, 512) == bytes([43]) * 512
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
            start('--pool-xfs', groups)
            fd = os.open(device, os.O_RDWR | os.O_DIRECT)
            pending = workers.submit(direct_write, fd, 1024, 53)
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
            assert run('pool-read', 'v', 2, 1, *args) == bytes(512)
            run('pool-scrub', *args)
            print(f'PASS: {layout} paired pool ublk; deferred zoned source write, translated metadata and unrelated-zone progress, ordered flush, resumed migration, acknowledged data after SIGKILL and independently degraded read-only export and pending-request shutdown', flush=True)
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
