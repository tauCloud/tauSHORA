#!/usr/bin/env python3
"""Disposable file cache faults on reserved VM exports 30/31, with real direct I/O."""
import fcntl
import mmap
import os
from pathlib import Path
import re
import signal
import struct
import subprocess
import tempfile
import time

from pool_matrix import check_writeback, ublk_matrix

cli, daemon, profiles = ublk_matrix((30, 31))


def run(*args):
    r = subprocess.run([cli, *map(str, args)], capture_output=True)
    if r.returncode:
        raise RuntimeError(r.stderr.decode(errors='replace'))
    return r.stdout


def joined(groups):
    return [str(v) for i, group in enumerate(groups) for v in ((['--group'] if i else []) + group)]


for layout, width, tolerance in profiles:
    for pooled in (False, True):
        with tempfile.TemporaryDirectory(prefix='taushora-cache-', dir='/var/tmp') as tmp:
            root = Path(tmp)
            groups = [[root / f'g{g}-m{i}' for i in range(width)] for g in range(2 if pooled else 1)]
            process = None
            cache = root / 'cache'
            log = (root / 'daemon.log').open('w+')
            block = Path('/dev/ublkb31' if pooled else '/dev/ublkb30')
            fds = []

            def start(cache_path=cache, degraded=False):
                global process
                offset = log.tell()
                members = [g[tolerance:] for g in groups] if degraded else groups
                mode = '--pool-xfs-read-only' if degraded else ('--pool-xfs' if pooled else '--block')
                volumes = ['data', 'block'] if pooled else ['block']
                process = subprocess.Popen([daemon, '--disposable-vm', '30', '--cache-file', str(cache_path), mode, *volumes, *joined(members)], stdout=log, stderr=subprocess.STDOUT)
                for _ in range(900):
                    if process.poll() is not None:
                        raise RuntimeError((root / 'daemon.log').read_text())
                    text = (root / 'daemon.log').read_text()[offset:]
                    if block.exists() and f'pid={process.pid}\n' in text:
                        expected = ('cache_mode=disposable-write-through cache_slots=1'
                                    if cache_path == cache and cache.exists() else 'optional cache disabled:')
                        assert expected in text, text
                        return
                    time.sleep(.1)
                raise RuntimeError('cache export readiness timeout')

            def stop(kill=False):
                global process
                if kill:
                    process.kill()  # no close of the client descriptor before the crash
                for fd in fds:
                    os.close(fd)
                fds.clear()
                if process:
                    if not kill:
                        process.terminate()
                    code = process.wait(timeout=60)
                    assert code == (-signal.SIGKILL if kill else 0), (root / 'daemon.log').read_text()
                    process = None
                for _ in range(300):
                    if all(not Path(f'/dev/ublkb{n}').exists() for n in (30, 31)):
                        return
                    time.sleep(.1)
                raise RuntimeError('cache export removal timeout')

            def opened(read_only=False, sync=False):
                fd = os.open(block, (os.O_RDONLY if read_only else os.O_RDWR) | os.O_DIRECT
                             | (os.O_DSYNC if sync else 0))
                fds.append(fd)
                return fd

            def io(fd, lba, data=None):
                with mmap.mmap(-1, 4096) as buf:
                    if data is not None:
                        buf[:] = data
                        assert os.pwrite(fd, buf, lba * 4096) == 4096
                        os.fsync(fd)
                    assert os.preadv(fd, [buf], lba * 4096) == 4096
                    return buf[:]

            try:
                for g, members in enumerate(groups):
                    for member in members:
                        run('native-member-create', member, 1, 12 if pooled else 6)
                    run('native-array-create', layout, f'cache-{g}', 10 if pooled else 5, *members)
                args = joined(groups)
                if pooled:
                    run('pool-create', 'cache-pool', *groups[0])
                    run('pool-add-group', *groups[0], '--new', *groups[1])
                    run('pool-volume-create', 'block', 5, *args)
                    run('pool-volume-create', 'data', 2, *args)
                    run('pool-block-create', 'block', 64, *args)
                else:
                    run('native-volume-create', 'block', 5, *args)
                    run('block-create', 'block', 64, *args)
                run('cache-file-create', cache, 1)
                start()
                check_writeback(block)
                fd = opened()
                oracle = [bytes([i + 71]) * 4096 for i in range(4)]
                for i, data in enumerate(oracle):
                    assert io(fd, i, data) == data
                assert io(fd, 0) == oracle[0]
                assert io(fd, 0) == oracle[0]
                # Corrupt the payload of the only cache slot (not HDD media).
                with cache.open('r+b', buffering=0) as c:
                    c.seek(8192 + 8192 + 4096 + 7)
                    c.write(b'\xff')
                    os.fsync(c.fileno())
                assert io(fd, 0) == oracle[0]
                # An attached cache returning short reads must disable itself.
                os.truncate(cache, 0)
                assert io(fd, 0) == oracle[0]
                oracle[1] = bytes([191]) * 4096
                assert io(fd, 1, oracle[1]) == oracle[1]
                fcntl.ioctl(fd, 0x1277, struct.pack('QQ', 2 * 4096, 4096))  # BLKDISCARD
                os.fsync(fd)
                oracle[2] = bytes(4096)
                stop()
                text = (root / 'daemon.log').read_text()
                stats = re.findall(r'cache_stats hits=(\d+) misses=(\d+) writes=(\d+) corrupt=(\d+) errors=(\d+) enabled=(\d+)', text)[-1]
                hits, misses, writes, corrupt, errors, enabled = map(int, stats)
                assert hits >= 2 and writes and corrupt >= 1 and errors >= 1 and not enabled, stats
                print(f"  cache stats: hits={hits} misses={misses} writes={writes} corrupt={corrupt} errors={errors} enabled={enabled}", flush=True)
                cache.unlink()
                start()  # Missing optional device cannot block HDD-only recovery.
                fd = opened()
                for i, data in enumerate(oracle):
                    assert io(fd, i) == data
                oracle[3] = bytes([223]) * 4096
                assert io(fd, 3, oracle[3]) == oracle[3]
                stop(kill=True)
                run('cache-file-create', cache, 1)
                start()
                fd = opened()
                for i, data in enumerate(oracle):
                    assert io(fd, i) == data
                # Lose a working cache and the daemon together. The last write
                # requests FUA via O_DSYNC, with no subsequent fsync or clean close.
                oracle[0] = bytes([224]) * 4096
                assert io(fd, 0, oracle[0]) == oracle[0]
                sync_fd = opened(sync=True)
                oracle[1] = bytes([225]) * 4096
                with mmap.mmap(-1, 4096) as buf:
                    buf[:] = oracle[1]
                    assert os.pwrite(sync_fd, buf, 4096) == 4096
                stop(kill=True)
                cache.unlink()
                start()
                fd = opened()
                for i, data in enumerate(oracle):
                    assert io(fd, i) == data
                stop()
                # Selecting an HDD member as cache must not write its bytes or
                # prevent its already-owned native backend from being exported.
                start(groups[0][0])
                fd = opened()
                for i, data in enumerate(oracle):
                    assert io(fd, i) == data
                stop()
                if pooled:
                    start(degraded=True)
                    fd = opened(True)
                    for i, data in enumerate(oracle):
                        assert io(fd, i) == data
                    stop()
                run('pool-block-gc' if pooled else 'block-gc', 'block', *args)
                run('pool-block-scrub' if pooled else 'block-scrub', 'block', *args)
                print(f'PASS {layout} {"paired pool" if pooled else "native block"}: one-slot hits, corruption fallback, '
                      'short-read loss, discard, FLUSH and O_DSYNC survived SIGKILL and complete cache removal, '
                      'foreign-role refusal and HDD-only scrub', flush=True)
            finally:
                if process is not None:
                    stop(kill=True)
                log.close()
