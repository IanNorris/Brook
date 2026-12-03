#!/usr/bin/env python3
"""Fetch guest files and retain a durable receipt per attempt."""
import argparse
import json
import os
from pathlib import Path
import stat
import sys
import uuid

sys.path.insert(0, str(Path(__file__).resolve().parent / "vm_bridge"))
from hardware import Hardware
from hardware_bulk_workflow import BulkRun


def fetch_attempt(bridge, session, guest_file, output, guest_python=None):
    output.mkdir(parents=True, exist_ok=True, mode=0o700)
    attempt = output / f"attempt-{uuid.uuid4().hex}"
    run = BulkRun(bridge, attempt)
    if guest_python:
        if not guest_python.startswith("/"):
            raise ValueError("--guest-python needs an absolute guest path")
        run.guest_python = guest_python
    try:
        run.execute(session, None, "getz", guest_file=guest_file)
    except (OSError, RuntimeError, ValueError) as error:
        if (attempt / "receipt.json").exists():
            raise
        attempt.mkdir(exist_ok=True, mode=0o700)
        run.save(state="not_dispatched", session=session, guest_file=guest_file,
                 error=str(error))
    return {**run.receipt, "receipt_path": str(attempt / "receipt.json")}


def resume_producer(bridge, session, receipt_path):
    info = receipt_path.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
        raise ValueError("Use a private receipt owned by the current user")
    receipt = json.loads(receipt_path.read_text())
    if session != receipt["session"]:
        raise ValueError("Receipt belongs to a different session")
    if bridge.load_session(session)["guest_boot_id"] != receipt["guest_boot_id"]:
        raise ValueError("Receipt belongs to a different guest boot")
    request = receipt["producer_request"]
    return bridge.guest_run(session, receipt["producer_job_id"], **request, wait_s=5)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    get = sub.add_parser("get", help="fetch into a new attempt directory")
    get.add_argument("session")
    get.add_argument("guest_file")
    get.add_argument("output", type=Path)
    get.add_argument("--guest-python")
    resume = sub.add_parser("resume-producer", help="resubmit the recorded producer on the same boot")
    resume.add_argument("session")
    resume.add_argument("receipt", type=Path)
    args = parser.parse_args()
    bridge = Hardware()
    if args.command == "resume-producer":
        print(json.dumps(resume_producer(bridge, args.session, args.receipt)))
        return
    result = fetch_attempt(bridge, args.session, args.guest_file, args.output, args.guest_python)
    keys = ("state", "sha256", "artifact_path", "receipt_path", "producer_job_id",
            "binary_phase_s", "bytes", "size", "error")
    print(json.dumps({key: result[key] for key in keys if key in result}))
    if result.get("state") != "completed":
        raise SystemExit(1)


if __name__ == "__main__":
    main()
