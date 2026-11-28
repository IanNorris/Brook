#!/usr/bin/env python3
"""Verify /proc task membership, root enumeration and incarnation in offline KVM."""
import argparse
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
    parser.add_argument("--timeout", type=float, default=80)
    args = parser.parse_args()
    if subprocess.run(["pgrep", "-x", "vmware-vmx"], stdout=subprocess.DEVNULL).returncode == 0:
        parser.error("A VMware guest is active")
    output = args.output.resolve()
    output.mkdir(parents=True)
    guest = output / "PROCTASK.ELF"
    run(os.environ["MUSL_CC"], "-static", "-O2", "-pthread", "-Wall", "-Wextra", "-Werror",
        ROOT / "src/tests/test_proc_task_identity_guest/main.c", "-o", guest)
    boot = output / "probe"
    run("python3", ROOT / "scripts/make_uefi_probe.py", "--build", args.build, "--output", boot,
        "--display-width", "800", "--display-height", "600",
        env=dict(os.environ, BROOK_INITRD_KIB="8192"))
    script = output / "INIT.RC"
    script.write_text("set wm\nset vfb none\nkconsole\nrun --console --uid 1000 /boot/PROCTASK.ELF\n")
    initrd = boot / "payload/INITRD.IMG"
    for path in (script, guest):
        run("mcopy", "-o", "-i", initrd, path, f"::BOOT/{path.name}")
    disk = boot / "probe.raw"
    run("mcopy", "-o", "-i", f"{disk}@@1048576", initrd, "::INITRD.IMG")
    vars_file = output / "VARS.fd"
    shutil.copyfile(os.environ["OVMF_VARS"], vars_file)
    serial = output / "serial.log"
    argv = ["qemu-system-x86_64", "-machine", "q35", "-accel", "kvm", "-cpu", "host",
            "-smp", "2", "-m", "1024", "-nodefaults", "-display", "none", "-nic", "none",
            "-no-reboot", "-device", "VGA", "-device", "qemu-xhci,id=usb",
            "-drive", f"if=pflash,format=raw,readonly=on,file={os.environ['OVMF_CODE']}",
            "-drive", f"if=pflash,format=raw,file={vars_file}",
            "-drive", f"if=none,id=boot,format=raw,readonly=on,file={disk}",
            "-device", "usb-storage,bus=usb.0,drive=boot,bootindex=1", "-serial", f"file:{serial}"]
    (output / "argv.json").write_text(json.dumps(argv, indent=2) + "\n")
    with (output / "qemu.log").open("wb") as log:
        guest_vm = subprocess.Popen(argv, stdout=log, stderr=log)
        verdict = "timeout"
        try:
            deadline = time.monotonic() + args.timeout
            while guest_vm.poll() is None and time.monotonic() < deadline:
                text = serial.read_text(errors="replace") if serial.exists() else ""
                if "PROC_TASK_IDENTITY_PASS" in text:
                    verdict = "pass"
                    break
                if "PROC_TASK_IDENTITY_ERROR" in text or "=== KERNEL FAULT ===" in text:
                    verdict = "guest failure"
                    break
                time.sleep(0.15)
            if guest_vm.poll() is not None and verdict == "timeout":
                verdict = "QEMU exited early"
        finally:
            if guest_vm.poll() is None:
                guest_vm.terminate()
                try:
                    guest_vm.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    guest_vm.kill()
                    guest_vm.wait()
    text = serial.read_text(errors="replace") if serial.exists() else ""
    lines = [line for line in text.splitlines() if "PROC_TASK_" in line]
    (output / "verdict.json").write_text(json.dumps(dict(verdict=verdict, lines=lines), indent=2) + "\n")
    for line in lines:
        print(line)
    if verdict != "pass":
        raise SystemExit(f"Task identity test {verdict}: {serial}")


if __name__ == "__main__":
    main()
