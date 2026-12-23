#!/usr/bin/env python3
"""Run src/tests/test_user_memory_guest, one guest per case, headless.

A kernel without the fixes halts or faults, so every case needs its own guest.
--build needs bootloader/BOOTX64.efi and kernel/BROOK.elf. Set MUSL_CC,
OVMF_CODE and OVMF_VARS, and run under `flock /tmp/brook-qemu.lock`.
"""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
CASES = ("datagram", "crash", "last-page", "last-clone", "files",
         "frame-rsp", "frame-ss", "frame-flags", "frame-exits",
         "fault-stack", "fault-segment", "fault-align", "fault-other")
PATTERN_BYTES = (3 << 20) + 123  # PATTERN.BIN, checked by the "files" case
SECTOR_OF_ESP = 1048576  # byte offset of the boot partition in probe.raw
STOPPED = ("KERNEL FAULT", "KERNEL PANIC", "=== HALTED ===", "IRET VALIDATE")
QUIET_SECONDS = 2  # serial output still wanted after the kernel reports that it stopped


def run(*args, **kwargs):
    subprocess.run([str(a) for a in args], check=True, **kwargs)


def halted_cpus(control):
    """The RIP of each CPU that stopped for good: halted with interrupts off."""
    with socket.socket(socket.AF_UNIX) as link:
        link.connect(str(control))
        stream = link.makefile("rw")
        stream.readline()  # greeting
        for request in ({"execute": "qmp_capabilities"},
                        {"execute": "human-monitor-command", "arguments": {"command-line": "info registers -a"}}):
            stream.write(json.dumps(request) + "\n")
            stream.flush()
            reply = json.loads(stream.readline())
    interrupts_on = 0x200
    cpus = re.findall(r"RIP=(\w+) RFL=(\w+).*?HLT=(\d)", reply["return"], re.S)
    return [rip for rip, flags, halted in cpus if halted == "1" and not int(flags, 16) & interrupts_on]


def run_case(case, extra_files, probe, output, timeout):
    folder = output / case
    folder.mkdir()
    startup = folder / "INIT.RC"
    user = 0 if case == "files" else 1000  # /boot is writable by root only
    startup.write_text(f"set wm\nset vfb none\nkconsole\nrun --console --uid {user} /boot/USERMEM.ELF {case}\n")
    initrd, stick = folder / "INITRD.IMG", folder / "stick.raw"
    shutil.copyfile(probe / "payload/INITRD.IMG", initrd)
    shutil.copyfile(probe / "probe.raw", stick)
    for path in (startup, *extra_files):
        run("mcopy", "-o", "-i", initrd, path, f"::BOOT/{path.name}")
    if case in ("frame-ss", "fault-other"):  # both need 32-bit code or calls (ia32_policy.h)
        marker = folder / "ia32-entry-on"
        marker.write_text("1\n")
        subprocess.run(["mmd", "-i", str(initrd), "::ETC"], check=False, capture_output=True)  # may exist
        run("mcopy", "-o", "-i", initrd, marker, "::ETC/ia32-entry-on")
    run("mcopy", "-o", "-i", f"{stick}@@{SECTOR_OF_ESP}", initrd, "::INITRD.IMG")
    variables = folder / "VARS.fd"
    shutil.copyfile(os.environ["OVMF_VARS"], variables)
    variables.chmod(0o600)
    serial = folder / "serial.log"
    control = Path(tempfile.mkdtemp()) / "qmp"  # socket paths are short
    command = [
        "qemu-system-x86_64", "-machine", "q35", "-accel", "kvm", "-cpu", "host", "-smp", "2", "-m", "2048",
        "-nodefaults", "-display", "none", "-nic", "none", "-no-reboot",
        "-drive", f'if=pflash,format=raw,readonly=on,file={os.environ["OVMF_CODE"]}',
        "-drive", f"if=pflash,format=raw,file={variables}", "-device", "VGA", "-device", "qemu-xhci,id=usb",
        "-drive", f"if=none,id=stick,format=raw,readonly=on,file={stick}",
        "-device", "usb-storage,bus=usb.0,drive=stick,bootindex=1", "-serial", f"file:{serial}",
        "-qmp", f"unix:{control},server=on,wait=off",
    ]
    result, halted = "TIMEOUT", []
    with (folder / "qemu.log").open("wb") as log:
        machine = subprocess.Popen(command, stdout=log, stderr=log)
        try:
            deadline = time.monotonic() + timeout
            while machine.poll() is None and time.monotonic() < deadline:
                text = serial.read_text(errors="replace") if serial.exists() else ""
                if f"USER_MEMORY_PASS {case}\n" in text.replace("\r", ""):
                    result = "PASS"
                elif "USER_MEMORY_FAIL" in text:
                    result = "FAIL"
                elif any(marker in text for marker in STOPPED):
                    time.sleep(QUIET_SECONDS)
                    result = "KERNEL_STOPPED"
                if result != "TIMEOUT":
                    break
                time.sleep(0.1)
            if result == "TIMEOUT" and machine.poll() is None:
                halted = halted_cpus(control)
        finally:
            machine.terminate()
            try:
                machine.wait(timeout=10)
            except subprocess.TimeoutExpired:
                machine.kill()
                machine.wait()
            shutil.rmtree(control.parent)
    text = serial.read_text(errors="replace") if serial.exists() else ""
    note = [line.strip() for line in text.splitlines() if "USER_MEMORY_" in line]
    for large in (stick, initrd, variables):
        large.unlink()
    return {"result": result, "lines": note} | ({"halted_at": halted} if halted else {})


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--build", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--timeout", type=int, default=60)
    parser.add_argument("cases", nargs="*", default=CASES)
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True)
    guest = output / "USERMEM.ELF"
    run(os.environ["MUSL_CC"], "-static", "-O2", "-Wall", "-Wextra", "-Werror",
        ROOT / "src/tests/test_user_memory_guest/main.c", "-o", guest)
    pattern = output / "PATTERN.BIN"
    pattern.write_bytes(bytes((i * 7 + i // 251) & 255 for i in range(PATTERN_BYTES)))
    probe = output / "probe"
    run(sys.executable, ROOT / "scripts/make_uefi_probe.py", "--build", args.build, "--output", probe,
        "--display-width", "800", "--display-height", "600", env=dict(os.environ, BROOK_INITRD_KIB="16384"),
        stdout=subprocess.DEVNULL)
    results = {case: run_case(case, (guest, pattern), probe, output, args.timeout) for case in args.cases}
    shutil.rmtree(probe)
    pattern.unlink()
    print(json.dumps(results, indent=1))
    return 0 if all(r["result"] == "PASS" for r in results.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
