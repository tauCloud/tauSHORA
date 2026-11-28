#!/usr/bin/env python3
"""Grow mounted Btrfs or native zoned XFS through live pool range exports in QEMU."""
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import threading
import time

assert os.geteuid() == 0
assert Path('/etc/taushora-disposable-vm').is_file()
assert Path('/sys/class/dmi/id/sys_vendor').read_text().strip() == 'QEMU'
# A guest-wide scheduled xfs_scrub can otherwise retain the test filesystem
# in its own mount namespace after this process unmounts it for reassembly.
os.unshare(os.CLONE_NEWNS)
subprocess.run(['mount', '--make-rprivate', '/'], check=True)
cli, daemon = [str(Path(p).resolve()) for p in sys.argv[1:3]]
fs, layout = sys.argv[3:5]
assert fs in ('btrfs', 'btrfs-add', 'xfs')
add_device = fs == 'btrfs-add'
if fs != 'xfs':
    assert os.uname().release.startswith('6.12.')
width = {'mirror': 2, 'raid5': 3, 'raid6': 4}[layout]
zone_mib = 64 if layout == 'mirror' else 32
for i in (28, 29, 30):
    assert not Path(f'/dev/ublkb{i}').exists() and not Path(f'/dev/ublkc{i}').exists()
subprocess.run(['modprobe', 'ublk_drv'], check=True)


def run(*args, timeout=600, quiet=False, **kwargs):
    result = subprocess.run(list(map(str, args)), check=True, timeout=timeout, stdout=subprocess.PIPE if quiet else None, **kwargs)
    return result.stdout


def call(*args):
    return run(cli, *args, quiet=True)


def digest(path):
    with path.open('rb') as source:
        return hashlib.file_digest(source, 'sha256').hexdigest()


with tempfile.TemporaryDirectory(prefix='tau-live-fs-', dir='/var/tmp') as tmp:
    root = Path(tmp); mnt = root/'mount'; mnt.mkdir(); socket = root/'admin'
    groups = [[root/f'g{g}-m{m}' for m in range(width)] for g in range(2)]
    dm = 'tau-live-' + str(os.getpid()); mapped = Path('/dev/mapper')/dm
    assert not mapped.exists()
    process = None; mounted = False; mapped_created = False
    stop_writer = threading.Event(); writer_ready = threading.Event()
    workers = ThreadPoolExecutor(max_workers=1)
    log_path = root/'daemon.log'; log = log_path.open('w+')
    xfs = Path('/home/lab/xfsprogs-6.15.0')

    def joined(members):
        return [str(p) for n, g in enumerate(members) for p in (['--group'] if n else []) + g]

    def status():
        return json.loads(call('admin', socket, 'status'))

    def admin(command, *args):
        return json.loads(call('admin', socket, command, status()['sequence'], *args))

    def start(members):
        global process
        mode = ['--pool-xfs', 'data', 'metadata'] if fs == 'xfs' else ['--pool', 'data']
        process = subprocess.Popen([daemon, '--disposable-vm', '28', '--control', str(socket), *mode, *joined(members)], stdout=log, stderr=subprocess.STDOUT)
        for _ in range(6000):
            assert process.poll() is None, 'export startup failed'
            if socket.exists():
                return
            time.sleep(.1)
        raise TimeoutError('export startup')

    def mount_fs():
        global mounted
        if fs != 'xfs':
            options = 'compress=no,nodiscard' + (',device=/dev/ublkb30' if add_device and Path('/dev/ublkb30').exists() else '')
            run('mount', '-o', options, mapped, mnt)
        else:
            run('mount', '-t', 'xfs', '-o', f'rtdev={mapped}', '/dev/ublkb29', mnt)
        mounted = True

    def unmount():
        global mounted
        run('umount', mnt); mounted = False

    def stop(kill=False):
        global process
        if kill:
            process.kill()
        else:
            process.terminate()
        code = process.wait(timeout=90); process = None
        assert kill or code == 0
        for _ in range(900):
            if all(not Path(f'/dev/ublkb{i}').exists() for i in (28,29,30)):
                break
            time.sleep(.1)
        else:
            raise TimeoutError('export removal')
        if kill:
            # A later full-volume export does not reuse the old tail ID. Remove
            # this experiment's confirmed-dead registrations explicitly.
            for i in (28,29,30) if fs == 'xfs' else (28,30):
                if Path(f'/dev/ublkc{i}').exists():
                    run(daemon, '--disposable-vm', i, '--delete-dead')
            assert socket.is_socket(); socket.unlink()

    def create_mapping(sectors):
        global mapped_created
        run('dmsetup', 'create', dm, input=f'0 {sectors} linear /dev/ublkb28 0\n'.encode())
        mapped_created = True

    def remove_mapping():
        global mapped_created
        run('dmsetup', 'remove', '--retry', dm); mapped_created = False

    def writer():
        count = 0
        with (mnt/'concurrent').open('wb') as output:
            while not stop_writer.is_set() or count < 32:
                output.write(bytes([count % 251])*4096); output.flush(); os.fsync(output.fileno())
                count += 1; writer_ready.set(); time.sleep(.02)
        return count

    try:
        run('uname', '-a')
        for g, members in enumerate(groups):
            for member in members:
                call('native-member-create', member, zone_mib, 50 if fs == 'xfs' else 34)
            call('native-array-create-paged', layout, f'group{g}', 48 if fs == 'xfs' else 32, *members)
        call('pool-create', 'filesystem', *groups[0])
        if fs == 'xfs':
            call('pool-volume-create', 'metadata', 22, *groups[0])
            call('pool-block-create-paged', 'metadata', 131072, *groups[0])
        call('pool-volume-create', 'data', 16, *groups[0])
        start([groups[0]]); initial_pid = process.pid
        before = status()
        old_extents = json.loads(call('admin', socket, 'extents', 'data', 0, 16))['extents']
        create_mapping(2097152)
        if fs != 'xfs':
            run('mkfs.btrfs', '-f', '-O', 'zoned', mapped)
        else:
            run(xfs/'mkfs/mkfs.xfs', '-f', '-r', f'rtdev={mapped},zoned=1', '/dev/ublkb29')
        mount_fs()
        with (mnt/'preserved').open('wb') as output:
            output.write(bytes(range(256))*4096); output.flush(); os.fsync(output.fileno())
        preserved = digest(mnt/'preserved')
        pending = workers.submit(writer); assert writer_ready.wait(120)
        enrolled = admin('group-add', *groups[1])
        if add_device:
            admin('volume-create', 'extension', 16, enrolled['groups'][1]['id'])
            grown = admin('range-export', 'extension', 0, 16, 30)
        else:
            grown = admin('grow-export', 'data', 16, 30)
        assert process.pid == initial_pid and process.poll() is None and mounted
        assert grown['exports'][0]['zones'] == 16 and grown['exports'][-1]['first_zone'] == (0 if add_device else 16)
        assert Path('/sys/block/ublkb28/queue/nr_zones').read_text().strip() == '16'
        assert Path('/sys/block/ublkb30/queue/nr_zones').read_text().strip() == '16'
        after_extents = json.loads(call('admin', socket, 'extents', 'data', 0, 32))['extents']
        assert after_extents[:16] == old_extents
        if add_device:
            assert len(after_extents) == 16
            new_extents = json.loads(call('admin', socket, 'extents', 'extension', 0, 16))['extents']
            assert len(new_extents) == 16 and all(e['group'] == 1 for e in new_extents)
        else:
            assert len(after_extents) == 32 and all(e['group'] == 1 for e in after_extents[16:])
        old_uuid = next(v['uuid'] for v in before['volumes'] if v['name'] == 'data')
        assert next(v['uuid'] for v in grown['volumes'] if v['name'] == 'data') == old_uuid
        if fs == 'xfs':
            assert next(v for v in before['volumes'] if v['name']=='metadata') == next(v for v in grown['volumes'] if v['name']=='metadata')
        if add_device:
            run('btrfs', 'device', 'add', '/dev/ublkb30', mnt)
            assert run('blockdev', '--getsz', mapped, quiet=True).strip() == b'2097152'
            report = run('btrfs', 'filesystem', 'show', '--raw', mnt, quiet=True)
            assert b'Total devices 2' in report
            print(report.decode(), flush=True)
        else:
            run('dmsetup', 'suspend', dm)
            try:
                run('dmsetup', 'reload', dm, input=b'0 2097152 linear /dev/ublkb28 0\n2097152 2097152 linear /dev/ublkb30 0\n')
            finally:
                run('dmsetup', 'resume', dm)
            assert run('blockdev', '--getsz', mapped, quiet=True).strip() == b'4194304'
            device = mapped.stat().st_rdev
            assert Path(f'/sys/dev/block/{os.major(device)}:{os.minor(device)}/queue/nr_zones').read_text().strip() == '32'
        if fs == 'btrfs':
            run('btrfs', 'filesystem', 'resize', 'max', mnt)
        elif fs == 'xfs':
            run(xfs/'growfs/xfs_growfs', '-r', mnt)
        stop_writer.set(); count = pending.result(timeout=300)
        assert (mnt/'concurrent').read_bytes() == b''.join(bytes([i % 251])*4096 for i in range(count))
        assert digest(mnt/'preserved') == preserved
        route = 'two stable 16-zone volumes / Btrfs device add' if add_device else '16+16 physical export zones / 32 dm zones'
        print(f'LIVE: {fs} {layout}, same daemon pid={initial_pid}, mounted throughout enrollment/growth, {count} foreground fsync writes, {route}', flush=True)
        chunk = random.Random(83271).randbytes(1024*1024); expected = hashlib.sha256()
        with (mnt/'expanded').open('wb') as output:
            for i in range(1025):
                output.write(chunk); expected.update(chunk)
                if i % 128 == 0: print(f'expanded payload: {i+1} MiB', flush=True)
            output.flush(); os.fsync(output.fileno())
        hashes = {}
        for name in ('preserved','concurrent','expanded'):
            print(f'Verify before restart: {name}', flush=True)
            hashes[name] = digest(mnt/name)
        assert hashes['expanded'] == expected.hexdigest()
        unmount(); remove_mapping(); stop(kill=True)
        print('Reassemble after SIGKILL', flush=True)
        start(groups)
        if add_device:
            admin('range-export', 'extension', 0, 16, 30)
        create_mapping(2097152 if add_device else 4194304); mount_fs()
        for name, checksum in hashes.items():
            print(f'Verify after restart: {name}', flush=True)
            assert digest(mnt/name) == checksum, f'recovered hash mismatch: {name}'
        unmount(); remove_mapping(); stop()
        if fs == 'xfs':
            call('pool-block-scrub', 'metadata', *joined(groups))
        else:
            call('pool-scrub', *joined(groups))
        print(f'PASS: {fs} live {layout}; mounted group enrollment, {route}, concurrent fsync, 1025 MiB beyond old capacity, SIGKILL/reassembly and full payload hashes; paged HDD indexes', flush=True)
    except BaseException:
        print(log_path.read_text(), file=sys.stderr, flush=True)
        raise
    finally:
        stop_writer.set()
        if mounted:
            run('umount', mnt)
        if mapped_created:
            remove_mapping()
        if process is not None and process.poll() is None:
            process.terminate()
            try: process.wait(timeout=90)
            except subprocess.TimeoutExpired: process.kill(); process.wait(timeout=30)
        workers.shutdown(wait=True); log.close()
