#!/usr/bin/env python3
"""Live pool administration and range exports, restricted to fresh QEMU file members."""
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

assert os.geteuid() == 0
assert Path('/etc/taushora-disposable-vm').is_file()
assert Path('/sys/class/dmi/id/sys_vendor').read_text().strip() == 'QEMU'
cli, daemon = [str(Path(p).resolve()) for p in sys.argv[1:3]]
ids = (28, 30)
for i in ids:
    assert not Path(f'/dev/ublkb{i}').exists() and not Path(f'/dev/ublkc{i}').exists()
subprocess.run(['modprobe', 'ublk_drv'], check=True)


def call(*args, ok=True):
    result = subprocess.run([cli, *map(str, args)], capture_output=True, timeout=120)
    if ok and result.returncode:
        raise RuntimeError(f'{args[0]}: {result.stderr.decode()}')
    if not ok:
        assert result.returncode, f'command unexpectedly accepted: {args[0]}'
    return result.stdout


def joined(groups):
    return [str(p) for n, group in enumerate(groups) for p in (['--group'] if n else []) + group]


def read(fd, offset):
    with mmap.mmap(-1, 4096) as buf:
        assert os.preadv(fd, [buf], offset) == 4096
        return buf[:]


def write(fd, offset, value):
    with mmap.mmap(-1, 4096) as buf:
        buf[:] = bytes([value]) * 4096
        return os.pwrite(fd, buf, offset)


for layout, width, tolerance in [('mirror', 2, 1), ('raid5', 3, 1), ('raid6', 4, 2)]:
    with tempfile.TemporaryDirectory(prefix='tau-live-', dir='/var/tmp') as tmp:
        root = Path(tmp)
        socket = root / 'admin'
        groups = [[root / f'g{g}-m{m}' for m in range(width)] for g in range(2)]
        process, fds = None, []
        log_path = root / 'daemon.log'
        log = log_path.open('w+')
        workers = ThreadPoolExecutor(max_workers=3)

        def status():
            return json.loads(call('admin', socket, 'status'))

        def admin(command, *args, ok=True, sequence=None):
            sequence = status()['sequence'] if sequence is None else sequence
            result = call('admin', socket, command, sequence, *args, ok=ok)
            return json.loads(result) if ok else None

        def start(members, ro=False, range_view=False):
            global process
            options = ['--range', '0', '4'] if range_view else []
            process = subprocess.Popen([daemon, '--disposable-vm', '28', '--control', str(socket), *options,
                                        '--pool-read-only' if ro else '--pool', 'v', *joined(members)], stdout=log, stderr=subprocess.STDOUT)
            for _ in range(600):
                assert process.poll() is None, 'export startup failed'
                if socket.exists() and f'pid={process.pid}\n' in log_path.read_text():
                    return
                time.sleep(.1)
            raise TimeoutError('control readiness')

        def stop(kill=False):
            global process
            for fd in fds:
                os.close(fd)
            fds.clear()
            if kill:
                process.kill()
            else:
                process.terminate()
            code = process.wait(timeout=60)
            assert kill or code == 0
            process = None
            for _ in range(300):
                if all(not Path(f'/dev/ublkb{i}').exists() for i in ids):
                    break
                time.sleep(.1)
            else:
                raise TimeoutError('export removal')
            if kill:
                assert socket.is_socket(), 'SIGKILL leaves an owned stale socket for explicit reconciliation'
                socket.unlink()
            else:
                assert not socket.exists()

        try:
            for g, members in enumerate(groups):
                for member in members:
                    call('native-member-create', member, 1, 12)
                call('native-array-create-paged', layout, f'g{g}', 10, *members)
            call('pool-create', 'live', *groups[0])
            call('pool-volume-create', 'v', 4, *groups[0])
            start([groups[0]])
            old = status()
            zone = old['groups'][0]['zone_sectors'] * 512
            base = os.open('/dev/ublkb28', os.O_RDWR | os.O_DIRECT); fds.append(base)
            assert write(base, 0, 41) == 4096
            enrolled = admin('group-add', *groups[1])
            assert len(enrolled['groups']) == 2 and process.poll() is None
            admin('volume-create', 'stale', 1, sequence=old['sequence'], ok=False)
            admin('volume-grow', 'v', 1, ok=False)
            admin('grow-export', 'v', 4, 28, ok=False)
            assert status()['volumes'] == old['volumes'], 'preflight failures must not allocate extents'
            grown = admin('grow-export', 'v', 4, 30)
            assert len(grown['exports']) == 2 and grown['exports'][0]['zones'] == 4
            assert grown['exports'][1]['first_zone'] == 4 and grown['exports'][1]['zones'] == 4
            assert grown['exports'][0]['volume_uuid'] == grown['exports'][1]['volume_uuid'] == grown['volumes'][0]['uuid']
            assert Path('/sys/block/ublkb28/queue/nr_zones').read_text().strip() == '4'
            assert Path('/sys/block/ublkb30/queue/nr_zones').read_text().strip() == '4'
            extents = json.loads(call('admin', socket, 'extents', 'v', 0, 8))['extents']
            assert len(extents) == 8 and all(x['group'] == 1 for x in extents[4:])
            admin('range-export', 'v', 3, 2, 31, ok=False)
            assert len(status()['exports']) == 2
            tail = os.open('/dev/ublkb30', os.O_RDWR | os.O_DIRECT); fds.append(tail)
            assert write(tail, 0, 47) == 4096 and read(base, 0) == bytes([41])*4096
            os.fsync(tail)  # Flush carries no address; kernel may use U64_MAX.
            assert read(tail, 0) == bytes([47])*4096
            subprocess.run(['blkzone', 'reset', '/dev/ublkb30'], check=True, timeout=30)
            assert read(base, 0) == bytes([41])*4096, 'tail reset must not reset original zones'
            assert read(tail, 0) == bytes(4096)
            assert write(tail, 0, 47) == 4096
            try:
                write(base, zone*4, 99)
                raise AssertionError('old fixed view grew or crossed into tail')
            except OSError:
                pass
            assert read(tail, 0) == bytes([47])*4096
            # Freeze a live source after its queue is already serving requests.
            move = admin('move-start', 'v', 0, enrolled['groups'][1]['id'], 'paused')
            assert move['move']['paused']
            blocked = workers.submit(write, base, 4096, 43)
            time.sleep(.3); assert not blocked.done()
            assert workers.submit(write, base, zone, 53).result(timeout=30) == 4096
            barrier = workers.submit(os.fsync, base)
            time.sleep(.3); assert not barrier.done()
            admin('move-resume')
            assert blocked.result(timeout=120) == 4096
            barrier.result(timeout=30)
            for _ in range(300):
                if status()['move'] is None:
                    break
                time.sleep(.1)
            assert status()['move'] is None
            assert read(base, 4096) == bytes([43])*4096
            # Migrate the tail view using its global zone, cancel, and release I/O.
            admin('move-start', 'v', 4, enrolled['groups'][0]['id'], 'paused')
            blocked = workers.submit(write, tail, 4096, 59)
            time.sleep(.3); assert not blocked.done()
            admin('move-cancel')
            assert blocked.result(timeout=30) == 4096
            assert read(tail, 4096) == bytes([59])*4096
            stop(kill=True)
            assert call('pool-read', 'v', 0, 16, *joined(groups)) == bytes([41])*4096 + bytes([43])*4096
            assert call('pool-read', 'v', zone*4//512, 16, *joined(groups)) == bytes([47])*4096 + bytes([59])*4096
            # Recovery can keep the initial view fixed and expose the durable tail later.
            start(groups, range_view=True)
            assert len(status()['exports']) == 1
            recovered = admin('range-export', 'v', 4, 4, 30)
            assert len(recovered['exports']) == 2
            tail = os.open('/dev/ublkb30', os.O_RDONLY | os.O_DIRECT); fds.append(tail)
            assert read(tail, 0) == bytes([47])*4096 and read(tail, 4096) == bytes([59])*4096
            stop()
            start([g[tolerance:] for g in groups], ro=True)
            admin('volume-create', 'forbidden', 1, ok=False)
            base = os.open('/dev/ublkb28', os.O_RDONLY | os.O_DIRECT); fds.append(base)
            assert Path('/sys/block/ublkb28/queue/nr_zones').read_text().strip() == '8'
            assert read(base, 0) == bytes([41])*4096 and read(base, zone*4) == bytes([47])*4096
            assert read(base, zone*4+4096) == bytes([59])*4096
            stop()
            print(f'PASS: live {layout}; enroll/grow without restart, stale sequence/lease/range rejection, fixed old view and new zone table, paused migration ordering in both views, SIGKILL/re-export, independently degraded HDD recovery', flush=True)
        except BaseException:
            print(log_path.read_text(), file=sys.stderr, flush=True)
            raise
        finally:
            if process is not None and process.poll() is None:
                process.terminate()
                for fd in fds:
                    os.close(fd)
                fds.clear()
                try:
                    process.wait(timeout=60)
                except subprocess.TimeoutExpired:
                    process.kill(); process.wait(timeout=30)
            workers.shutdown(wait=True)
            log.close()
