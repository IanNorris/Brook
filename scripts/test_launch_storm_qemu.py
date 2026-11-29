#!/usr/bin/env python3
"""Run a headless, offline exec/mmap/inotify/EPOLLET burst against a disposable disk."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--kernel", type=Path, help="Use an exact baseline kernel ELF")
    parser.add_argument("--accel", choices=("tcg", "kvm"), default="tcg")
    parser.add_argument("--cpus", type=int, default=12)
    parser.add_argument("--storage", choices=("ahci", "usb"), default="ahci")
    parser.add_argument("--timeout", type=float, default=180)
    parser.add_argument("--lock-watch", action="store_true")
    parser.add_argument("--verify-watchdog", action="store_true",
                        help="Require the controlled lock holds (test-hook kernel only)")
    args = parser.parse_args()
    if not 2 <= args.cpus <= 64:
        parser.error("--cpus must be in 2..64")
    if args.verify_watchdog and not args.lock_watch:
        parser.error("--verify-watchdog requires --lock-watch")
    output = args.output.resolve()
    output.mkdir(parents=True)
    guest = output / "BLSTORM.ELF"
    subprocess.run([
        os.environ["MUSL_CC"], "-static", "-O2", "-Wall", "-Wextra", "-Werror",
        ROOT / "src/tests/test_launch_storm_guest/main.c", "-o", guest,
    ], check=True)
    boot = output / "probe"
    subprocess.run([
        sys.executable, ROOT / "scripts/make_uefi_probe.py", "--build", args.build,
        "--output", boot, "--display-width", "800", "--display-height", "600",
        "--driver", "sched_eevdf",
    ], check=True, env=dict(os.environ, BROOK_INITRD_KIB="8192"))
    script = output / "INIT.RC"
    script.write_text("set wm\nset vfb none\nkconsole\nsched eevdf\nrun --console --uid 1000 /boot/BLSTORM.ELF\n")
    initrd = boot / "payload/INITRD.IMG"
    disk = boot / "probe.raw"
    for path in (script, guest):
        subprocess.run(["mcopy", "-o", "-i", initrd, path, f"::BOOT/{path.name}"], check=True)
    if args.lock_watch:
        marker = output / "lock-watch"
        marker.write_text("1\n")
        subprocess.run(["mcopy", "-o", "-i", initrd, marker, "::ETC/lock-watch"], check=True)
    if args.verify_watchdog:
        subprocess.run(["mcopy", "-o", "-i", initrd, marker, "::ETC/lock-watch-test"], check=True)
    esp = f"{disk}@@1048576"
    subprocess.run(["mcopy", "-o", "-i", esp, initrd, "::INITRD.IMG"], check=True)
    if args.kernel:
        subprocess.run(["mcopy", "-o", "-i", esp, args.kernel, "::KERNEL/BROOK.ELF"], check=True)
    vars_file = output / "VARS.fd"
    shutil.copyfile(os.environ["OVMF_VARS"], vars_file)
    serial = output / "serial.log"
    argv = [
        "qemu-system-x86_64", "-machine", "q35", "-accel", args.accel,
        "-cpu", "host" if args.accel == "kvm" else "max", "-smp", str(args.cpus), "-m", "1024",
        "-nodefaults", "-display", "none", "-nic", "none", "-no-reboot",
        "-device", "VGA",
        "-drive", f"if=pflash,format=raw,readonly=on,file={os.environ['OVMF_CODE']}",
        "-drive", f"if=pflash,format=raw,file={vars_file}",
        "-drive", f"if=none,id=boot,format=raw,snapshot=on,file={disk}",
        "-serial", f"file:{serial}",
    ]
    if args.storage == "ahci":
        argv += ["-device", "ide-hd,bus=ide.0,drive=boot,bootindex=1"]
    else:
        argv += ["-device", "qemu-xhci,id=usb", "-device", "usb-storage,bus=usb.0,drive=boot,bootindex=1"]
    (output / "argv.json").write_text(json.dumps(argv, indent=2) + "\n")
    result = "timeout"
    with (output / "qemu.log").open("wb") as log:
        vm = subprocess.Popen(argv, stdout=log, stderr=log)
        try:
            end = time.monotonic() + args.timeout
            while vm.poll() is None and time.monotonic() < end:
                text = serial.read_text(errors="replace") if serial.is_file() else ""
                if any(marker in text for marker in ("BL_STORM_FAIL", "=== KERNEL FAULT ===", "=== HALTED ===")):
                    result = "guest failure"
                    break
                phases = ("idle", "launch", "user-spin", "unix-eof", "tcp-eof")
                if (f"SMP: {args.cpus}/{args.cpus} CPUs online" in text and "Switched to 'eevdf'" in text and
                        "BL_STORM_PASS " in text and
                        all(f"BL_LATENCY phase={phase} " in text for phase in phases)):
                    if not args.verify_watchdog or (
                        "BL_LOCK_WATCH_FIXTURE_DONE" in text
                        and all(re.search(rf"lock-watch: (held|released) kind={kind} .*hold_ms=[1-9]\d{{2,}}", text)
                                for kind in (0, 2))
                        and re.search(r"lock-watch: acquire stack ffffffff", text)
                    ):
                        result = "pass"
                        break
                time.sleep(0.2)
            if vm.poll() is not None and result == "timeout":
                result = "guest exited"
        finally:
            if vm.poll() is None:
                vm.terminate()
                try:
                    vm.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    vm.kill()
                    vm.wait()
    text = serial.read_text(errors="replace") if serial.is_file() else ""
    lines = [line for line in text.splitlines()
             if any(marker in line for marker in ("BL_STORM_", "BL_LATENCY ", "BL_LOCK_WATCH_", "lock-watch:", "stall-watch #"))]
    (output / "verdict.json").write_text(json.dumps(dict(verdict=result, lines=lines), indent=2) + "\n")
    for line in lines:
        print(line)
    if result != "pass":
        raise SystemExit(f"launch storm {result}; see {serial}")


if __name__ == "__main__":
    main()
