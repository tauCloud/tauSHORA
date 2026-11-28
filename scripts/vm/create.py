#!/usr/bin/env python3
"""Create and boot a disposable Debian cloud-image VM without host root."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess


def run(*command):
    subprocess.run(command, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--sha512", required=True, help="Expected official image digest")
    parser.add_argument("--directory", type=Path, required=True, help="New VM working directory")
    parser.add_argument("--port", type=int, default=22228)
    args = parser.parse_args()
    if not 1024 <= args.port <= 65535:
        parser.error("port must be 1024..65535")
    image = args.image.resolve(strict=True)
    with image.open("rb") as source:
        digest = hashlib.file_digest(source, "sha512").hexdigest()
    if digest != args.sha512.lower():
        parser.error("image SHA512 does not match; nothing was booted")
    for tool in ("qemu-img", "qemu-system-x86_64", "ssh-keygen", "xorriso"):
        if not shutil.which(tool):
            parser.error(f"missing tool: {tool}")
    directory = args.directory.resolve()
    if "," in str(directory) or "," in str(image):
        parser.error("QEMU image/directory paths must not contain commas")
    directory.mkdir(mode=0o700, parents=True, exist_ok=False)
    run("ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(directory / "id_ed25519"))
    key = (directory / "id_ed25519.pub").read_text().strip()
    (directory / "user-data").write_text("""#cloud-config
hostname: taushora-lab
users:
  - name: lab
    sudo: ALL=(ALL) NOPASSWD:ALL
    shell: /bin/bash
    ssh_authorized_keys:
      - """ + key + """
ssh_pwauth: false
write_files:
  - path: /etc/taushora-disposable-vm
    content: 'Disposable tauSHORA QEMU acceptance guest'
package_update: true
packages:
  - linux-image-amd64
  - g++
  - make
  - liburing-dev
  - btrfs-progs
  - xfsprogs
  - fio
  - dmsetup
  - kmod
runcmd:
  - [touch, /var/tmp/taushora-ready]
""")
    (directory / "meta-data").write_text("instance-id: taushora-lab\nlocal-hostname: taushora-lab\n")
    run("xorriso", "-as", "mkisofs", "-quiet", "-output", str(directory / "seed.iso"),
        "-volid", "cidata", "-joliet", "-rock", str(directory / "user-data"), str(directory / "meta-data"))
    run("qemu-img", "create", "-f", "qcow2", "-F", "qcow2", "-b", str(image), str(directory / "work.qcow2"), "12G")
    command = ["qemu-system-x86_64", "-machine", "q35,accel=tcg", "-cpu", "max", "-smp", "2", "-m", "2048",
               "-drive", f"file={directory / 'work.qcow2'},if=virtio,format=qcow2",
               "-drive", f"file={directory / 'seed.iso'},media=cdrom,readonly=on",
               "-netdev", f"user,id=net0,hostfwd=tcp:127.0.0.1:{args.port}-:22",
               "-device", "virtio-net-pci,netdev=net0", "-display", "none",
               "-serial", f"file:{directory / 'serial.log'}",
               "-monitor", f"unix:{directory / 'monitor.sock'},server,nowait",
               "-pidfile", str(directory / "qemu.pid"), "-daemonize"]
    # QEMU -drive and -monitor have their own comma-delimited syntax.
    run(*command)
    (directory / "manifest.json").write_text(json.dumps({"image": str(image), "sha512": digest, "command": command}, indent=2) + "\n")
    print(f"VM started; serial log: {directory / 'serial.log'}")
    print(f"SSH: lab@127.0.0.1 port {args.port}, key {directory / 'id_ed25519'}")


if __name__ == "__main__":
    main()
