#!/usr/bin/env python3
"""Headless QEMU smoke of an unsigned RTX unified set (software display path).

Builds a regular-file GPT disk with one 96 MiB FAT32 BROOK_RTX ESP holding the
set's boot files (as rtx-inert-dual-dp-fixture-6dec/build/proof/fixture-qemu-esp.py),
then boots it once under OVMF with no GPU passthrough, no network and no host
display, holding /tmp/brook-qemu.lock. COM1 goes to a file; a QMP screendump is
taken at the end. No USB-system disk is attached: the real RTX SSD record in
the INITRD finds no BROOK_SYSTEM, so /nix-backed desktop services are absent
and the kernel's own fallback session is what is exercised.
"""
import argparse
import fcntl
from hashlib import sha256
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess as sp
import tempfile
import time

MIB = 1024 * 1024
FILES = ("EFI/BOOT/BOOTX64.EFI", "KERNEL/BROOK.ELF", "INITRD.IMG", "BROOK.CFG", "SET.BIN")
ESP_START, ESP_SECTORS = 2048, 96 * MIB // 512
QEMU = "/nix/store/7yf84vnnsnvdi7r8g2grfpafnq17mp8y-qemu-10.2.2/bin/qemu-system-x86_64"
OVMF = Path("/nix/store/6jq9jmkhsg1swfyrnf2shnqzrkmfzlgv-OVMF-202602-fd/FV")


def run(*args, **kw):
    return sp.run([str(a) for a in args], check=True, **kw)


def build_esp(source, disk):
    run("sha256sum", "-c", "SHA256SUMS", cwd=source, stdout=sp.DEVNULL)
    with disk.open("xb") as f:
        f.truncate(98 * MIB)
    table = f'label: gpt\nunit: sectors\n\nstart={ESP_START}, size={ESP_SECTORS}, type=uefi, name="BROOK_RTX"\n'
    run("sfdisk", "--no-reread", "--no-tell-kernel", disk, input=table, text=True, stdout=sp.DEVNULL)
    run("mkfs.fat", "--invariant", "-F", "32", "-n", "BROOK_RTX", "--offset", ESP_START, disk, ESP_SECTORS // 2,
        stdout=sp.DEVNULL)
    image = f"{disk}@@{ESP_START * 512}"
    run("mmd", "-i", image, "::/EFI", "::/EFI/BOOT", "::/KERNEL")
    for name in FILES:
        run("mcopy", "-i", image, source / name, f"::/{name}")
        observed = sp.check_output(["mtype", "-i", image, f"::/{name}"])
        assert sha256(observed).digest() == sha256((source / name).read_bytes()).digest(), name


def qmp(path, *commands):
    s = socket.socket(socket.AF_UNIX)
    s.connect(str(path))
    f = s.makefile("rw")
    f.readline()
    replies = []
    for command in ({"execute": "qmp_capabilities"}, *commands):
        f.write(json.dumps(command) + "\n")
        f.flush()
        while True:
            reply = json.loads(f.readline())
            if "event" not in reply:
                replies.append(reply)
                break
    s.close()
    return replies[1:]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("set", type=Path)
    parser.add_argument("evidence", type=Path, help="new directory for COM1 log, screenshot and summary")
    parser.add_argument("--seconds", type=int, default=150)
    parser.add_argument("--memory", default="4G")
    args = parser.parse_args()
    source = args.set.resolve(strict=True)
    evidence = args.evidence
    evidence.mkdir(parents=True)
    env = {k: v for k, v in os.environ.items() if k not in ("WAYLAND_DISPLAY", "DISPLAY")}
    with tempfile.TemporaryDirectory(prefix="rtx-unified-qemu-") as tmp:
        tmp = Path(tmp)
        disk = tmp / "esp.raw"
        build_esp(source, disk)
        vars_copy = tmp / "OVMF_VARS.fd"
        shutil.copyfile(OVMF / "OVMF_VARS.fd", vars_copy)
        vars_copy.chmod(0o600)
        serial = evidence / "com1.log"
        monitor = tmp / "qmp.sock"
        argv = [QEMU, "-machine", "q35,accel=kvm", "-cpu", "host", "-smp", "4", "-m", args.memory,
                "-drive", f"if=pflash,format=raw,readonly=on,file={OVMF / 'OVMF_CODE.fd'}",
                "-drive", f"if=pflash,format=raw,file={vars_copy}",
                "-drive", f"if=none,id=boot,format=raw,file={disk}",
                "-device", "qemu-xhci,id=xhci", "-device", "usb-storage,bus=xhci.0,drive=boot,removable=on",
                "-device", "usb-kbd,bus=xhci.0", "-device", "usb-tablet,bus=xhci.0",
                "-vga", "std", "-display", "none", "-nic", "none", "-no-reboot",
                "-serial", f"file:{serial}", "-qmp", f"unix:{monitor},server=on,wait=off"]
        (evidence / "qemu-argv.json").write_text(json.dumps(argv, indent=2) + "\n")
        # MEMORY LIMIT (agent brief, 9 Dec): QEMU runs under both locks, 4 GB guest.
        with open("/tmp/brook-build.lock", "w") as build_lock, open("/tmp/brook-qemu.lock", "w") as lock:
            print("waiting for /tmp/brook-build.lock and /tmp/brook-qemu.lock", flush=True)
            fcntl.flock(build_lock, fcntl.LOCK_EX)
            fcntl.flock(lock, fcntl.LOCK_EX)
            started = time.time()
            proc = sp.Popen(argv, env=env, stdout=open(evidence / "qemu-stdout.log", "w"), stderr=sp.STDOUT)
            try:
                deadline = started + args.seconds
                while time.time() < deadline and proc.poll() is None:
                    time.sleep(2)
                if proc.poll() is None:
                    qmp(monitor, {"execute": "screendump", "arguments": {"filename": str(evidence / "screen.ppm")}})
                    time.sleep(1)
                    qmp(monitor, {"execute": "quit"})
                proc.wait(timeout=30)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()
    text = serial.read_text(errors="replace")
    markers = [line for line in text.splitlines() if any(token in line for token in (
        "BRIDGE_V3", "USB_SYSTEM", "RTX_PAIRING", "RTX_INERT", "CLEARWATER", "panic", "PANIC", "build=",
        "boot_id", "feature", "kconsole", "fallback", "COMPOSITOR", "WM "))]
    summary = {"set": str(source), "seconds": args.seconds, "exit": proc.returncode,
               "serial_bytes": len(text), "panic": "PANIC" in text or "panic:" in text,
               "markers": markers[:200]}
    (evidence / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps({k: v for k, v in summary.items() if k != "markers"}))
    print("\n".join(markers[:80]))


if __name__ == "__main__":
    main()
