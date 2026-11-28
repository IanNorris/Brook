#!/usr/bin/env python3
"""Publish status and ask for a click in a boot-pinned Brook operator session."""
import argparse
import errno
import json
from pathlib import Path
import re
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent / "vm_bridge"))
from hardware import Hardware

PREFIX = "bridge hardware agent-status "
TEXT_LIMIT = 48


def text_field(value):
    if len(value) > TEXT_LIMIT or any(not 32 <= ord(char) <= 126 for char in value):
        raise argparse.ArgumentTypeError("use up to 48 printable ASCII characters")
    return value.encode("ascii").hex()


def status_id(value):
    if not re.fullmatch(r"[0-9a-f]{32}", value):
        raise argparse.ArgumentTypeError("use a 32-digit lowercase hexadecimal ID")
    return value


def bounded_int(low, high):
    def convert(value):
        try:
            result = int(value)
        except ValueError:
            raise argparse.ArgumentTypeError("expected an integer") from None
        if not low <= result <= high:
            raise argparse.ArgumentTypeError(f"expected {low} through {high}")
        return result
    return convert


def request(hardware, session, status, op, *args):
    if op == "wait":
        timeout, mask, since = args
        events = [name for i, name in enumerate(Hardware.AGENT_EVENTS) if mask & (1 << i)]
        return hardware.agent_status_wait(session, status, timeout / 1000, events, since)
    command = PREFIX + " ".join(map(str, (op, status, *args)))
    for attempt in range(5):
        reply = hardware.command(session, command)
        if reply.get("agent_status_api") != 1 or reply.get("id") != status:
            raise RuntimeError(reply.get("agent_status_error", "agent status not available on this boot"))
        error = reply["errno"]
        if not error:
            return reply
        if error != errno.EAGAIN or attempt == 4:
            raise OSError(error, {errno.EBUSY: "another status, prompt, or pause is active",
                                  errno.ENOENT: "status does not exist or has expired",
                                  errno.EEXIST: "use a fresh status ID"}.get(error, "agent status refused"))
        time.sleep(0.12)


def wait_for(ask, prompt_id, timeout):
    # Retained prompt compatibility uses one guest wait per bounded interval.
    end = time.monotonic() + timeout
    reply = ask("status")
    if "event_cursor" not in reply:
        raise RuntimeError("prompt waiting requires a guest with agent-status wait support")
    cursor = reply["event_cursor"]
    while True:
        if reply["prompt_id"] != prompt_id:
            raise RuntimeError("prompt changed while waiting")
        if reply["input"] == "paused":
            return dict(reply, result="paused")
        if reply["input"] == "local":
            return dict(reply, result="manual")
        if reply["result"] != "waiting":
            return reply
        remaining = end - time.monotonic()
        if remaining <= 0 or not reply["active"]:
            return dict(reply, result="timeout" if reply["active"] else "cancelled")
        reply = ask("wait", max(1, min(60000, int(remaining * 1000))), 0x7f, cursor)
        cursor = reply["event_cursor"]


def wait_for_input(ask, timeout):
    end = time.monotonic() + timeout
    while True:
        reply = ask("status")
        if reply["input"] != "local" or time.monotonic() >= end:
            return reply
        time.sleep(0.4)


def read_messages(ask, since):
    messages = []
    first = ask("messages", since)
    latest = first["latest_message"]
    reply = first
    while reply["messages"]:
        messages.extend(entry for entry in reply["messages"] if entry["id"] <= latest)
        since = reply["messages"][-1]["id"]
        if since >= latest:
            break
        reply = ask("messages", since)
    return dict(first, messages=messages)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--session", required=True, type=status_id)
    parser.add_argument("--id", type=status_id, help="run ID, defaults to a stable ID for this authenticated operator")
    parser.add_argument("--registry", type=Path)
    ops = parser.add_subparsers(dest="op", required=True)
    for name in ("set", "step", "next", "prompt", "finish", "say"):
        p = ops.add_parser(name)
        p.add_argument("text", type=text_field)
        if name == "step":
            p.add_argument("--expected", type=bounded_int(0, 86400), default=0, help="seconds")
            p.add_argument("--previous", choices=("ok", "failed", "skipped"), default="ok")
        elif name == "prompt":
            p.add_argument("--extra", choices=("none", "skip", "cancel"), default="none")
            p.add_argument("--wait", type=bounded_int(1, 600), metavar="SECONDS")
    ops.add_parser("progress").add_argument("percent", type=bounded_int(0, 100))
    p = ops.add_parser("wait")
    p.add_argument("prompt_id", nargs="?", type=bounded_int(1, 2**64 - 1), help="optional legacy prompt wait")
    p.add_argument("--timeout", type=bounded_int(0, 600), default=60,
                   help="seconds, maximum 60 for events or 600 for a prompt")
    p.add_argument("--events", nargs="+", choices=Hardware.AGENT_EVENTS, default=list(Hardware.AGENT_EVENTS))
    p.add_argument("--since", type=bounded_int(0, 2**32 - 1), default=0)
    ops.add_parser("id")
    ops.add_parser("status")
    ops.add_parser("clear")
    ops.add_parser("ack").add_argument("--pause-id", type=bounded_int(1, 2**32 - 1))
    ops.add_parser("messages").add_argument("--since", type=bounded_int(0, 2**32 - 1), default=0)
    ops.add_parser("check").add_argument("--wait-local", type=bounded_int(0, 600), default=0,
                                          metavar="SECONDS")
    args = parser.parse_args()
    if args.op == "wait" and args.prompt_id is None and args.timeout > 60:
        parser.error("event waits accept at most 60 seconds")
    if args.op in ("set", "step", "prompt", "finish", "say") and not args.text:
        parser.error("text must be nonempty")
    hardware = Hardware(args.registry)

    def ask(op, *fields):
        return request(hardware, args.session, args.id, op, *fields)

    try:
        if not args.id:
            args.id = hardware.agent_status_id(args.session)["id"]
        if args.op == "id":
            result = {"id": args.id}
        elif args.op == "set":
            result = ask("begin", args.text)
        elif args.op == "step":
            result = ask("step", args.expected, args.previous, args.text)
        elif args.op == "progress":
            result = ask("progress", args.percent)
        elif args.op == "prompt":
            result = ask("prompt", args.extra, args.text)
            if args.wait:
                result = wait_for(ask, result["prompt_id"], args.wait)
        elif args.op == "wait":
            result = wait_for(ask, args.prompt_id, args.timeout) if args.prompt_id else hardware.agent_status_wait(
                args.session, args.id, args.timeout, args.events, args.since)
        elif args.op in ("next", "finish", "say"):
            result = ask(args.op, args.text)
        elif args.op == "messages":
            result = read_messages(ask, args.since)
        elif args.op == "ack":
            pause_id = args.pause_id or ask("status").get("pause_id")
            if not pause_id:
                raise RuntimeError("there is no pause to acknowledge")
            result = ask("ack", pause_id)
        elif args.op == "check":
            result = wait_for_input(ask, args.wait_local)
        else:
            result = ask(args.op)
    except (ValueError, RuntimeError, OSError) as error:
        parser.exit(1, f"agent_status: {error}\n")
    print(json.dumps(result, sort_keys=True))
    if args.op == "check":
        return {"agent": 0, "free": 2, "local": 3, "paused": 4}[result["input"]]
    if args.op in ("prompt", "wait"):
        if "wait_result" in result and not getattr(args, "prompt_id", None) and args.op == "wait":
            return {"event": 0, "timeout": 2, "inactive": 3}[result["wait_result"]]
        return {"timeout": 2, "manual": 3, "paused": 4}.get(result["result"], 0)
    return 0


if __name__ == "__main__":
    sys.exit(main())
