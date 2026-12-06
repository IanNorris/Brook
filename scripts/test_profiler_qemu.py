#!/usr/bin/env python3
"""Test a 12-vCPU profiler capture and a running-thread sample in offline QEMU."""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]


def run(*args):
    subprocess.run(list(map(str, args)), cwd=ROOT, check=True)


def wait(guest, read, predicate, timeout):
    value = None
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline and guest.poll() is None:
        value = read()
        if predicate(value):
            return value
        time.sleep(.1)
    detail = value[-2000:] if isinstance(value, str) else value
    raise RuntimeError(f"Guest condition not reached: {detail}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=ROOT / "build/release")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True)
    fixture = output / "PROFTEST.ELF"
    run(os.environ["MUSL_CC"], "-static", "-O2", "-Wall", "-Wextra", "-Werror",
        ROOT / "src/tests/test_profiler_guest/main.c", "-o", fixture)
    probe = output / "probe"
    run("python3", ROOT / "scripts/make_uefi_probe.py", "--build", args.build, "--output", probe,
        "--driver", "xhci", "--usb-read-only", "--display-width", "800", "--display-height", "600")

    boot = output / "INIT.RC"
    boot.write_text("set wm\nset vfb none\nkconsole\nrun --console --uid 1000 /boot/PROFTEST.ELF\n")
    marker = output / "volatile-desktop"
    marker.write_text("1\n")
    initrd = probe / "payload/INITRD.IMG"
    for source, dest in [(boot, "BOOT/INIT.RC"), (fixture, "BOOT/PROFTEST.ELF"),
                         (marker, "ETC/volatile-desktop")]:
        run("mcopy", "-o", "-i", initrd, source, "::" + dest)
    disk = probe / "probe.raw"
    run("mcopy", "-o", "-i", f"{disk}@@1048576", initrd, "::INITRD.IMG")
    vars_file = output / "VARS.fd"
    shutil.copyfile(os.environ["OVMF_VARS"], vars_file)
    vars_file.chmod(0o600)

    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
    serial = output / "serial.log"
    argv = ["qemu-system-x86_64", "-machine", "q35", "-accel", "kvm", "-cpu", "host",
            "-smp", "12", "-m", "2048", "-nodefaults", "-display", "none", "-no-reboot",
            "-serial", f"file:{serial}", "-device", "VGA", "-device", "qemu-xhci,id=usb",
            "-drive", f"if=pflash,format=raw,readonly=on,file={os.environ['OVMF_CODE']}",
            "-drive", f"if=pflash,format=raw,file={vars_file}",
            "-drive", f"if=none,id=boot,format=raw,readonly=on,file={disk}",
            "-device", "usb-storage,bus=usb.0,port=1,drive=boot,bootindex=1",
            "-device", "usb-net,bus=usb.0,port=2,netdev=loopback",
            "-netdev", f"user,id=loopback,restrict=on,hostfwd=tcp:127.0.0.1:{port}-:1234"]
    (output / "argv.json").write_text(json.dumps(argv, indent=2) + "\n")

    def serial_text():
        return serial.read_text(errors="replace") if serial.exists() else ""

    def query(command):
        with socket.create_connection(("127.0.0.1", port), timeout=5) as channel:
            channel.sendall(f"@137 {command}\n".encode())
            response = bytearray()
            while b"BRIDGE_END 137\n" not in response and len(response) < 65536:
                chunk = channel.recv(8192)
                if not chunk:
                    break
                response.extend(chunk)
        match = re.search(rb"BRIDGE_BEGIN 137\n(.*?)BRIDGE_END 137\n", response, re.S)
        if match is None:
            raise RuntimeError(f"Unframed reply for {command}: {response[-1024:]!r}")
        return match[1].decode().strip()

    with (output / "qemu.log").open("wb") as log:
        guest = subprocess.Popen(argv, stdout=log, stderr=log)
        try:
            ready = wait(guest, serial_text, lambda text: "DEBUG_TCP: listening" in text and
                         re.search(r"PROFILE_GUEST_READY tid=\d+", text), 70)
            tid = int(re.search(r"PROFILE_GUEST_READY tid=(\d+)", ready)[1])
            pending = json.loads(query(f"prof sample {tid}"))
            assert pending["errno"] == 11 and pending["incarnation"], pending
            incarnation = pending["incarnation"]
            sample = wait(guest, lambda: json.loads(query(f"prof sample {tid} {incarnation}")),
                          lambda value: value["errno"] == 0, 4)
            assert sample["tid"] == tid and sample["incarnation"] == incarnation and sample["frames"], sample
            assert json.loads(query(f"prof sample {tid} {incarnation+100000}"))["errno"] == 3
            frame = json.loads(query(f"prof frame {tid} 500 /tmp/prof-frame"))
            assert frame["started"] and frame["errno"] == 0, frame
            frame_verdict = wait(guest, serial_text, lambda text: re.search(
                r"PROFILE_FRAME_GUEST_PASS[^\r\n]+", text), 10)
            frame_row = re.search(r"PROFILE_FRAME_GUEST_PASS[^\r\n]+", frame_verdict)[0]
            missing_parent = query("prof start 100 /tmp/no-profile-parent/capture")
            assert missing_parent.startswith("ERR:") and missing_parent.endswith('"errno":2'), missing_parent
            not_directory = query("prof start 100 /boot/PROFTEST.ELF")
            assert not_directory.startswith("ERR:") and not_directory.endswith('"errno":20'), not_directory
            no_writable_home = query("prof start 100")
            assert no_writable_home.startswith("ERR:") and no_writable_home.endswith('"errno":19'), no_writable_home
            assert query("prof start 1200 /tmp/prof-proof").startswith("OK:")
            assert query("prof start 1200 /tmp/prof-proof").startswith("ERR:")
            verdict = wait(guest, serial_text, lambda text: re.search(
                r"PROFILE_GUEST_PASS uid=1000 cpus=12 events=\d+ dropped=\d+", text), 10)
            assert "PROFILER: writing to /tmp/prof-proof/" in verdict
            assert "PROFILER: writing to /tmp/prof-frame/" in verdict
            row = re.search(r"PROFILE_GUEST_PASS[^\r\n]+", verdict)[0]
            (output / "verdict.json").write_text(json.dumps(
                {"passed": True, "guest": row, "frame_guest": frame_row,
                 "sample": sample, "missing_parent": missing_parent,
                 "not_directory": not_directory, "no_writable_home": no_writable_home}, indent=2) + "\n")
            print(row)
            print(frame_row)
        finally:
            guest.terminate()
            try:
                guest.wait(timeout=5)
            except subprocess.TimeoutExpired:
                guest.kill()
                guest.wait()


if __name__ == "__main__":
    main()
