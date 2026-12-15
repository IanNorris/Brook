#!/usr/bin/env python3
"""Check the Rust port's sources against the current unsafe registry."""

import argparse
import os
from pathlib import Path
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[1]
DEFAULT_PORTDB = Path("/data/Programming/Brook/notes/rust-port/portdb.py")
BUILD_DIRECTORIES = {".git", "build", "target", "node_modules", "__pycache__"}
HEADER_SUFFIXES = {".h", ".hh", ".hpp", ".hxx"}


def candidate_files(root):
    def raise_walk_error(error):
        raise error

    paths = []
    for source_root in (root / "rust", root / "src"):
        if not source_root.exists():
            continue
        for directory, subdirs, names in os.walk(source_root, onerror=raise_walk_error):
            subdirs[:] = [name for name in subdirs if name not in BUILD_DIRECTORIES]
            directory = Path(directory)
            if source_root.name == "rust":
                suffixes = {".rs"}
            elif "rust_facade" in directory.relative_to(source_root).parts:
                suffixes = HEADER_SUFFIXES
            else:
                continue
            paths.extend(directory / name for name in names if Path(name).suffix in suffixes)
    return sorted(paths)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT, help="candidate worktree")
    parser.add_argument("--portdb", type=Path, default=os.environ.get("PORTDB_TOOL", DEFAULT_PORTDB),
                        help="path to portdb.py (defaults to PORTDB_TOOL or the Brook notes checkout)")
    parser.add_argument("--db", type=Path, help="registry database (defaults to portdb's selection)")
    parser.add_argument("--agent", help="portdb agent name (defaults to PORTDB_AGENT)")
    args = parser.parse_args()
    root = args.root.resolve()
    if not root.is_dir():
        parser.error(f"worktree is not a directory: {root}")

    try:
        files = candidate_files(root)
        if not files:
            print("unsafe registry: no Rust workspace sources or facade headers to check")
            return 0

        command = [sys.executable, args.portdb]
        if args.db is not None:
            command.extend(["--db", args.db])
        if args.agent is not None:
            command.extend(["--agent", args.agent])
        command.extend(["unsafe", "check", "--root", root, *files])
        return subprocess.run(command, check=False).returncode
    except OSError as error:
        print(f"unsafe registry: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
