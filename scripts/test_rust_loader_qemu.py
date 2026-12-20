#!/usr/bin/env python3
"""Boot the inventory and panic-test EFIs on disposable OVMF media (see rust/README.md)."""
import argparse
import fcntl
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time


def boot(loader, panic):
    with tempfile.TemporaryDirectory() as directory:
        scratch = Path(directory)
        disk = scratch / "inventory.img"
        variables = scratch / "vars.fd"
        serial = scratch / "serial.log"
        shutil.copyfile(os.environ["OVMF_VARS"], variables)
        with disk.open("wb") as image:
            image.truncate(64 * 1024 * 1024)
        subprocess.run(["mformat", "-i", disk, "::"], check=True)
        subprocess.run(["mmd", "-i", disk, "::/EFI", "::/EFI/BOOT", "::/RECOVERY"], check=True)
        subprocess.run(["mcopy", "-i", disk, loader, "::/EFI/BOOT/BOOTX64.EFI"], check=True)
        # ConOut goes to the serial console. Without a display Brook stops
        # after inventory, before trying to load a kernel.
        command = [
            "qemu-system-x86_64", "-machine", "q35", "-accel", "kvm", "-cpu", "host",
            "-m", "512M", "-nodefaults", "-display", "none", "-no-reboot", "-nic", "none",
            "-drive", "if=pflash,format=raw,readonly=on,file=" + os.environ["OVMF_CODE"],
            "-drive", f"if=pflash,format=raw,file={variables}",
            "-drive", f"format=raw,file={disk}", "-serial", f"file:{serial}",
        ]
        greeting = "Brook Rust inventory loader ready"
        failure = "Rust inventory loader panic"
        stop = failure if panic else "No GOP framebuffer available"
        deadline = time.monotonic() + 30
        with subprocess.Popen(command) as guest:
            try:
                while guest.poll() is None and time.monotonic() < deadline:
                    output = serial.read_text(errors="replace") if serial.exists() else ""
                    if stop in output:
                        if output.count(greeting) != 1 or output.index(greeting) > output.index(stop):
                            raise RuntimeError(f"missing or misplaced greeting: {output[-600:]}")
                        if (failure in output) != panic:
                            raise RuntimeError(f"unexpected panic result: {output[-600:]}")
                        print(f"{loader}: {greeting} -> {stop}", flush=True)
                        break
                    time.sleep(0.1)
                else:
                    raise RuntimeError(f"guest exited or timed out: {serial.read_bytes()[-600:] if serial.exists() else 'no serial output'}")
            finally:
                guest.terminate()
                guest.wait(timeout=10)

        if not panic:
            report = subprocess.check_output(["mtype", "-i", disk, "::/RECOVERY/BOOTVARS.TXT"])
            if not report.startswith(b"BRKBOOTV1\n") or not report.endswith(b"END\n"):
                raise RuntimeError("incomplete boot variable inventory")
            print("Boot variable report saved", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("inventory", type=Path)
    parser.add_argument("panic_test", type=Path)
    args = parser.parse_args()
    with open("/tmp/brook-qemu.lock", "a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        boot(args.inventory, False)
        boot(args.panic_test, True)
