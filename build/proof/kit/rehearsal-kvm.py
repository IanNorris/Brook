#!/usr/bin/env python3
"""KVM rehearsal boot of a writable fixture disk: desktop, one lastlog interval, keyboard power-off.

Usage (under flock /tmp/brook-qemu.lock, with WAYLAND_DISPLAY/DISPLAY unset):
  rehearsal-kvm.py DISK WORKDIR [hotplug]
With "hotplug", a second USB mouse is attached over QMP after the desktop is up and the boot must
register it (proves the xHCI hot-plug worker runs).
KVM, 4 GiB, 2 vCPUs, no NIC, a qemu-xhci controller with a USB mouse (so the xHCI driver
binds a device), the pinned OVMF and the dc4469ee qemu_command layout. The disk is written in place.
"""
import contextlib
import json
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, "/data/Programming/Codex/Brook/build/dell-install-remote-debug-intent/scripts")
from plan_dell_generic_qemu import firmware_paths, qemu_command  # noqa: E402

DONE = b"generic-startup: checked desktop script completed status=0"
CONFIRM = b"WM: launcher shutdown confirmed"


class Qmp:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.settimeout(10)
        self.sock.connect(str(path))
        self.stream = self.sock.makefile("rwb", buffering=0)
        self.events, self.sequence = [], 0
        assert "QMP" in self.read()
        self.call("qmp_capabilities")

    def read(self):
        return json.loads(self.stream.readline())

    def call(self, name, **arguments):
        self.sequence += 1
        self.sock.sendall(json.dumps({"execute": name, "arguments": arguments, "id": self.sequence}).encode() + b"\n")
        while True:
            reply = self.read()
            if "event" in reply:
                self.events.append(reply)
            elif reply.get("id") == self.sequence:
                if "return" not in reply:
                    raise RuntimeError(reply)
                return reply["return"]

    def key(self, *names):
        self.call("send-key", keys=[{"type": "qcode", "data": n} for n in names], **{"hold-time": 60})

    def wait_shutdown(self, timeout):
        self.sock.settimeout(timeout)
        while not any(e.get("event") == "SHUTDOWN" for e in self.events):
            self.events.append(self.read())
        return next(e for e in self.events if e.get("event") == "SHUTDOWN")


def wait_for(process, serial, marker, timeout, after=0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError("QEMU exited early")
        if serial.exists() and marker in serial.read_bytes()[after:]:
            return
        time.sleep(1)
    raise TimeoutError(marker.decode())


def main():
    disk, work = Path(sys.argv[1]).resolve(strict=True), Path(sys.argv[2])
    hotplug = sys.argv[3:] == ["hotplug"]
    work.mkdir(parents=True)
    code, template = firmware_paths()
    variables, serial = work / "vars.fd", work / "serial.log"
    shutil.copyfile(template, variables)
    with tempfile.TemporaryDirectory(prefix="brook-diag-kvm-", dir="/tmp") as temp:
        qmp_path = Path(temp) / "qmp.sock"
        argv = qemu_command(code, variables, disk, serial, Path(temp) / "monitor.sock")
        argv[argv.index("-accel") + 1] = "kvm"
        argv[argv.index("-cpu") + 1] = "host"
        argv[argv.index("-m") + 1] = "4096"
        drive = next(i for i, a in enumerate(argv) if a.startswith("if=none,id=disk,"))
        argv[drive] = argv[drive].replace("snapshot=on,", "")
        assert argv[argv.index("-nic") + 1] == "none"
        argv += ["-device", "qemu-xhci,id=xhci", "-device", "usb-mouse,bus=xhci.0",
                 "-qmp", f"unix:{qmp_path},server=on,wait=off"]
        (work / "argv.json").write_text(json.dumps(argv, indent=1) + "\n")
        process = subprocess.Popen(argv, stdout=subprocess.DEVNULL, stderr=(work / "qemu.log").open("wb"))
        try:
            for _ in range(100):
                if qmp_path.is_socket():
                    break
                time.sleep(.1)
            qmp = Qmp(qmp_path)
            wait_for(process, serial, DONE, 300)
            if hotplug:
                time.sleep(3)
                registered = serial.read_bytes().count(b"BOOT_POINTER usb_bound")
                qmp.call("device_add", driver="usb-mouse", bus="xhci.0", id="late-mouse")
                deadline = time.monotonic() + 20
                while serial.read_bytes().count(b"BOOT_POINTER usb_bound") <= registered:
                    if time.monotonic() > deadline:
                        raise TimeoutError("hot-plugged USB mouse was not bound")
                    time.sleep(.5)
                (work / "hotplug.json").write_text(json.dumps({"registered_before": registered,
                                                              "late_device_registered": True}) + "\n")
            time.sleep(15)  # at least two five-second lastlog intervals
            before = serial.stat().st_size
            qmp.key("ctrl", "alt", "delete")
            time.sleep(.7)
            qmp.key("tab")
            time.sleep(.2)
            qmp.key("ret")
            wait_for(process, serial, CONFIRM, 20, after=before)
            event = qmp.wait_shutdown(120)
            process.wait(timeout=30)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
    (work / "shutdown.json").write_text(json.dumps(event) + "\n")
    print("clean guest shutdown:", event.get("data"))


if __name__ == "__main__":
    main()
