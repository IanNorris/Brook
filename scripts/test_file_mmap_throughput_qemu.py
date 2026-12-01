#!/usr/bin/env python3
"""Measure concurrent small file mappings at random offsets in a sparse ext2 file."""

import argparse
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]


def run(*args, **kwargs):
    subprocess.run(args, check=True, **kwargs)


def count_mutex_waits(kernel, lines):
    """Translate sampled PCs using the running ELF, even with a stale embedded map."""
    image = kernel.read_bytes()
    header = struct.unpack_from("<16sHHIQQQIHHHHHH", image)
    if header[0][:6] != b"\x7fELF\x02\x01":
        raise ValueError("Expected the little-endian ELF64 guest kernel")
    segments = [struct.unpack_from("<IIQQQQQQ", image, header[5] + n * header[9])
                for n in range(header[10])]

    def offset(address):
        return next(start + address - base for kind, _, start, base, _, size, _, _ in segments
                    if kind == 1 and base <= address < base + size)

    symbols = {}
    for line in subprocess.check_output(["nm", "-S", kernel], text=True).splitlines():
        parts = line.split()
        if len(parts) == 4:
            symbols[parts[3]] = (int(parts[0], 16), int(parts[1], 16))

    def symbol_range(symbol):
        start, size = symbols[symbol]
        return range(start, start + size)

    mutex = symbol_range("_ZN5brook10KMutexLockEPNS_6KMutexE")
    rwlocks = [symbol_range(f"_ZN5brook{len(name)}{name}EPNS_7KRwLockE")
               for name in ("KRwLockReadLock", "KRwLockWriteLock")]
    table, table_size = symbols["_ZN5brook15g_ksymAddrTableE"]
    kernel_map = {}
    for entry in range(offset(table), offset(table) + table_size, 16):
        address, name_address = struct.unpack_from("<QQ", image, entry)
        start = offset(name_address)
        # ProcWaitShortSymbol strips the argument list before adding +0x...
        name = image[start:image.index(0, start)].decode().split("(", 1)[0]
        kernel_map.setdefault(name, []).append(address)

    mutex_samples = rwlock_samples = 0
    for line in lines:
        if not line.startswith("MMAP_WAIT samples="):
            continue
        count, _, wait = line.removeprefix("MMAP_WAIT samples=").partition(" site=")
        label = wait.partition(" ")[2]
        name, _, displacement = label.partition("+0x")
        if label.startswith("0x"):
            addresses = [int(label, 16)]
        elif displacement:
            addresses = [base + int(displacement, 16) for base in kernel_map.get(name, [])]
        else:
            addresses = []
        if len(addresses) == 1:
            if addresses[0] in mutex:
                mutex_samples += int(count)
            elif any(addresses[0] in lock for lock in rwlocks):
                rwlock_samples += int(count)
    return mutex_samples, rwlock_samples


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--build", type=Path, default=ROOT / "build/release")
    parser.add_argument("--accel", choices=("kvm", "tcg"), default="kvm")
    parser.add_argument("--threads", type=int, choices=range(1, 9), default=3)
    parser.add_argument("--iterations", type=int, default=100000)
    parser.add_argument("--max-pages", type=int, choices=range(1, 33), default=1)
    parser.add_argument("--no-touch", action="store_true")
    parser.add_argument("--mixed-protect", action="store_true",
                        help="mix anonymous and file mmap/mprotect/munmap with other mapped inodes")
    parser.add_argument("--check-remap", action="store_true")
    parser.add_argument("--transport", choices=("virtio", "usb"), default="usb")
    parser.add_argument("--timeout", type=float, default=900)
    args = parser.parse_args()
    if args.iterations <= 0 or args.timeout <= 0:
        parser.error("iterations and timeout must be positive")
    if args.accel == "kvm" and subprocess.run(["pgrep", "-x", "vmware-vmx"]).returncode == 0:
        parser.error("Workstation is running")
    output = args.output.resolve()
    output.mkdir(parents=True)
    guest = output / "MMAPQA.ELF"
    run(os.environ["MUSL_CC"], "-static", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", "-pthread",
        ROOT / "src/tests/test_file_mmap_guest/main.c", "-o", guest)
    kernel = args.build / "kernel/BROOK.elf"
    probe = output / "probe"
    drivers = ["--driver", "xhci"] if args.transport == "usb" else []
    run(sys.executable, ROOT / "scripts/make_uefi_probe.py", "--build", args.build,
        "--output", probe, "--display-width", "800", "--display-height", "600", *drivers,
        env=dict(os.environ, BROOK_INITRD_KIB="8192"))
    initrd = probe / "payload/INITRD.IMG"
    marker = output / "volatile-desktop"
    marker.write_text("1\n")
    startup = output / "INIT.RC"
    startup.write_text("set wm\nset vfb none\nsched eevdf\nkconsole\n"
                       f"run --console --uid 1000 /boot/MMAPQA.ELF "
                       f"{args.threads} {args.iterations} {int(not args.no_touch)} {args.max_pages} "
                       f"{int(args.check_remap)} {int(args.mixed_protect)}\n")
    for path, name in ((marker, "ETC/volatile-desktop"), (startup, "BOOT/INIT.RC"),
                       (guest, "BOOT/MMAPQA.ELF")):
        run("mcopy", "-o", "-i", initrd, path, f"::{name}")
    disk = probe / "probe.raw"
    run("mcopy", "-o", "-i", f"{disk}@@1048576", initrd, "::INITRD.IMG")

    tree = output / "ext2-root"
    tree.mkdir()
    (tree / "BROOK.MNT").write_text("/mmapdata\n")
    (tree / "ASSET.PAK").write_bytes(b"M")
    if args.mixed_protect:
        for i in range(32):
            (tree / f"OTHER-{i:02}.PAK").write_bytes(b"O")
    ext2 = output / "ext2.raw"
    with ext2.open("wb") as image:
        image.truncate(256 * 1024 * 1024)
    run("mkfs.ext2", "-q", "-F", "-b", "4096", "-d", tree, ext2)

    run("debugfs", "-w", "-R", "set_inode_field /ASSET.PAK size 17179869184", ext2)
    deep_page = (12 << 30) // 4096
    run("debugfs", "-w", "-R", f"fallocate /ASSET.PAK {deep_page} {deep_page}", ext2)
    block = int(subprocess.check_output(
        ["debugfs", "-R", f"bmap /ASSET.PAK {deep_page}", ext2], text=True).strip())
    if not block:
        raise RuntimeError("Could not allocate the deep-offset control page")
    with ext2.open("r+b") as image:
        image.seek(block * 4096)
        image.write(b"D")

    variables = output / "VARS.fd"
    shutil.copyfile(os.environ["OVMF_VARS"], variables)
    serial = output / "serial.log"
    device = "usb-storage,bus=usb.0,drive=ext2" if args.transport == "usb" else "virtio-blk-pci,drive=ext2"
    command = [
        "qemu-system-x86_64", "-machine", "q35", "-accel", args.accel,
        "-cpu", "host" if args.accel == "kvm" else "max", "-smp", "4", "-m", "3072",
        "-nodefaults", "-display", "none", "-nic", "none", "-no-reboot",
        "-drive", f'if=pflash,format=raw,readonly=on,file={os.environ["OVMF_CODE"]}',
        "-drive", f"if=pflash,format=raw,file={variables}", "-device", "VGA",
        "-device", "qemu-xhci,id=usb",
        "-drive", f"if=none,id=stick,format=raw,readonly=on,file={disk}",
        "-device", "usb-storage,bus=usb.0,drive=stick,bootindex=1",
        "-drive", f"if=none,id=ext2,format=raw,file={ext2}",
        "-device", device, "-serial", f"file:{serial}",
    ]
    with (output / "qemu.log").open("w") as log:
        vm = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + args.timeout
            while time.monotonic() < deadline and vm.poll() is None:
                if serial.exists():
                    lines = serial.read_text(errors="replace").splitlines()
                    failure = next((line for line in lines if line.startswith("MMAP_FAIL")), None)
                    if failure:
                        raise RuntimeError(f"{failure}; see {serial}")
                    if "MMAP_QEMU_PASS" in lines:
                        print("\n".join(line for line in lines if line.startswith("MMAP_")))
                        mutex, rwlock = count_mutex_waits(kernel, lines)
                        print(f"MMAP_CONTENTION mutex_samples={mutex} rwlock_samples={rwlock}")
                        return
                time.sleep(.1)
            raise RuntimeError(f"Mapping benchmark did not complete; see {serial}")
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
