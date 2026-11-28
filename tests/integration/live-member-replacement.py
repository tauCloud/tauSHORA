#!/usr/bin/env python3
"""Planned pool replacement on fresh file members in the designated QEMU VM."""
from concurrent.futures import ThreadPoolExecutor
from itertools import combinations, product
import json
import mmap
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

assert os.geteuid() == 0
assert Path('/etc/taushora-disposable-vm').is_file()
assert Path('/sys/class/dmi/id/sys_vendor').read_text().strip() == 'QEMU'
cli, daemon = [str(Path(p).resolve(strict=True)) for p in sys.argv[1:3]]
device = Path('/dev/ublkb29')
paired = os.environ.get('TAUSHORA_MEMBER_PAIRED') == '1'
ids = (28, 29) if paired else (29,)
assert all(not Path(f'/dev/ublk{k}{i}').exists() for i in ids for k in ('b', 'c'))
print(f'paired_zoned_block={paired}', flush=True)
subprocess.run(['modprobe', 'ublk_drv'], check=True)


def call(*args, ok=True):
    r = subprocess.run([cli, *map(str, args)], capture_output=True, timeout=180)
    if ok and r.returncode:
        raise RuntimeError(f'{args[0]}: {r.stderr.decode()}')
    if not ok:
        assert r.returncode, f'unexpected success: {args[0]}'
    return r.stdout


def joined(groups):
    return [str(p) for i, group in enumerate(groups) for p in (['--group'] if i else []) + group]


def direct(fd, lba, value=None):
    with mmap.mmap(-1, 4096) as buf:
        if value is None:
            assert os.preadv(fd, [buf], lba*4096) == 4096
        else:
            buf[:] = bytes([value])*4096
            assert os.pwrite(fd, buf, lba*4096) == 4096
        return buf[:]


for layout, width, parity in [('mirror', 2, 1), ('raid5', 3, 1), ('raid6', 4, 2)]:
    with tempfile.TemporaryDirectory(prefix='tau-member-', dir='/var/tmp') as tmp:
        root = Path(tmp)
        groups = [[root/f'g{g}-m{i}' for i in range(width)] for g in range(2)]
        current = [list(g) for g in groups]
        socket = root/'admin'
        log_path = root/'daemon.log'
        log = log_path.open('w+')
        process, fd, zoned_fd = None, None, None
        workers = ThreadPoolExecutor(max_workers=3)

        def status():
            return json.loads(call('admin', socket, 'status'))

        def detail(group):
            return json.loads(call('admin', socket, 'group-status', group))

        def admin(command, *args, sequence=None, ok=True):
            sequence = status()['sequence'] if sequence is None else sequence
            data = call('admin', socket, command, sequence, *args, ok=ok)
            return json.loads(data) if ok else None

        def start():
            global process, fd, zoned_fd
            mode = ['--pool-xfs', 'data', 'block'] if paired else ['--pool-block', 'block']
            process = subprocess.Popen([daemon, '--disposable-vm', str(ids[0]), '--control', str(socket),
                                        *mode, *joined(groups)], stdout=log, stderr=subprocess.STDOUT)
            for _ in range(900):
                assert process.poll() is None, log_path.read_text()
                if socket.exists() and f'pid={process.pid}\n' in log_path.read_text():
                    fd = os.open(device, os.O_RDWR | os.O_DIRECT)
                    if paired:
                        zoned_fd = os.open('/dev/ublkb28', os.O_RDWR | os.O_DIRECT)
                    return
                time.sleep(.1)
            raise TimeoutError('replacement export readiness')

        def stop(kill=False):
            global process, fd, zoned_fd
            if fd is not None:
                os.close(fd); fd = None
            if zoned_fd is not None:
                os.close(zoned_fd); zoned_fd = None
            process.kill() if kill else process.terminate()
            code = process.wait(timeout=90)
            assert kill or code == 0, log_path.read_text()
            process = None
            for _ in range(300):
                if all(not Path(f'/dev/ublkb{i}').exists() for i in ids):
                    break
                time.sleep(.1)
            else:
                raise TimeoutError('replacement export removal')
            if kill:
                assert socket.is_socket()
                socket.unlink()
            else:
                assert not socket.exists()

        try:
            for g, members in enumerate(groups):
                for member in members:
                    call('native-member-create', member, 1, 12)
                call('native-array-create-paged', layout, f'group-{g}', 10, *members)
            call('pool-create', 'replacement', *groups[0])
            call('pool-add-group', *groups[0], '--new', *groups[1])
            call('pool-volume-create', 'block', 5, *joined(groups))
            call('pool-block-create-checkpointed', 'block', 128, *joined(groups))
            if paired:
                call('pool-volume-create', 'data', 2, *joined(groups))
            start()
            for lba in range(128):
                direct(fd, lba, 31)
            os.fsync(fd)
            original = status()
            if paired:
                extents = json.loads(call('admin', socket, 'extents', 'data', 0, 2))['extents']
                assert {x['group'] for x in extents} == {0, 1}, 'fixture needs one data zone per group'
                zone_lbas = original['groups'][0]['zone_sectors']//8
                for z in range(2):
                    direct(zoned_fd, z*zone_lbas, 37)
                os.fsync(zoned_fd)
            for target in (0, 1):
                group = original['groups'][target]['id']
                before = detail(group)
                candidates = [root/f'replacement-{target}-{i}' for i in range(parity)]
                args = []
                for slot, candidate in enumerate(candidates):
                    call('native-member-create', candidate, 1, 16)
                    args.extend([slot, before['members'][slot]['member'], candidate])
                admin('member-replace', group, *args, sequence=original['sequence']+1, ok=False)
                admin('member-replace', group, 0, 'stale-member', candidates[0], ok=False)
                job = admin('member-replace', group, *args)['rebuild']
                assert job and len(job['targets']) == parity
                epoch = job['epoch']
                groups[target].extend(candidates)
                for i, candidate in enumerate(candidates):
                    current[target][i] = candidate
                if paired:
                    # Submit during enrollment, before metadata/index fencing
                    # has cleared. The same daemon must defer and later serve
                    # mutations without poisoning either volume.
                    outside = next(i for i, x in enumerate(extents) if x['group'] != target)
                    native_write = workers.submit(direct, zoned_fd, outside*zone_lbas+1, 43+target)
                    block_write = workers.submit(direct, fd, 0, 47+target)
                    assert native_write.result(timeout=180) == bytes([43+target])*4096
                    assert block_write.result(timeout=180) == bytes([47+target])*4096
                    os.fsync(zoned_fd); os.fsync(fd)
                    assert detail(group)['rebuild'], 'enrollment traffic must overlap active rebuild'
                # Enrollment/index preparation may temporarily fence writes.
                # Pause after native enrollment becomes writable. Paired mode
                # first waits for the enrollment-time foreground writes.
                deadline = time.monotonic()+180
                while True:
                    state = detail(group)
                    assert state['rebuild'], 'replacement completed before pause coverage'
                    r = subprocess.run([cli, 'admin', str(socket), 'member-pause', str(original['sequence']), group, str(epoch)], capture_output=True)
                    if not r.returncode:
                        assert json.loads(r.stdout)['rebuild']['paused']
                        break
                    assert time.monotonic() < deadline, r.stderr.decode()
                    time.sleep(.05)
                admin('member-pause', group, epoch+1, ok=False)
                assert direct(fd, 127) == bytes([31])*4096
                stop(kill=True)
                start()
                assert detail(group)['rebuild']['paused'], 'persistent pause lost on reassembly'
                assert direct(fd, 127) == bytes([31])*4096
                if paired:
                    assert direct(fd, 0) == bytes([47+target])*4096
                    assert direct(zoned_fd, outside*zone_lbas+1) == bytes([43+target])*4096
                admin('member-resume', group, epoch)
                value = 53+target

                def writes():
                    for i in range(32):
                        direct(fd, i, value)
                    os.fsync(fd)

                future = workers.submit(writes)
                deadline = time.monotonic()+300
                reads = 0
                while detail(group)['rebuild']:
                    assert direct(fd, 127) == bytes([31])*4096
                    reads += 1
                    assert process.poll() is None and time.monotonic() < deadline, log_path.read_text()
                future.result(timeout=90)
                assert reads, 'no read overlapped active rebuild'
                for i in range(32):
                    assert direct(fd, i) == bytes([value])*4096
                admin('member-replace', group, *args, ok=False)
                admin('member-resume', group, epoch, ok=False)
                assert status()['sequence'] == original['sequence']
                print(f'{layout} group {target}: pause/SIGKILL/reassembly/resume, concurrent writes/flush and {reads} reads PASS', flush=True)
            stop()
            call('pool-scrub', *joined(current))
            losses = [list(combinations(range(width), parity)) for _ in current]
            count = 0
            for missing in product(*losses):
                survivors = [[p for i, p in enumerate(g) if i not in lost] for g, lost in zip(current, missing)]
                assert call('pool-block-read', 'block', 0, 32, *joined(survivors)) == bytes([54])*(32*4096)
                assert call('pool-block-read', 'block', 127, 1, *joined(survivors)) == bytes([31])*4096
                if paired:
                    for z, extent in enumerate(extents):
                        assert call('pool-read', 'data', z*zone_lbas*8, 8, *joined(survivors)) == bytes([37])*4096
                        value = 43+(1-extent['group'])
                        assert call('pool-read', 'data', (z*zone_lbas+1)*8, 8, *joined(survivors)) == bytes([value])*4096
                count += 1
            print(f'PASS {layout}: both pool groups replaced, maximum-loss independent combinations={count}, HDD-only v3 map and native checksum scrub', flush=True)
        except BaseException:
            print(log_path.read_text(), flush=True)
            raise
        finally:
            if process is not None:
                stop(kill=True)
            workers.shutdown(wait=True)
            log.close()
