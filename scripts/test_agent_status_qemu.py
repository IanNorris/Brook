#!/usr/bin/env python3
"""Verify agent status pixels in framez and human prompt completion via a QEMU USB mouse."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
from threading import Event
import time
import uuid

import test_usb_system_qemu as fixture

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from agent_status import Hardware, request as agent_request, wait_for
from hardware_bulk_workflow import BulkRun


def move(guest, qmp, x, y):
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


def press(qmp):
    for down in (True, False):
        qmp.call("input-send-event", events=[{"type": "btn", "data": {"button": "left", "down": down}}])
        time.sleep(0.1)


def click(guest, qmp, x, y):
    move(guest, qmp, x, y)
    press(qmp)


def key(qmp, code, down):
    qmp.call("input-send-event", events=[{"type": "key",
        "data": {"key": {"type": "qcode", "data": code}, "down": down}}])
    time.sleep(0.08)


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
        status_id = hardware.agent_status_id(guest.session)["id"]
        assert Hardware(guest.base / "hardware-registry").agent_status_id(guest.session)["id"] == status_id
        wait_results = []

        def ask(op, *fields):
            return agent_request(hardware, guest.session, status_id, op, *fields)

        def wait_action(event, action):
            cursor = ask("status")["event_cursor"]
            # Position the USB mouse before waiting. The bridge command lane is
            # serialized, while QMP delivers independent local-seat input.
            calls = []
            original_guest = hardware.guest
            def counted_guest(*args, **kwargs):
                calls.append(args[1])
                return original_guest(*args, **kwargs)
            hardware.guest = counted_guest
            try:
                with ThreadPoolExecutor(max_workers=1) as worker:
                    pending = worker.submit(hardware.agent_status_wait, guest.session, status_id, 5, [event], cursor)
                    time.sleep(0.3)
                    assert not pending.done(), "wait returned before input"
                    start = time.monotonic()
                    action()
                    reply = pending.result(timeout=3)
                    elapsed = time.monotonic() - start
                assert len(calls) == 1 and "agent-status wait" in calls[0], calls
            finally:
                hardware.guest = original_guest
            assert reply["wait_result"] == "event" and reply["events"] == [event], reply
            assert elapsed < 2, elapsed
            wait_results.append(dict(reply, input_to_reply_seconds=elapsed, guest_requests=len(calls)))
            drained = hardware.agent_status_wait(guest.session, status_id, 0, [event], reply["event_cursor"])
            assert drained["wait_result"] == "timeout", drained
            return reply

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
        move(guest, qmp, width - 64, 157)
        wait_action("done", lambda: press(qmp))
        consumed = wait_for(ask, response["prompt_id"], 5)
        assert consumed["result"] == "done", consumed
        response = ask("prompt", "skip", "Please press Skip".encode().hex())
        time.sleep(0.5)
        move(guest, qmp, width - 152, 157)
        wait_action("skip", lambda: press(qmp))
        skipped = wait_for(ask, response["prompt_id"], 5)
        assert skipped["result"] == "skipped", skipped
        # A local takeover blocks bridge input. Give back and Done both
        # release it, with Done marking the step completed.
        move(guest, qmp, width - 382, 157)
        wait_action("ill_do_it", lambda: press(qmp))
        manual = ask("status")
        assert manual["input"] == "local", manual
        blocked = guest.call("hw_command", command="inject move 50 50")
        assert "local seat owns input" in blocked["reply"], blocked
        move(guest, qmp, width - 152, 157)
        wait_action("give_back", lambda: press(qmp))
        assert ask("status")["input"] == "agent"
        click(guest, qmp, width - 382, 157)
        assert ask("status")["input"] == "local"
        click(guest, qmp, width - 64, 157)
        assert ask("status")["input"] == "agent"

        # Super+A reaches the overlay through the real USB keyboard.
        key(qmp, "meta_l", True)
        key(qmp, "a", True)
        key(qmp, "a", False)
        key(qmp, "meta_l", False)
        assert ask("status")["input"] == "local"
        injected = guest.call("hw_command", command="inject type remote")
        assert "local seat owns input" in injected["reply"]
        def send_message():
            for letter in ("h", "i", "ret"):
                key(qmp, letter, True)
                key(qmp, letter, False)
        wait_action("message", send_message)
        messages = ask("messages", 0)
        assert len(messages["messages"]) == 1, messages
        assert messages["messages"][0]["from"] == "local-seat" and messages["messages"][0]["text"] == "hi", messages
        ask("say", "Thanks, got it".encode().hex())
        replies = ask("messages", 1)
        assert [entry["text"] for entry in replies["messages"]] == ["Thanks, got it"], replies
        assert replies["messages"][0]["from"] == "operator"
        guest.wait_log("from=local-seat text=hi", timeout=5)
        chat_frame, chat_pixels = frame("chat")
        assert changed(width - 420, 194, width - 16, 286, chat_pixels) > 4000
        key(qmp, "esc", True)
        key(qmp, "esc", False)
        assert ask("status")["input"] == "agent"

        # A local Pause is retained while the v3 command channel is busy.
        move(guest, qmp, width - 54, 28)
        sent = Event()

        def note_progress(stage, _count):
            if stage == "request_sent":
                sent.set()

        def hold_command():
            with hardware.session_lock(guest.session) as session:
                return hardware.guest_batch(session, ["inject sleep 3000"], progress=note_progress)[0]

        with ThreadPoolExecutor(max_workers=1) as worker:
            command = worker.submit(hold_command)
            assert sent.wait(5), "sleep command was not sent"
            time.sleep(0.5)
            assert not command.done()
            press(qmp)
            reply = command.result(timeout=8)
            assert "sleep done" in reply["reply"], reply
        paused = ask("status")
        assert paused["input"] == "paused" and not paused["pause_acknowledged"], paused
        assert "agent is paused" in guest.call("hw_command", command="inject move 50 50")["reply"]
        boot = hardware.load_session(guest.session)["guest_boot_id"]
        power = guest.call("hw_command", command=f"bridge hardware power {uuid.uuid4().hex} restart {boot}")
        assert power["power_error"] == "Agent is paused by the local seat"
        ack = ask("ack", paused["pause_id"])
        assert ack["input"] == "paused" and ack["pause_acknowledged"], ack
        for letter in ("w", "a", "i", "t", "ret"):
            key(qmp, letter, True)
            key(qmp, letter, False)
        reason = ask("messages", 2)["messages"]
        assert [item["text"] for item in reason] == ["wait"], reason
        pause_frame, _ = frame("pause")
        click(guest, qmp, width - 54, 28)
        resumed = ask("status")
        assert resumed["input"] == "agent" and resumed["pause_id"] == paused["pause_id"], resumed
        input_reply = guest.call("hw_command", command="inject move 50 50")
        assert "local seat owns input" not in input_reply["reply"]
        move(guest, qmp, width - 54, 28)
        waited_pause = wait_action("pause", lambda: press(qmp))
        ask("ack", waited_pause["pause_id"])
        wait_action("resume", lambda: press(qmp))
        cursor = ask("status")["event_cursor"]
        start = time.monotonic()
        timeout_reply = hardware.agent_status_wait(guest.session, status_id, 0.15, since=cursor)
        elapsed = time.monotonic() - start
        assert timeout_reply["wait_result"] == "timeout" and 0.1 <= elapsed < 2, (timeout_reply, elapsed)
        timeout_reply["elapsed_seconds"] = elapsed
        # A fresh client recovers the same active run without creating a panel.
        restarted = Hardware(guest.base / "hardware-registry")
        recovered_id = restarted.agent_status_id(guest.session)["id"]
        assert agent_request(restarted, guest.session, recovered_id, "status")["active"]
        finish = ask("finish", "Checks passed".encode().hex())
        assert finish["visible"] and not finish["active"]
        time.sleep(5.2)
        assert not ask("status")["visible"]
        (args.output / "verdict.json").write_text(json.dumps(
            {"frame": shown, "done": consumed, "skipped": skipped, "manual": manual,
             "local_messages": messages, "agent_messages": replies, "chat_frame": chat_frame,
             "paused": paused, "pause_ack": ack, "pause_frame": pause_frame, "reason": reason,
             "restart_refused": power, "resumed": resumed,
             "finish": finish, "expired": ask("status"), "waits": wait_results,
             "wait_timeout": timeout_reply, "recovered_id": recovered_id}, indent=2) + "\n")
    finally:
        guest.stop()


if __name__ == "__main__":
    main()
