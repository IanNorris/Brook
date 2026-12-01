#!/usr/bin/env python3
"""Exercise opt-in Zink Xwayland against the local QEMU Venus fixture."""

import argparse
import json
from pathlib import Path
import sys
import shutil
import subprocess
import uuid

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools/vm_bridge"))
from hardware import Hardware
from hardware_update_workflow import UpdateRun
import test_usb_system_qemu as fixture

ROOT = "/nix/profile/bin/"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("files", "store", "operator-seed", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--render-node", default="/dev/dri/renderD128", type=Path)
    parser.add_argument("--qemu", default="qemu-system-x86_64",
                        help="Venus-enabled QEMU executable")
    args = parser.parse_args()
    if (pgrep := shutil.which("pgrep")) and subprocess.run(
            [pgrep, "-x", "vmware-vmx"], stdout=subprocess.DEVNULL, check=False).returncode == 0:
        parser.error("Close Workstation before running QEMU")
    args.accel = "kvm"
    args.venus = args.render_node
    args.output = args.output.resolve()
    args.output.mkdir(mode=0o700, parents=True)
    fixture.adopt_prebuilt(args.files)
    system, fallback = fixture.make_disks(args)
    if not verify_graphics(args, system, fallback):
        raise SystemExit(1)


def verify_graphics(args, system, fallback):
    guest = fixture.Guest(args, system, fallback, "venus")
    try:
        guest.wait_log("USB_SYSTEM_READY")
        guest.wait_log("brook-xwayland-zink: glamor on virtio")
        guest.attach()
        bridge = Hardware(guest.base / "hardware-registry")
        jobs = UpdateRun(bridge, args.output)

        failures = {}

        def check(label, argv, expected=0, markers=()):
            request = uuid.uuid4().hex
            bridge.guest_run(guest.session, request, argv, cwd="/tmp", uid=1000, wait_s=2)
            reply = jobs.wait_job(guest.session, request, lambda job: job.get("state") == "completed",
                                  timeout=180, output_limit=16384)
            (args.output / (label + ".json")).write_text(json.dumps(reply, indent=2) + "\n")
            output = reply["stdout"]["text"] + reply["stderr"]["text"]
            missing = [marker for marker in markers if marker not in output]
            if reply["exit"]["code"] != expected or missing:
                failures[label] = {"exit": reply["exit"], "missing": missing}

        session = [ROOT + "brook-run", "env", "-u", "MESA_VK_WSI_DEBUG"]
        client = [*session, "DISPLAY=:0"]
        check("extensions", [*client, ROOT + "xdpyinfo", "-queryExtensions"],
              markers=("    DRI3 ", "    Present "))
        zink = [*session, "-u", "LIBGL_ALWAYS_SOFTWARE", "DISPLAY=:0", "BROOK_VULKAN_DRIVER=virtio",
                "MESA_LOADER_DRIVER_OVERRIDE=zink", ROOT + "brook-vulkan-run"]
        check("glxinfo", [*zink, "glxinfo", "-B"], markers=("renderer string: zink Vulkan",))
        check("glxgears", [*zink[:-1], "timeout", "12", "stdbuf", "-oL", zink[-1], "glxgears", "-info"],
              expected=124, markers=("GL_RENDERER   = zink Vulkan", "FPS"))
        for driver in ("lavapipe", "virtio"):
            check("vkcube-" + driver, [*client, "BROOK_VULKAN_DRIVER=" + driver, ROOT + "brook-vulkan-run",
                                       "vkcube", "--wsi", "xcb", "--c", "30"], markers=("Selected GPU",))
        guest.restart()
    finally:
        guest.stop()
    (args.output / "verdict.json").write_text(json.dumps({
        "result": "fail" if failures else "pass", "failures": failures,
    }, indent=2) + "\n")
    return not failures


if __name__ == "__main__":
    main()
