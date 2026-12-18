#!/usr/bin/env python3
"""Automatic balance with paired ublk traffic, restricted to disposable QEMU."""
from concurrent.futures import ThreadPoolExecutor
from itertools import product
import json
import mmap
import os
import signal
from pathlib import Path
import subprocess
import tempfile
import time

from pool_matrix import check_writeback, ublk_matrix

ids = (28, 29)
cli, daemon, profiles = ublk_matrix(ids)


def call(*args, ok=True):
    result = subprocess.run([cli, *map(str, args)], capture_output=True, timeout=300)
    if ok and result.returncode:
        raise RuntimeError(f'{args[0]}: {result.stderr.decode()}')
    if not ok:
        assert result.returncode, f'unexpected success: {args[0]}'
    return result.stdout


def joined(groups):
    return [str(p) for i, group in enumerate(groups) for p in (['--group'] if i else []) + group]


def direct(fd, offset, value=None, size=4096):
    with mmap.mmap(-1, size) as buf:
        if value is None:
            assert os.preadv(fd, [buf], offset) == size
        else:
            buf[:] = bytes([value])*size
            assert os.pwrite(fd, buf, offset) == size
        return buf[:]


for profile in profiles:
    layout, width, _ = profile
    with tempfile.TemporaryDirectory(prefix='tau-live-balance-', dir='/var/tmp') as tmp:
        root = Path(tmp)
        groups = [[root/f'g{g}-m{i}' for i in range(width)] for g in range(2)]
        socket = root/'admin'
        log_path = root/'daemon.log'
        log = log_path.open('w+')
        process, native, block = None, None, None
        workers = ThreadPoolExecutor(max_workers=3)

        def status():
            return json.loads(call('admin', socket, 'status'))

        def admin(command, *args, sequence=None, ok=True):
            # Completing a move may change the catalog between status and the
            # command. Retry only that explicit CAS failure, never other errors.
            for _ in range(100):
                expected = status()['sequence'] if sequence is None else sequence
                result = subprocess.run([cli, 'admin', str(socket), command, str(expected), *map(str, args)],
                                        capture_output=True, timeout=180)
                if ok and sequence is None and result.returncode and b'catalog sequence changed' in result.stderr:
                    continue
                if ok:
                    assert result.returncode == 0, result.stderr.decode()
                    return json.loads(result.stdout)
                assert result.returncode, f'unexpected success: {command}'
                return None
            raise TimeoutError('balance control CAS retries')

        def extents(name, count):
            return json.loads(call('admin', socket, 'extents', name, 0, count))['extents']

        def start():
            global process, native, block
            process = subprocess.Popen([daemon, '--disposable-vm', '28', '--control', str(socket),
                                        '--pool-xfs', 'data', 'block', *joined(groups)],
                                       stdout=log, stderr=subprocess.STDOUT)
            for _ in range(900):
                assert process.poll() is None, log_path.read_text()
                if socket.exists() and f'pid={process.pid}\n' in log_path.read_text():
                    native = os.open('/dev/ublkb28', os.O_RDWR | os.O_DIRECT)
                    block = os.open('/dev/ublkb29', os.O_RDWR | os.O_DIRECT)
                    return
                time.sleep(.1)
            raise TimeoutError('balance export readiness')

        def stop(kill=False):
            global process, native, block
            for fd in (native, block):
                if fd is not None:
                    os.close(fd)
            native = block = None
            process.kill() if kill else process.terminate()
            code = process.wait(timeout=90)
            assert code == (-signal.SIGKILL if kill else 0), log_path.read_text()
            process = None
            for _ in range(300):
                if all(not Path(f'/dev/ublkb{i}').exists() for i in ids):
                    break
                time.sleep(.1)
            else:
                raise TimeoutError('balance export removal')
            if kill:
                assert socket.is_socket()
                socket.unlink()
            else:
                assert not socket.exists()

        try:
            for g, members in enumerate(groups):
                for member in members:
                    call('native-member-create', member, 1, 14)
                call('native-array-create', layout, f'g{g}', 12, *members)
            call('pool-create', 'live-balance', *groups[0])
            call('pool-volume-create', 'block', 4, *groups[0])
            call('pool-block-create', 'block', 128, *groups[0])
            call('pool-volume-create', 'data', 2, *groups[0])
            call('pool-add-group', *groups[0], '--new', *groups[1])
            start()
            check_writeback('/dev/ublkb28', '/dev/ublkb29')
            before = status()
            zone_bytes = before['groups'][0]['zone_sectors']*512
            pinned = extents('block', 4)
            for z in range(2):
                direct(native, z*zone_bytes, 41+z, 128*1024)
            direct(block, 0, 59)
            os.fsync(native); os.fsync(block)
            admin('balance-start', 'paused', sequence=before['sequence']+1, ok=False)
            job = admin('balance-start', 'paused')['balance']
            epoch = job['epoch']
            assert job['volumes'] == ['data'], 'active translated volume must be excluded'
            admin('balance-resume', epoch+1, ok=False)
            admin('volume-create', 'extra', 1, ok=False)
            admin('move-cancel', ok=False)
            admin('balance-resume', epoch)
            deadline = time.monotonic()+120
            while True:
                current = status()
                assert current['balance'], 'campaign finished before paused-move coverage'
                if current['move']:
                    admin('balance-pause', epoch)
                    current = status()
                    if current['move']:
                        assert current['move']['paused']
                        break
                    admin('balance-resume', epoch)
                assert time.monotonic() < deadline
            source = current['move']['zone']
            outside = 1-source
            stop(kill=True)
            start()
            restored = status()
            assert restored['balance']['paused'] and restored['balance']['epoch'] == epoch
            assert restored['move']['zone'] == source and restored['move']['paused']
            assert extents('block', 4) == pinned
            future = workers.submit(direct, native, source*zone_bytes+128*1024, 67)
            time.sleep(.2)
            assert not future.done(), 'frozen source write did not remain queued'
            other = workers.submit(direct, native, outside*zone_bytes+128*1024, 71)
            translated = workers.submit(direct, block, 4096, 73)
            assert other.result(timeout=90) == bytes([71])*4096
            assert translated.result(timeout=90) == bytes([73])*4096
            assert direct(native, source*zone_bytes) == bytes([41+source])*4096
            assert direct(block, 0) == bytes([59])*4096
            assert not future.done(), 'disjoint traffic unexpectedly released the paused source'
            admin('balance-resume', epoch)
            assert future.result(timeout=180) == bytes([67])*4096
            reads = 0
            deadline = time.monotonic()+300
            while status()['balance']:
                assert direct(block, 0) == bytes([59])*4096
                reads += 1
                assert time.monotonic() < deadline and process.poll() is None, log_path.read_text()
            os.fsync(native); os.fsync(block)
            assert extents('block', 4) == pinned
            assert all(x['group'] == 1 for x in extents('data', 2))
            assert json.loads(call('admin', socket, 'balance-plan'))['plan'] is None
            admin('balance-resume', epoch, ok=False)
            final = status()
            assert final['directory_version'] == 2
            assert [v['uuid'] for v in final['volumes']] == [v['uuid'] for v in before['volumes']]
            # Reassemble after the acknowledged barriers without folding the journal on close.
            stop(kill=True)
            start()
            recovered = status()
            assert recovered['balance'] is None and recovered['move'] is None
            assert [v['uuid'] for v in recovered['volumes']] == [v['uuid'] for v in before['volumes']]
            assert extents('block', 4) == pinned
            assert all(x['group'] == 1 for x in extents('data', 2))
            for z in range(2):
                assert direct(native, z*zone_bytes+128*1024) == bytes([67 if z == source else 71])*4096
            assert direct(block, 4096) == bytes([73])*4096
            stop()
            call('pool-scrub', *joined(groups))
            choices = profile.loss_sets()
            checks = 0
            for losses in product(choices, repeat=2):
                survivors = [[p for i, p in enumerate(g) if i not in lost] for g, lost in zip(groups, losses)]
                for z in range(2):
                    assert call('pool-read', 'data', z*zone_bytes//512, 256, *joined(survivors)) == bytes([41+z])*(128*1024)
                    value = 67 if z == source else 71
                    assert call('pool-read', 'data', z*zone_bytes//512+256, 8, *joined(survivors)) == bytes([value])*4096
                assert call('pool-block-read', 'block', 0, 2, *joined(survivors)) == bytes([59])*4096+bytes([73])*4096
                checks += 1
            print(f'PASS {layout}: paused and post-FLUSH SIGKILL/reassembly, queued source write, disjoint zoned and '
                  f'translated writes, fixed block extents, {reads} completion-overlap reads, '
                  f'member-loss cases={checks}', flush=True)
        except BaseException:
            print(log_path.read_text(), flush=True)
            raise
        finally:
            if process is not None:
                process.kill()
                process.wait(timeout=90)
            for fd in (native, block):
                if fd is not None:
                    os.close(fd)
            workers.shutdown(wait=True, cancel_futures=True)
            log.close()
