#!/usr/bin/env python3
"""Guard the shipping loader's project-local source and include closure.

The scan covers loader files, CMake-named project inputs such as generators
and their assets, quoted and angle includes, and source submodule pins.
The separate loader hash gate covers compiler flags, the toolchain, build
options, and the resulting binary identity.
"""
import argparse
import os
from pathlib import Path
import posixpath
import re
import stat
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
INCLUDE = re.compile(rb'^[ \t]*#[ \t]*include[ \t]*(?:"([^"\r\n]+)"|<([^>\r\n]+)>)', re.MULTILINE)
CMAKE_ALIAS = re.compile(rb'\bset\(\s*(\w+)\s+"\$\{(\w+)\}/([^"\r\n]+)"\s*\)')
CMAKE_PATH = re.compile(rb'"\$\{(\w+)\}/([^"\r\n]+)"|\$\{(\w+)\}/([^\s"();]+)')

# B9 / #42: reviewed inventory-only Rust wiring, candidate e78fed8c8 (N1028).
# The generated header is in the candidate closure through its CMake compare.
# Each pair is the exact old/new blob of a regular, non-executable file.
INVENTORY_TRANSITIONS = {
    CMAKE: (
        "ac7f9a003277e764a5eccd7b6e502d1fee9cae26",
        "9223737ee15b655037045c320ec2d5fbd13bc77b",
    ),
    LOADER + "src/boot_variable_inventory.cpp": (
        "bce279e721fb6d15e576bfd5aad9e9af7fc9cd16",
        "94d0c7c29219a8cc3d3c6ff06951ffabc9158253",
    ),
    "src/rust_interface/generated/brook_rust_loader.h": (
        None,
        "a08928610a38745237dafdf23d73f4e54d87997b",
    ),
}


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
            entries = git(root, "ls-files", "--stage", "-z").split(b"\0")
            names = git_paths(root, "ls-files", "-z", "--cached", "--others", "--exclude-standard")
            self.paths = {path for path in names if (root / path).is_file()}
        else:
            entries = git(root, "ls-tree", "-r", "-z", revision).split(b"\0")
            self.paths = {os.fsdecode(entry.split(b"\t", 1)[1]) for entry in entries if entry}
        self.gitlinks = {
            os.fsdecode(entry.split(b"\t", 1)[1]) for entry in entries if entry.startswith(b"160000 ")
        }
        self.paths.difference_update(self.gitlinks)

    def read(self, path):
        if self.revision is not None:
            return git(self.root, "show", f"{self.revision}:{path}")
        actual = self.root / path
        if not actual.resolve().is_relative_to(self.root):
            raise ValueError(f"loader input resolves outside the checkout: {path}")
        return actual.read_bytes()


def cmake_inputs(snapshot):
    text = snapshot.read(CMAKE)
    aliases = {}
    for name, parent, tail in CMAKE_ALIAS.findall(text):
        aliases.setdefault(name, set()).add((parent, tail))

    def resolve(name, tail, seen):
        if name == b"CMAKE_CURRENT_BINARY_DIR":
            # Generated output is represented by its project-local build inputs.
            return None
        if name == b"BROOK_ROOT":
            return posixpath.normpath(os.fsdecode(tail))
        if name == b"CMAKE_SOURCE_DIR":
            return posixpath.normpath(posixpath.join(LOADER, os.fsdecode(tail)))
        definitions = aliases.get(name, ())
        if len(definitions) != 1 or name in seen:
            raise ValueError(f"cannot resolve loader CMake path: ${{{os.fsdecode(name)}}}/{os.fsdecode(tail)}")
        parent, relative = next(iter(definitions))
        return resolve(parent, relative + b"/" + tail, seen | {name})

    entries = snapshot.paths | snapshot.gitlinks
    paths = set()
    for quoted_var, quoted_path, bare_var, bare_path in CMAKE_PATH.findall(text):
        path = resolve(quoted_var or bare_var, quoted_path or bare_path, set())
        if path is None or path == ".":
            continue
        if path in snapshot.paths:
            paths.add(path)
            continue
        gitlink = next(
            (link for link in snapshot.gitlinks if path == link or path.startswith(link + "/")), None,
        )
        if gitlink is not None:
            paths.add(gitlink)
            continue
        if not any(entry.startswith(path + "/") for entry in entries):
            raise ValueError(f"missing loader CMake path: {path}")
    return paths


def loader_closure(snapshot):
    paths = {path for path in snapshot.paths if path.startswith(LOADER)}
    paths.update(cmake_inputs(snapshot))
    remaining = list(paths - snapshot.gitlinks)
    while remaining:
        path = remaining.pop()
        for quoted, angle in INCLUDE.findall(snapshot.read(path)):
            directories = (posixpath.dirname(path), *INCLUDE_DIRS) if quoted else INCLUDE_DIRS
            include = os.fsdecode(quoted or angle)
            # Protect every local match across the loader profiles' search orders.
            for directory in directories:
                candidate = posixpath.normpath(posixpath.join(directory, include))
                if candidate in snapshot.paths and candidate not in paths:
                    paths.add(candidate)
                    remaining.append(candidate)
    return paths


def is_mainline_sync(root, base):
    parents = git(root, "rev-list", "--parents", "-n", "1", "HEAD").decode().split()
    # Exempt only the explicit merge itself, not preceding task commits or
    # edits that never went through the coordinator's merge.
    return len(parents) == 3 and parents[1] == base and not git(
        root, "status", "--porcelain=v1", "-z", "--untracked-files=all",
    )


def approved_inventory_transition(root, base, path):
    if path not in INVENTORY_TRANSITIONS:
        return False
    old_blob, new_blob = INVENTORY_TRANSITIONS[path]
    old_entry = (f"100644 blob {old_blob}\t{path}\0".encode() if old_blob else b"")
    if git(root, "ls-tree", "-z", base, "--", path) != old_entry:
        return False
    actual = root / path
    if actual.resolve() != actual or not actual.is_file():
        return False
    mode = actual.stat().st_mode
    if not stat.S_ISREG(mode) or mode & stat.S_IXUSR:
        return False
    return git(root, "hash-object", "--no-filters", "--", path).decode().strip() == new_blob


def check_diff(root, candidate, base_name, allow_merge):
    base_ref = git(root, "rev-parse", "--verify", "--end-of-options", f"{base_name}^{{commit}}").decode().strip()
    base = git(root, "merge-base", "HEAD", base_ref).decode().strip()
    protected = loader_closure(Snapshot(root, base)) | candidate
    changed = git_paths(root, "diff", "--name-only", "-z", "--no-renames", "--ignore-submodules=none", base, "--")
    changed.update(git_paths(root, "ls-files", "-z", "--others", "--exclude-standard"))
    touched = sorted(protected & changed)
    approved = [path for path in touched if approved_inventory_transition(root, base, path)]
    if approved:
        print(f"Reviewed #42 inventory transitions relative to {base[:12]}:")
        for path in approved:
            print(f"  {path}")
        touched = sorted(set(touched) - set(approved))
    if not touched:
        if not approved:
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
