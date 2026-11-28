#!/usr/bin/env python3
"""List, promote or pin a Dell guarded online slot through the authenticated guest job channel."""
import argparse
import json
from pathlib import Path
import sys
import uuid

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "tools"), str(ROOT / "tools/vm_bridge")]
from hardware import Hardware
from hardware_update_workflow import UpdateRun


def run(bridge, session, output, action, slot=None):
    status = bridge.doctor(session)
    if (status.get("probe_stage") != "verified" or not status.get("reachable") or
            not status.get("identity_matches")):
        raise RuntimeError("boot probe does not match the pinned session")
    boot = status["guest_boot_id"]
    tx = uuid.uuid4().hex
    operation = UpdateRun(bridge, output)
    operation.output.mkdir(mode=0o700, parents=True, exist_ok=False)
    args = ["/boot/HWUPSYS.ELF", "--slots", action]
    if slot is not None:
        args.append(slot)
    operation.save(state="dispatching", session=session, job=tx, action=action, slot=slot)
    try:
        report = bridge.guest_run(session, tx, args, cwd="/tmp", uid=0, wait_s=2)
        if report.get("state") not in ("completed", "failed", "rejected"):
            report = operation.wait_job(session, tx, lambda job: job.get("state") in
                                        ("completed", "failed", "rejected"), timeout=120)
        operation.save(job_final=report)
        if (report.get("session") != session or report.get("guest_boot_id") != boot or
                report.get("operation_id") != tx):
            raise RuntimeError("slot job reply identity changed")
        stream = report.get("stdout", {})
        if (report.get("exit", {}).get("code") != 0 or not stream.get("eof") or
                stream.get("gaps") or stream.get("read_error")):
            raise RuntimeError("slot job failed")
        result = json.loads(report["stdout"]["text"].strip())
        operation.save(state="complete", result=result)
        return result
    except (OSError, ValueError, KeyError, RuntimeError) as error:
        operation.save(state="needs_inspection", error=str(error))
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--session", required=True)
    parser.add_argument("--output", type=Path, required=True)
    commands = parser.add_subparsers(dest="action", required=True)
    for name in ("list", "rollback", "unpin"):
        commands.add_parser(name)
    for name in ("promote", "pin"):
        commands.add_parser(name).add_argument("slot", choices=("A", "B", "C"))
    args = parser.parse_args()
    print(json.dumps(run(Hardware(), args.session, args.output, args.action,
                         getattr(args, "slot", None)), indent=2))


if __name__ == "__main__":
    main()
