#!/usr/bin/env python3
"""Verify agent status pixels in framez and human prompt completion via a QEMU USB mouse."""
import argparse
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time
import uuid

import test_usb_system_qemu as fixture

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from agent_status import Hardware, request as agent_request, wait_for
from hardware_bulk_workflow import BulkRun


def click(guest, qmp, x, y):
    def pointer():
        reply = guest.call("hw_command", command="mouse")
        match = re.fullmatch(r"mouse: avail=1 x=(\d+) y=(\d+) btn=0x0+", reply["reply"])
        assert match, reply
        return int(match[1]), int(match[2])

    for _ in range(30):
        px, py = pointer()
        if (px, py) == (x, y):
            break
        events = [{"type": "rel", "data": {"axis": axis, "value": max(-100, min(100, delta))}}
                  for axis, delta in (("x", x - px), ("y", y - py)) if delta]
        qmp.call("input-send-event", events=events)
        time.sleep(0.1)
    assert pointer() == (x, y)
    for down in (True, False):
        qmp.call("input-send-event", events=[{"type": "btn", "data": {"button": "left", "down": down}}])
        time.sleep(0.1)


def permit_framez_on_fallback_fixture(args):
    initrd = args.files / "INITRD.IMG"
    got = subprocess.run(["mdir", "-i", initrd, "::/BOOT/HWBULK.ELF"], capture_output=True)
    if got.returncode == 0:
        return
    # The live-store fixture ships HWBULKZ, but the common capability check
    # also requires HWBULK. Install a fixture-only alias of the same binary.
    original = args.files
    args.files = args.output / "framez-files"
    shutil.copytree(original, args.files)
    initrd = args.files / "INITRD.IMG"
    helper = subprocess.check_output(["mtype", "-i", initrd, "::/BOOT/HWBULKZ.ELF"])
    fixture.fat_write(initrd, "BOOT/HWBULK.ELF", helper)
    manifest_path = args.files / "manifest.json"
    manifest = json.loads(manifest_path.read_text())
    (args.files / "SET.BIN").write_bytes(fixture.stick_set(
        (args.files / "KERNEL/BROOK.ELF").read_bytes(), initrd.read_bytes(), manifest["payload_id"]))
    for name in ("INITRD.IMG", "SET.BIN"):
        path = args.files / name
        manifest["files"][name] = {"bytes": path.stat().st_size, "sha256": fixture.sha(path)}
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("files", "store", "operator-seed", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--accel", choices=("kvm", "tcg"), default="kvm")
    args = parser.parse_args()
    if args.accel == "kvm" and subprocess.run(["pgrep", "-x", "vmware-vmx"], capture_output=True).returncode == 0:
        parser.error("Workstation is active")
    args.output = args.output.resolve()
    args.output.mkdir(mode=0o700, parents=True)
    args.profile_transfer = True  # the same 1236 forwarding used by framez
    permit_framez_on_fallback_fixture(args)
    fixture.adopt_prebuilt(args.files)
    system, fallback = fixture.make_disks(args)
    guest = fixture.Guest(args, system, fallback, "desktop")
    try:
        guest.wait_log("USB_SYSTEM_READY")
        guest.wait_log("BOOT: desktop presented")
        guest.wait_log("CLEARWATER_SHELL_READY")
        assert guest.attach().get("agent_status_api") == 1
        qmp = fixture.Qmp(guest.sock)
        qmp.call("device_add", driver="usb-mouse", bus="usb.0", port="4.3", id="status-mouse")
        guest.wait_log("0627:0001 mouse (slot", timeout=20)
        hardware = Hardware(guest.base / "hardware-registry")
        status_id = uuid.uuid4().hex

        def ask(op, *fields):
            return agent_request(hardware, guest.session, status_id, op, *fields)

        def frame(label):
            path = guest.base / label
            result = BulkRun(hardware, path).execute(guest.session, None, "framez",
                port=guest.bulk_port, keep_raw=True)
            assert result["state"] == "completed", result
            return result["frame"], (path / "artifact.bin").read_bytes()

        before, empty = frame("before")
        assert ask("begin", "Confirm model build".encode().hex())["active"]
        ask("step", 30, "ok", "Exercise frame capture".encode().hex())
        ask("next", "Report results".encode().hex())
        ask("progress", 40)
        response = ask("prompt", "skip", "Please press Done".encode().hex())
        assert response["result"] == "waiting"
        time.sleep(1)
        shown, pixels = frame("prompt")
        width, height = shown["width"], shown["height"]
        assert before["width"] == width and before["height"] == height
        assert before["format"] == shown["format"] and len(empty) == len(pixels) == width * height * 4

        def changed(x0, y0, x1, y1, candidate):
            return sum(empty[index:index + 4] != candidate[index:index + 4]
                       for y in range(y0, y1) for x in range(x0, x1)
                       for index in [(y * width + x) * 4])

        # Default fixture scale is 100%. The status is in the upper right.
        assert changed(width - 422, 14, width - 14, 176, pixels) > 4000
        assert changed(0, 180, 100, 260, pixels) < 40
        click(guest, qmp, width - 64, 157)
        consumed = wait_for(ask, response["prompt_id"], 5)
        assert consumed["result"] == "done", consumed
        response = ask("prompt", "skip", "Please press Skip".encode().hex())
        time.sleep(0.5)
        click(guest, qmp, width - 152, 157)
        skipped = wait_for(ask, response["prompt_id"], 5)
        assert skipped["result"] == "skipped", skipped
        finish = ask("finish", "Checks passed".encode().hex())
        assert finish["visible"] and not finish["active"]
        time.sleep(5.2)
        assert not ask("status")["visible"]
        (args.output / "verdict.json").write_text(json.dumps(
            {"frame": shown, "done": consumed, "skipped": skipped, "finish": finish,
             "expired": ask("status")}, indent=2) + "\n")
    finally:
        guest.stop()


if __name__ == "__main__":
    main()
