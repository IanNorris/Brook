#!/usr/bin/env python3
"""Guard the shipping loader's project-local source and include closure.

The scan includes conditional source lists and quoted includes in all paths.
System headers, generated files, and loader binary identity are covered by
the separate loader hash gate.
"""
import argparse
import os
from pathlib import Path
import posixpath
import re
import subprocess
import sys

LOADER = "src/bootloader/"
CMAKE = LOADER + "CMakeLists.txt"
INTEGRATION_BASE = "rust/integration"
INCLUDE_DIRS = (
    LOADER + "src",
    "src/shared",
    "src/shared/inc_km",
    "src/third_party/monocypher",
)
QUOTED_INCLUDE = re.compile(rb'^[ \t]*#[ \t]*include[ \t]*"([^"\r\n]+)"', re.MULTILINE)
CMAKE_DIR = re.compile(rb'\bset\(\s*(\w+)\s+"\$\{BROOK_ROOT\}/(src/[\w./-]+)"\s*\)')
CMAKE_PATH = re.compile(rb'"\$\{(\w+)\}/([\w./-]+)"')


def git(root, *args):
    return subprocess.run(
        ["git", "-C", str(root), *args], check=True, capture_output=True,
    ).stdout


def git_paths(root, *args):
    # Git's NUL-delimited names stay unambiguous for spaces and newlines.
    return {os.fsdecode(path) for path in git(root, *args).split(b"\0") if path}


class Snapshot:
    def __init__(self, root, revision=None):
        self.root = root
        self.revision = revision
        if revision is None:
            names = git_paths(root, "ls-files", "-z", "--cached", "--others", "--exclude-standard")
            self.paths = {path for path in names if (root / path).is_file()}
        else:
            self.paths = git_paths(root, "ls-tree", "-r", "--name-only", "-z", revision)

    def read(self, path):
        if self.revision is not None:
            return git(self.root, "show", f"{self.revision}:{path}")
        actual = self.root / path
        if not actual.resolve().is_relative_to(self.root):
            raise ValueError(f"loader input resolves outside the checkout: {path}")
        return actual.read_bytes()


def cmake_inputs(snapshot):
    text = snapshot.read(CMAKE)
    # Both optional compression/encryption and Generic Dell source lists
    # use directory variables for monocypher.
    directories = {b"BROOK_ROOT": b""}
    directories.update({name: directory + b"/" for name, directory in CMAKE_DIR.findall(text)})
    paths = {
        os.fsdecode(directories[name] + tail)
        for name, tail in CMAKE_PATH.findall(text)
        if name in directories
    }
    return {path for path in paths if path.startswith("src/") and path in snapshot.paths}


def loader_closure(snapshot):
    paths = {path for path in snapshot.paths if path.startswith(LOADER)}
    paths.update(cmake_inputs(snapshot))
    remaining = list(paths)
    while remaining:
        path = remaining.pop()
        directories = (posixpath.dirname(path), *INCLUDE_DIRS)
        for include in QUOTED_INCLUDE.findall(snapshot.read(path)):
            for directory in directories:
                candidate = posixpath.normpath(posixpath.join(directory, os.fsdecode(include)))
                if candidate in snapshot.paths:
                    if candidate not in paths:
                        paths.add(candidate)
                        remaining.append(candidate)
                    break
    return paths


def is_mainline_sync(root, base):
    parents = git(root, "rev-list", "--parents", "-n", "1", "HEAD").decode().split()
    # Exempt only the explicit merge itself, not preceding task commits or
    # edits that never went through the coordinator's merge.
    return len(parents) == 3 and parents[1] == base and not git(
        root, "status", "--porcelain=v1", "-z", "--untracked-files=all",
    )


def check_diff(root, candidate, base_name, allow_merge):
    base_ref = git(root, "rev-parse", "--verify", "--end-of-options", f"{base_name}^{{commit}}").decode().strip()
    base = git(root, "merge-base", "HEAD", base_ref).decode().strip()
    protected = loader_closure(Snapshot(root, base)) | candidate
    changed = git_paths(root, "diff", "--name-only", "-z", "--no-renames", base, "--")
    changed.update(git_paths(root, "ls-files", "-z", "--others", "--exclude-standard"))
    touched = sorted(protected & changed)
    if not touched:
        print(f"Loader closure unchanged relative to {base[:12]} ({len(protected)} protected paths).")
        return 0
    if allow_merge and is_mainline_sync(root, base):
        print(f"Loader closure exemption for the clean coordinator merge from {base[:12]}.")
        return 0
    print(f"Loader closure changed relative to {base[:12]}:", file=sys.stderr)
    for path in touched:
        print(f"  {path}", file=sys.stderr)
    return 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--list", action="store_true", help="print project-local dependencies, one per line")
    mode.add_argument("--diff", metavar="BASE", default=INTEGRATION_BASE,
                      help="reject changes since the merge base with BASE (default: rust/integration)")
    parser.add_argument("--root", type=Path, default=Path.cwd(), help="candidate worktree (default: current)")
    parser.add_argument("--allow-merge-commits", action="store_true", help="coordinator mainline-sync merges only")
    args = parser.parse_args()
    if args.allow_merge_commits and args.list:
        parser.error("--allow-merge-commits is only valid when checking a diff")
    try:
        root = Path(os.fsdecode(git(args.root, "rev-parse", "--show-toplevel")).rstrip("\n")).resolve()
        candidate = loader_closure(Snapshot(root))
        if args.list:
            for path in sorted(candidate):
                print(path)
            return 0
        return check_diff(root, candidate, args.diff, args.allow_merge_commits)
    except (subprocess.CalledProcessError, OSError, ValueError) as error:
        if isinstance(error, subprocess.CalledProcessError):
            error = os.fsdecode(error.stderr).strip() or str(error)
        print(f"Unable to check loader closure: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
