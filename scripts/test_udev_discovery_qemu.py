#!/usr/bin/env python3
"""Check DRM enumeration and FIDO events using stock libudev in headless QEMU."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import time

from build_rtx_smoke_files import fat_write, stick_set
from test_rtx_smoke_qemu import Qmp
import test_usb_system_qemu as fixture


def wait_marker(guest, expected, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline and guest.process.poll() is None:
        if guest.serial.exists():
            log = guest.serial.read_text(errors="replace")
            if "UDEVQA.ELF: " in log or "KERNEL PANIC" in log:
                raise RuntimeError(f"Guest assertion or panic; see {guest.serial}")
            if expected in log:
                return
        time.sleep(0.1)
    raise RuntimeError(f"Missing {expected}; see {guest.serial}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("files", "store", "output", "kernel", "driver", "probe", "qemu", "operator-seed"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--render-node", default="/dev/dri/renderD128",
                        choices=("/dev/dri/renderD128", "/dev/dri/renderD129"))
    args = parser.parse_args()
    if (pgrep := shutil.which("pgrep")) and subprocess.run(
            [pgrep, "-x", "vmware-vmx"], stdout=subprocess.DEVNULL, check=False).returncode == 0:
        parser.error("Close Workstation before running QEMU")
    if "u2f-emulated" not in subprocess.check_output([args.qemu, "-device", "help"], text=True):
        parser.error("QEMU must support u2f-emulated")
    args.accel = "kvm"
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, mode=0o700)
    files = args.output / "files"
    shutil.copytree(args.files, files)
    kernel = files / "KERNEL/BROOK.ELF"
    shutil.copyfile(args.kernel, kernel)
    initrd = files / "INITRD.IMG"
    fat_write(initrd, "DRIVERS/virtio_gpu.mod", args.driver.read_bytes())
    fat_write(initrd, "BOOT/UDEVQA.ELF", args.probe.read_bytes())
    fat_write(initrd, "ETC/usb-hotplug", b"1\n")
    boot_script = subprocess.check_output(["mtype", "-i", initrd, "::/BOOT/INIT.RC"])
    fat_write(initrd, "BOOT/INIT.RC", boot_script + b"\nrun --console --uid 1000 /boot/UDEVQA.ELF\n")
    manifest_path = files / "manifest.json"
    manifest = json.loads(manifest_path.read_text())
    (files / "SET.BIN").write_bytes(stick_set(kernel.read_bytes(), initrd.read_bytes(), manifest["payload_id"]))
    for name in ("KERNEL/BROOK.ELF", "INITRD.IMG", "SET.BIN"):
        data = (files / name).read_bytes()
        manifest["files"][name] = {"bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()}
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n")
    args.files = files
    fixture.adopt_prebuilt(files)
    system, fallback = fixture.make_disks(args)
    guest = fixture.Guest(args, system, fallback, "guest")
    try:
        wait_marker(guest, "UDEV_READY", timeout=90)
        qmp = Qmp(guest.sock)
        qmp.call("device_add", driver="u2f-emulated", bus="usb.0", port="4.1", id="fido-1")
        wait_marker(guest, "UDEV_FIRST", timeout=30)
        qmp.call("device_del", id="fido-1")
        wait_marker(guest, "UDEV_REMOVED", timeout=30)
        qmp.call("device_add", driver="u2f-emulated", bus="usb.0", port="4.1", id="fido-2")
        wait_marker(guest, "UDEV_PASS", timeout=30)
        guest.attach()
        guest.restart()
    finally:
        guest.stop()
    print("Stock libudev enumerated DRM and received FIDO add/remove/add; clean restart completed.")


if __name__ == "__main__":
    main()
