#!/usr/bin/env python3
"""Verify the mixed-mode IA-32 entry checkpoint or the default native control."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]


def run(*argv):
    subprocess.run([str(arg) for arg in argv], check=True)


def observe(guest, serial, marker, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if serial.exists():
            log = serial.read_text(errors="replace")
            if "PANIC_HEX:" in log or "KERNEL PANIC" in log:
                return "kernel panic"
            if marker in log:
                return "pass"
            if "Assertion failed" in log:
                return "guest assertion failed"
        if guest.poll() is not None:
            return "QEMU exited early"
        time.sleep(0.15)
    return "guest timeout"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--native", action="store_true", help="expect the default disabled gate")
    parser.add_argument("--accel", choices=("kvm", "tcg"), default="kvm")
    parser.add_argument("--timeout", type=int, default=70)
    args = parser.parse_args()
    if subprocess.run(["pgrep", "-a", "vmware-vmx"], capture_output=True).returncode == 0:
        parser.error("Workstation is active")
    if any(not os.environ.get(name) for name in ("MUSL_CC", "OVMF_CODE", "OVMF_VARS")):
        parser.error("run in nix-shell")

    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    executable = out / "IA32TEST.ELF"
    workload = ROOT / "scripts/workloads"
    run(os.environ["MUSL_CC"], "-static", "-O2", "-Wall", "-Wextra", "-Werror",
        workload / "ia32_entry_guest.c", workload / "ia32_entry_guest.S", "-o", executable)
    probe = out / "probe"
    run("python3", ROOT / "scripts/make_uefi_probe.py", "--build", args.build.resolve(),
        "--output", probe, "--display-width", "800", "--display-height", "600")
    initrd = probe / "payload/INITRD.IMG"
    run("mcopy", "-i", initrd, executable, "::BOOT/IA32TEST.ELF")
    # The IA-32 entry is a runtime flag closed until 32-bit userland starts
    # (ia32_policy.h); this test runs a 32-bit program directly, so open it.
    marker = out / "ia32-entry-on"
    marker.write_text("1\n")
    subprocess.run(["mmd", "-i", str(initrd), "::ETC"], check=False, capture_output=True)  # may exist
    run("mcopy", "-o", "-i", initrd, marker, "::ETC/ia32-entry-on")
    rc = out / "INIT.RC"
    role = "--native" if args.native else "--mixed"
    rc.write_text("set wm\nset vfb none\nkconsole\n"
                  f"run --console --uid 1000 /boot/IA32TEST.ELF {role}\n")
    run("mcopy", "-o", "-i", initrd, rc, "::BOOT/INIT.RC")
    disk = probe / "probe.raw"
    run("mcopy", "-o", "-i", str(disk) + "@@1048576", initrd, "::INITRD.IMG")
    variables = out / "VARS.fd"
    shutil.copyfile(os.environ["OVMF_VARS"], variables)
    serial = out / "serial.log"
    command = [
        "qemu-system-x86_64", "-machine", "q35", "-accel", args.accel,
        "-cpu", "host" if args.accel == "kvm" else "max,+rdrand",
        "-smp", "4", "-m", "2048", "-nodefaults",
        "-drive", "if=pflash,format=raw,readonly=on,file=" + os.environ["OVMF_CODE"],
        "-drive", f"if=pflash,format=raw,file={variables}", "-device", "VGA",
        "-drive", f"if=none,id=boot,format=raw,snapshot=on,file={disk}",
        "-device", "ide-hd,bus=ide.0,drive=boot,bootindex=1",
        "-display", "none", "-serial", f"file:{serial}", "-monitor", "none",
        "-fw_cfg", "name=opt/irq-signal-probe,string=1", "-nic", "none", "-no-reboot",
    ]
    (out / "argv.json").write_text(json.dumps(command, indent=2) + "\n")
    with (out / "qemu.log").open("w") as qemu_log:
        guest = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=qemu_log, stderr=subprocess.STDOUT)
        try:
            marker = ("IA32_CHECKPOINT_OK native-control int80-disabled" if args.native
                      else "IA32_CHECKPOINT_OK mixed-mode compat-fault-fatal")
            status = observe(guest, serial, marker, args.timeout)
        finally:
            if guest.poll() is None:
                guest.terminate()
                try:
                    guest.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    guest.kill()
                    guest.wait()

    lines = serial.read_text(errors="replace").splitlines() if serial.exists() else []
    evidence = [line for line in lines if "IA32_" in line or "SIGNAL_IRQ_PROBE enabled" in line]
    if status == "pass" and not any("SIGNAL_IRQ_PROBE enabled mode=1" in line for line in evidence):
        status = "IRQ signal probe was disabled"
    result = {
        "verdict": status,
        "accelerator": args.accel,
        "vcpus": 4,
        "guest_mode": role,
        "kernel_sha256": hashlib.sha256((args.build / "kernel/BROOK.elf").read_bytes()).hexdigest(),
        "lines": evidence,
    }
    (out / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    for line in evidence:
        print(line)
    print(f"IA32_QEMU {status}")
    if status == "pass":
        disk.unlink()
    return status != "pass"


if __name__ == "__main__":
    raise SystemExit(main())
