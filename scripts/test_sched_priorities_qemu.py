#!/usr/bin/env python3
"""Exercise scheduling priorities on a disposable, single-vCPU Brook desktop.

Build scripts/sched_priorities_guest.c as a static Linux x86-64 program,
then build the USB system fixture with --boot-bin SCHEDTEST=<program>.
"""
import argparse
import json
from pathlib import Path
import subprocess

import test_usb_system_qemu as fixture


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("files", "store", "operator-seed", "output"):
        parser.add_argument("--" + name, required=True, type=Path)
    parser.add_argument("--accel", choices=("kvm", "tcg"), default="kvm")
    args = parser.parse_args()
    if args.accel == "kvm" and subprocess.run(
            ["pgrep", "-x", "vmware-vmx"], capture_output=True).returncode == 0:
        parser.error("Workstation is active")
    args.cpus = 1
    args.output = args.output.resolve()
    args.output.mkdir(mode=0o700, parents=True)
    fixture.adopt_prebuilt(args.files)
    system, fallback = fixture.make_disks(args)
    guest = fixture.Guest(args, system, fallback, "single-cpu")
    try:
        guest.wait_log("USB_SYSTEM_READY")
        guest.attach()
        job = guest.job("exec /boot/bin/SCHEDTEST")
        output = job["stdout"]["text"]
        assert "USER_SCHED_PASS" in output, job
        (args.output / "verdict.json").write_text(json.dumps({"output": output}, indent=2) + "\n")
        print(output, end="")
    finally:
        guest.stop()


if __name__ == "__main__":
    main()
