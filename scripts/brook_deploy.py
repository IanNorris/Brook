#!/usr/bin/env python3
"""Push a named Brook build, confirm it, or select a retained build."""
import argparse
import re
import subprocess
import sys
from pathlib import Path

SCRIPTS = Path(__file__).resolve().parent


def command(args, parser):
    session = ["--session", args.session]
    if args.action == "push":
        name = args.name
        if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]*", name):
            parser.error("use a build directory name under --sets-dir")
        try:
            directory = args.sets_dir.resolve(strict=True)
            payload = (directory / name).resolve(strict=True)
        except FileNotFoundError:
            parser.error(f"no build directory named {name!r} under {args.sets_dir}")
        if payload.parent != directory or not payload.is_dir():
            parser.error("the build directory must be directly under --sets-dir")
        output = ["--output", str(args.output)]
        if args.platform == "dell":
            if args.key:
                parser.error("Dell deployment uses the existing guarded signing configuration")
            switches = ["--catalog"] if args.catalog else []
            return ["dell_deploy.py", *session, "--pair", str(payload), *output, *switches]
        if not args.key:
            parser.error("RTX push requires --key")
        return ["rtx_smoke_update.py", "push", *session, "--files", str(payload),
                "--key", str(args.key), *output, "--restart"]
    if args.action == "confirm" and args.platform == "rtx" and not args.catalog:
        return ["rtx_smoke_update.py", "confirm", *session]
    if args.action == "revert" and args.platform == "rtx" and not args.catalog:
        return ["rtx_smoke_update.py", "promote", args.slot or "PREV", *session,
                "--output", str(args.output), "--restart"]
    if args.action == "list" and args.platform == "rtx" and not args.catalog:
        return ["rtx_smoke_update.py", "list", *session]
    catalog = ["boot_catalog.py", "--platform", args.platform, *session]
    if args.action == "list":
        return [*catalog, "list"]
    if not args.output:
        parser.error("catalog confirmation requires --output")
    catalog += ["--output", str(args.output)]
    if args.action == "confirm":
        return [*catalog, "verify"]
    if not args.slot:
        parser.error("choose a retained slot shown by list")
    return [*catalog, "activate", args.slot, "--restart", "--verified-only"]


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("platform", choices=("rtx", "dell"))
    parser.add_argument("--session", required=True, help="target's boot-pinned bridge session")
    parser.add_argument("--catalog", action="store_true", help="use a migrated boot catalog")
    actions = parser.add_subparsers(dest="action", required=True)
    push = actions.add_parser("push", help="push a checked build and request its first restart")
    push.add_argument("name")
    push.add_argument("--sets-dir", type=Path, required=True)
    push.add_argument("--key", type=Path, help="RTX update signing key")
    push.add_argument("--output", type=Path, required=True, help="new receipt directory")
    confirm = actions.add_parser("confirm", help="confirm the running trial after testing")
    confirm.add_argument("--output", type=Path, help="new receipt directory for catalog confirmation")
    revert = actions.add_parser("revert", help="select a retained slot and request restart")
    revert.add_argument("slot", nargs="?", help="defaults to PREV on fixed-slot RTX media")
    revert.add_argument("--output", type=Path, required=True, help="new receipt directory")
    actions.add_parser("list", help="list retained generations")
    helper, *arguments = command(parser.parse_args(argv), parser)
    return subprocess.run([sys.executable, SCRIPTS / helper, *arguments], check=False).returncode


if __name__ == "__main__":
    sys.exit(main())
