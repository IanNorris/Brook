#!/usr/bin/env python3
"""Check POSIX and OFD record lock contention on a disposable ext2 guest volume."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time


ROOT = Path(__file__).resolve().parents[1]


def run(*args, **kwargs):
    subprocess.run(args, check=True, **kwargs)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--build", type=Path, default=ROOT / "build/release")
    parser.add_argument("--accel", choices=("kvm", "tcg"), default="kvm")
    args = parser.parse_args()
    if any(not os.environ.get(name) for name in ("MUSL_CC", "OVMF_CODE", "OVMF_VARS")):
        parser.error("run in nix-shell")
    output = args.output.resolve()
    output.mkdir(parents=True)
    guest = output / "LOCKWAIT.ELF"
    run(os.environ["MUSL_CC"], "-static", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
        ROOT / "src/tests/test_record_locks_guest/main.c", "-o", guest)
    probe = output / "probe"
    run(sys.executable, ROOT / "scripts/make_uefi_probe.py", "--build", args.build.resolve(),
        "--output", probe, "--display-width", "800", "--display-height", "600")
    initrd = probe / "payload/INITRD.IMG"
    startup = output / "INIT.RC"
    startup.write_text("set wm\nset vfb none\nkconsole\n"
                       "run --console --uid 0 /boot/LOCKWAIT.ELF /lockqa/.ref\n")
    run("mcopy", "-o", "-i", initrd, startup, "::BOOT/INIT.RC")
    run("mcopy", "-i", initrd, guest, "::BOOT/LOCKWAIT.ELF")
    disk = probe / "probe.raw"
    run("mcopy", "-o", "-i", f"{disk}@@1048576", initrd, "::INITRD.IMG")

    tree = output / "ext2-root"
    tree.mkdir()
    (tree / "BROOK.MNT").write_text("/lockqa\n")
    ext2 = output / "ext2.raw"
    with ext2.open("wb") as image:
        image.truncate(64 * 1024 * 1024)
    run("mkfs.ext2", "-q", "-F", "-b", "4096", "-d", tree, ext2)

    variables = output / "VARS.fd"
    shutil.copyfile(os.environ["OVMF_VARS"], variables)
    serial = output / "serial.log"
    command = [
        "qemu-system-x86_64", "-machine", "q35", "-accel", args.accel,
        "-cpu", "host" if args.accel == "kvm" else "max", "-smp", "4", "-m", "2048",
        "-nodefaults", "-display", "none", "-nic", "none", "-no-reboot",
        "-drive", f'if=pflash,format=raw,readonly=on,file={os.environ["OVMF_CODE"]}',
        "-drive", f"if=pflash,format=raw,file={variables}", "-device", "VGA",
        "-drive", f"if=none,id=boot,format=raw,snapshot=on,file={disk}",
        "-device", "ide-hd,bus=ide.0,drive=boot,bootindex=1",
        "-drive", f"if=none,id=ext2,format=raw,file={ext2}",
        "-device", "virtio-blk-pci,drive=ext2", "-serial", f"file:{serial}",
    ]
    with (output / "qemu.log").open("w") as log:
        vm = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + 90
            while time.monotonic() < deadline and vm.poll() is None:
                if serial.exists():
                    text = serial.read_text(errors="replace")
                    if any(failure in text for failure in ("Assertion failed", "PANIC_HEX:", "KERNEL PANIC")):
                        break
                    if "RECORD_LOCKS_DONE" in text:
                        print("\n".join(line for line in text.splitlines() if "RECORD_LOCKS" in line))
                        return
                time.sleep(.1)
            raise RuntimeError(f"Record-lock fixture did not pass; see {serial} and {log.name}")
        finally:
            if vm.poll() is None:
                vm.terminate()
                try:
                    vm.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    vm.kill()
                    vm.wait()


if __name__ == "__main__":
    main()
