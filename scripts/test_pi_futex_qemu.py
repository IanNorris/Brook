#!/usr/bin/env python3
"""Run an offline Brook pthread PI mutex acceptance fixture under KVM.

Compile the guest with the target glibc static archive first, for example:
  gcc -static -O2 -Wall -Wextra -Werror -pthread -L "$GLIBC_STATIC/lib" \
      src/tests/test_pi_futex_guest/main.c -o build/PIFUTEX.ELF

Run this script in the pinned Brook development shell with --elf set to that
binary. The same ELF runs directly as a Linux reference control.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import time


ROOT = Path(__file__).resolve().parents[1]


def run(*argv, **kwargs):
    subprocess.run(argv, check=True, **kwargs)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=ROOT / "build/release")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--smp", type=int, default=4)
    parser.add_argument("--timeout", type=float, default=180)
    parser.add_argument("--tcg", action="store_true", help="Use software emulation instead of KVM")
    parser.add_argument("--mapping-cow", action="store_true", help="Run the test-kernel prefault/CoW barrier")
    args = parser.parse_args()
    if subprocess.run(["pgrep", "-x", "vmware-vmx"], stdout=subprocess.DEVNULL).returncode == 0:
        parser.error("A VMware guest is active")
    output = args.output.resolve()
    output.mkdir(parents=True)
    guest = output / "PIFUTEX.ELF"
    shutil.copyfile(args.elf, guest)
    boot = output / "probe"
    run("python3", ROOT / "scripts/make_uefi_probe.py", "--build", args.build, "--output", boot,
        "--display-width", "800", "--display-height", "600",
        env=dict(os.environ, BROOK_INITRD_KIB="8192"))
    rc = output / "INIT.RC"
    uid, mode = (0, " --mapping-cow") if args.mapping_cow else (1000, "")
    rc.write_text(f"set wm\nset vfb none\nkconsole\nrun --console --uid {uid} /boot/PIFUTEX.ELF{mode}\n")
    initrd = boot / "payload/INITRD.IMG"
    for source in (guest, rc):
        run("mcopy", "-o", "-i", initrd, source, f"::BOOT/{source.name}")
    disk = boot / "probe.raw"
    run("mcopy", "-o", "-i", f"{disk}@@1048576", initrd, "::INITRD.IMG")
    vars_file = output / "VARS.fd"
    shutil.copyfile(os.environ["OVMF_VARS"], vars_file)
    vars_file.chmod(0o600)
    serial = output / "serial.log"
    accel, cpu = ("tcg", "max") if args.tcg else ("kvm", "host")
    argv = ["qemu-system-x86_64", "-machine", "q35", "-accel", accel, "-cpu", cpu,
            "-smp", str(args.smp), "-m", "1024", "-nodefaults", "-display", "none", "-nic", "none",
            "-no-reboot", "-device", "VGA", "-device", "qemu-xhci,id=usb",
            "-drive", f"if=pflash,format=raw,readonly=on,file={os.environ['OVMF_CODE']}",
            "-drive", f"if=pflash,format=raw,file={vars_file}",
            "-drive", f"if=none,id=boot,format=raw,readonly=on,file={disk}",
            "-device", "usb-storage,bus=usb.0,drive=boot,bootindex=1", "-serial", f"file:{serial}"]
    (output / "argv.json").write_text(json.dumps(argv, indent=2) + "\n")
    with (output / "qemu.log").open("wb") as log:
        vm = subprocess.Popen(argv, stdout=log, stderr=log)
        verdict = "timeout"
        try:
            deadline = time.monotonic() + args.timeout
            while vm.poll() is None and time.monotonic() < deadline:
                listing = serial.read_text(errors="replace") if serial.exists() else ""
                if "PI_STRESS_END result=" in listing:
                    verdict = "pass" if "PI_STRESS_END result=pass" in listing else "fail"
                    break
                if "=== KERNEL FAULT ===" in listing or "PANIC_HEX:" in listing:
                    verdict = "panic"
                    break
                time.sleep(0.15)
            if vm.poll() is not None and verdict == "timeout":
                verdict = "QEMU exited early"
        finally:
            if vm.poll() is None:
                vm.terminate()
                try:
                    vm.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    vm.kill()
                    vm.wait()
    listing = serial.read_text(errors="replace") if serial.exists() else ""
    lines = [line for line in listing.splitlines() if "PI_STRESS_" in line or "[futexerr]" in line]
    result = {"verdict": verdict, "smp": args.smp,
              "kernel_sha256": hashlib.sha256((args.build / "kernel/BROOK.elf").read_bytes()).hexdigest(),
              "guest_sha256": hashlib.sha256(guest.read_bytes()).hexdigest(), "lines": lines}
    (output / "verdict.json").write_text(json.dumps(result, indent=2) + "\n")
    print("\n".join(lines))
    return verdict != "pass"


if __name__ == "__main__":
    raise SystemExit(main())
