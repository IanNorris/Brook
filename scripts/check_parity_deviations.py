#!/usr/bin/env python3
"""List the parity tests that declare deviations from the C++ original (task #118).

A parity test declares a deviation by passing a fourth argument, the
DeclaredDeviations hook, to brook::parity::Main (or by calling the four-argument
brook::parity::Replay itself). Golden replay then compares Rust with the hook's
output instead of the C++ record, so a deviation is a decision to differ from the
C++, and it always needs a per-task review receipt, whatever the task's tier
(rust/README.md, step 1b). rust_merge_queue.sh runs this script from its own
scripts directory on the base and the candidate, and treats every changed file
in a declaring test's directory as a review-list path.

Detection is deliberately broad: a test declares deviations when any file in
its directory, whatever its suffix, names DeclaredDeviations, or calls Main or
Replay with four or more arguments. Comments and string literals are ignored.
A file directly in src/tests/rust_parity/ (outside any test directory) is
always reported, as if it declared: it could hold a hook for any test. The
shared harness, src/tests/rust_parity/common/, is on the review list itself
and is not scanned. What the detector cannot see is listed in
docs/brook/rust-gate.md ("Review split"); bulk review covers those cases.

Usage:
  check_parity_deviations.py --root DIR           scan a checkout
  check_parity_deviations.py --git DIR --rev SHA  scan a revision of a repository
Prints one parity test directory, or loose file, per line (repository-relative),
sorted.
Exits 0 on success, 2 when the tree cannot be read.
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

PARITY_DIRECTORY = "src/tests/rust_parity"
SHARED_HARNESS = "common"
# brook::parity::Main(argc, argv, suite, deviations) and Replay(suite, path, digest, deviations).
DEVIATIONS_ARGUMENT_POSITION = 4
HOOK_TYPE = re.compile(r"\bDeclaredDeviations\b")
HARNESS_CALL = re.compile(r"\b(?:Main|Replay)\s*\(")
UNREADABLE_EXIT = 2


def strip_comments_and_strings(text: str) -> str:
    """Blank out comments and string and character literals, keeping line structure."""
    pattern = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', re.S)
    return pattern.sub(lambda match: re.sub(r"[^\n]", " ", match.group(0)), text)


def top_level_argument_count(code: str, opening: int) -> int:
    """Count the arguments of the call whose '(' is at `opening`; 0 for an empty call."""
    depth = 0
    count = 0
    seen_token = False
    for character in code[opening:]:
        if character in "([{":
            depth += 1
            if depth == 1:
                continue
        elif character in ")]}":
            depth -= 1
            if depth == 0:
                return count + (1 if seen_token else 0)
        elif character == "," and depth == 1:
            count += 1
            seen_token = False
            continue
        if depth >= 1 and not character.isspace():
            seen_token = True
    # An unterminated call: count it as declaring, so a parse failure fails closed.
    return DEVIATIONS_ARGUMENT_POSITION


def declares_deviations(text: str) -> bool:
    code = strip_comments_and_strings(text)
    if HOOK_TYPE.search(code):
        return True
    return any(top_level_argument_count(code, match.end() - 1) >= DEVIATIONS_ARGUMENT_POSITION
               for match in HARNESS_CALL.finditer(code))


def test_directory(path: str) -> str | None:
    """The parity test directory holding `path`, the path itself for a file directly in
    src/tests/rust_parity/, or None for the shared harness and files elsewhere."""
    parts = path.split("/")
    prefix = PARITY_DIRECTORY.split("/")
    if parts[:len(prefix)] != prefix or len(parts) <= len(prefix):
        return None
    name = parts[len(prefix)]
    if name == SHARED_HARNESS:
        return None
    return "/".join(prefix + [name])


def is_loose_file(path: str) -> bool:
    """A file directly in src/tests/rust_parity/, outside any test directory."""
    return len(path.split("/")) == len(PARITY_DIRECTORY.split("/")) + 1


def reported(path: str, text_of) -> str | None:
    """What the scan reports for `path`: its test directory when it declares, or the loose file."""
    directory = test_directory(path)
    if directory is None:
        return None
    if is_loose_file(path) or declares_deviations(text_of(path)):
        return directory
    return None


def declaring_in_checkout(root: Path) -> set[str]:
    base = root / PARITY_DIRECTORY
    if not base.is_dir():
        return set()
    paths = [path.relative_to(root).as_posix() for path in sorted(base.rglob("*")) if path.is_file()]
    found = (reported(path, lambda relative: (root / relative).read_text(errors="replace")) for path in paths)
    return {directory for directory in found if directory}


def git(repository: str, *arguments: str) -> str:
    result = subprocess.run(["git", "-C", repository, *arguments], capture_output=True, text=True,
                            errors="replace")
    if result.returncode != 0:
        print(f"check_parity_deviations: git {' '.join(arguments)}: {result.stderr.strip()}", file=sys.stderr)
        sys.exit(UNREADABLE_EXIT)
    return result.stdout


def declaring_at_revision(repository: str, revision: str) -> set[str]:
    paths = git(repository, "ls-tree", "-r", "--name-only", revision, "--", PARITY_DIRECTORY).splitlines()
    found = (reported(path, lambda relative: git(repository, "show", f"{revision}:{relative}")) for path in paths)
    return {directory for directory in found if directory}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--root", type=Path, help="a checkout to scan")
    source.add_argument("--git", help="a repository to read --rev from")
    parser.add_argument("--rev", help="the revision to scan (with --git)")
    arguments = parser.parse_args()
    if arguments.git and not arguments.rev:
        parser.error("--git needs --rev")
    declaring = (declaring_in_checkout(arguments.root) if arguments.root
                 else declaring_at_revision(arguments.git, arguments.rev))
    for directory in sorted(declaring):
        print(directory)
    return 0


if __name__ == "__main__":
    sys.exit(main())
