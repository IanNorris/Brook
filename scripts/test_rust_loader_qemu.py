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


Greeting = "Brook Rust inventory loader ready"
PanicStop = "Rust inventory loader panic"
InventoryStop = "No GOP framebuffer available"
BootTimeoutSeconds = 30
# In the #41 timeout OVMF was still at this exact terminal initialization
# prefix. Both successful variants on the same firmware emit this prefix
# followed by BdsDxe: loading/starting Boot... before entering the loader.
# Only a live guest stopped at this prefix is eligible for one fresh attempt.
# Any other bytes (including firmware boot progress), exit or loader failure
# remain a hard failure. A changed firmware prelude therefore fails closed.
PreBootSerial = (
    b"\x1b[2J\x1b[001;001H\x1b[=3h\x1b[2J\x1b[001;001H\x1b[2J\x1b[001;001H"
    b"\x1b[8;056;240t\x1b[2J\x1b[001;001H"
)


class FirmwareStartupStall(RuntimeError):
    """Timed out at the observed firmware-only terminal initialization."""


def qemu_command(disk, variables, serial):
    # Explicitly register the single SATA boot disk in fw_cfg. With an
    # implicit -drive OVMF had to discover its default boot option.
    # The loader-only fixture needs no hardware acceleration. Even explicit
    # boot order could not eliminate the pre-BDS stall under KVM, so use the
    # pinned QEMU's emulated CPU and a single TCG thread for firmware startup.
    return [
        "qemu-system-x86_64", "-machine", "q35", "-accel", "tcg,thread=single", "-cpu", "max",
        "-m", "512M", "-nodefaults", "-display", "none", "-no-reboot", "-nic", "none",
        "-drive", "if=pflash,format=raw,readonly=on,file=" + os.environ["OVMF_CODE"],
        "-drive", f"if=pflash,format=raw,file={variables}",
        "-drive", f"if=none,id=inventory,format=raw,file={disk}",
        "-device", "ide-hd,drive=inventory,bus=ide.0,bootindex=1",
        "-boot", "strict=on", "-serial", f"file:{serial}",
    ]


def check_serial(output, panic):
    stop = PanicStop if panic else InventoryStop
    unexpected = InventoryStop if panic else PanicStop
    if unexpected in output:
        raise RuntimeError(f"unexpected panic result: {output[-600:]}")
    if stop not in output:
        return False
    if output.count(Greeting) != 1 or output.index(Greeting) > output.index(stop):
        raise RuntimeError(f"missing or misplaced greeting: {output[-600:]}")
    return True


def boot_failure(output, returncode):
    if returncode is None and output == PreBootSerial:
        return FirmwareStartupStall(f"OVMF stalled before BDS boot selection: {output!r}")
    phase = "timed out" if returncode is None else f"exited ({returncode})"
    return RuntimeError(f"guest {phase}: {output[-600:] if output else 'no serial output'}")


def check_report(report):
    if not report.startswith(b"BRKBOOTV1\n") or not report.endswith(b"END\n"):
        raise RuntimeError("incomplete boot variable inventory")


def boot_once(loader, panic):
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
        start = time.monotonic()
        deadline = start + BootTimeoutSeconds
        with subprocess.Popen(qemu_command(disk, variables, serial)) as guest:
            try:
                while guest.poll() is None and time.monotonic() < deadline:
                    raw_output = serial.read_bytes() if serial.exists() else b""
                    if check_serial(raw_output.decode(errors="replace"), panic):
                        stop = PanicStop if panic else InventoryStop
                        print(f"{loader} OVMF serial: {raw_output[-600:]!r}", flush=True)
                        print(f"{loader}: {Greeting} -> {stop} ({time.monotonic() - start:.2f}s)", flush=True)
                        break
                    time.sleep(0.1)
                else:
                    output = serial.read_bytes() if serial.exists() else b""
                    raise boot_failure(output, guest.poll())
            finally:
                guest.terminate()
                try:
                    guest.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    guest.kill()
                    guest.wait()

        if not panic:
            report = subprocess.check_output(["mtype", "-i", disk, "::/RECOVERY/BOOTVARS.TXT"])
            check_report(report)
            print("Boot variable report saved", flush=True)


def boot(loader, panic):
    try:
        boot_once(loader, panic)
    except FirmwareStartupStall as stall:
        # No loader was observed entering the test. The first guest is stopped
        # and both its disk and variable store are gone; only this one narrowly
        # classified pre-test failure permits a second attempt.
        print(f"{loader}: {stall}; retrying once with fresh disk and variable store", flush=True)
        boot_once(loader, panic)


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
