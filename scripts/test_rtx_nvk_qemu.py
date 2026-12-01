#!/usr/bin/env python3
"""Stage a test-signed NVK overlay, then exercise lavapipe and Zink in QEMU."""

import argparse
import json
from pathlib import Path
import shutil
import subprocess
import uuid

import rtx_smoke_update as rtx
import test_usb_system_qemu as fixture
from hardware import Hardware
from hardware_update_workflow import UpdateRun

RUN = "/nix/profile/bin/brook-run"
VULKAN = "/nix/profile/bin/brook-vulkan-run"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("files", "store", "operator-seed", "output", "plan", "public-key"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--accel", choices=("kvm", "tcg"), default="kvm")
    args = parser.parse_args()
    if (vmware := shutil.which("pgrep")) and subprocess.run(
            [vmware, "-x", "vmware-vmx"], stdout=subprocess.DEVNULL, check=False).returncode == 0:
        parser.error("Close Workstation before starting the QEMU fixture")
    args.output = args.output.resolve()
    args.output.mkdir(mode=0o700, parents=True)
    args.profile_transfer = True
    args.boot_set_manifest = args.files / "manifest.json"
    args.repair = []
    fixture.adopt_prebuilt(args.files)
    system, fallback = fixture.make_disks(args)

    guest = fixture.Guest(args, system, fallback, "stage")
    try:
        guest.wait_log("USB_SYSTEM_READY")
        guest.attach()
        bridge = Hardware(guest.base / "hardware-registry")
        initialized = rtx.Run(bridge, args.output / "bootstrap").profile_bootstrap(guest.session)
        assert initialized["state"] == "profile_initialized", initialized
        apply = rtx.Run(bridge, args.output / "profile")
        plan_args = argparse.Namespace(**{
            **vars(args), "output": apply.output, "session": guest.session,
            "bulk_port": guest.bulk_port, "profile_plan": args.plan,
            "rollback_profile": None, "profile_timeout_s": 1800,
        })
        receipt = apply.profile(plan_args)
        assert receipt["state"] == "profile_verified", receipt
        guest.restart()
    finally:
        guest.stop()

    replies = verify_graphics(args, system, fallback)
    verdict = {"result": "pass", "profile": receipt["state"],
               "missing_store_paths": len(receipt["missing_store_paths"]), "checks": replies}
    (args.output / "verdict.json").write_text(json.dumps(verdict, indent=2) + "\n")
    print(json.dumps(verdict))


def verify_graphics(args, system, fallback, case="graphics"):
    guest = fixture.Guest(args, system, fallback, case)
    try:
        guest.wait_log("USB_SYSTEM_READY")
        guest.attach()
        bridge = Hardware(guest.base / "hardware-registry")
        jobs = UpdateRun(bridge, args.output)
        checks = {
            "vulkaninfo": ([], ["vulkaninfo", "--summary"], "DRIVER_ID_MESA_LLVMPIPE"),
            "vkcube": (["MESA_VK_WSI_DEBUG=sw"],
                       ["vkcube", "--wsi", "wayland", "--width", "320", "--height", "240", "--c", "12"],
                       "llvmpipe"),
            "eglinfo-zink": (["LIBGL_ALWAYS_SOFTWARE=1", "MESA_LOADER_DRIVER_OVERRIDE=zink"],
                            ["eglinfo", "-B", "-p", "surfaceless"], "renderer: zink Vulkan"),
        }
        replies = {}
        for label, (environment, command, expected) in checks.items():
            request = uuid.uuid4().hex
            argv = [RUN, "env", "BROOK_VULKAN_DRIVER=lavapipe", *environment, VULKAN, *command]
            bridge.guest_run(guest.session, request, argv, cwd="/tmp", uid=1000, wait_s=2)
            reply = jobs.wait_job(
                guest.session, request, lambda row: row.get("state") == "completed",
                timeout=240, output_limit=16384)
            (args.output / (label + ".json")).write_text(json.dumps(reply, indent=2) + "\n")
            assert reply["exit"]["code"] == 0, reply
            output = reply["stdout"]["text"] + reply["stderr"]["text"]
            assert expected in output, reply
            if label == "eglinfo-zink":
                assert "MESA_LLVMPIPE" in reply["stdout"]["text"], reply
            replies[label] = reply["exit"]
        guest.restart()
    finally:
        guest.stop()

    return replies


if __name__ == "__main__":
    main()
