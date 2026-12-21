#!/usr/bin/env python3
"""Boot the inventory and panic-test EFIs on disposable OVMF media (see rust/README.md)."""
import argparse
import fcntl
import hashlib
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


def check(inventory, panic_test):
    with open("/tmp/brook-qemu.lock", "a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        boot(inventory, False)
        boot(panic_test, True)


def build_variant(root, scratch, panic):
    build = scratch / ("panic" if panic else "inventory")
    subprocess.run([
        "cmake", "-S", root / "src/bootloader", "-B", build, "-G", "Ninja",
        f"-DCMAKE_TOOLCHAIN_FILE={root}/cmake/toolchains/uefi-x86_64-clang.cmake",
        f"-DBROOK_ROOT={root}", "-DCMAKE_BUILD_TYPE=Release",
        "-DBROOK_BUILD_BOOT_INVENTORY=ON",
        "-DBROOK_INVENTORY_PANIC_TEST=" + ("ON" if panic else "OFF"),
    ], check=True)
    subprocess.run(["cmake", "--build", build, "--parallel", "8", "--target", "bootloader_inventory"],
                   check=True)
    loader = build / "BROOKINV.efi"
    with loader.open("rb") as file:
        digest = hashlib.file_digest(file, "sha256").hexdigest()
    print(f"{build.name} BROOKINV.efi SHA256 {digest}", flush=True)
    return loader


def build_and_check(root):
    # Build only the inventory target in fresh directories, including separate
    # Cargo artifacts for the forced-panic feature. Release the build lock
    # before taking the existing QEMU lock for the two disposable boots.
    with tempfile.TemporaryDirectory(prefix="brook-loader-inventory-") as directory:
        scratch = Path(directory)
        with open("/tmp/brook-build.lock", "a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            inventory = build_variant(root, scratch, False)
            panic_test = build_variant(root, scratch, True)
        check(inventory, panic_test)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", action="store_true", help="build both fixtures in fresh directories first")
    parser.add_argument("inventory", type=Path, nargs="?")
    parser.add_argument("panic_test", type=Path, nargs="?")
    args = parser.parse_args()
    if args.build:
        if args.inventory is not None or args.panic_test is not None:
            parser.error("--build takes no EFI paths")
        build_and_check(Path(__file__).resolve().parents[1])
    else:
        if args.inventory is None or args.panic_test is None:
            parser.error("supply both EFI paths or --build")
        check(args.inventory, args.panic_test)
