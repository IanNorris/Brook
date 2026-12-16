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

Detection is deliberately broad: a test declares deviations when any of its
sources names DeclaredDeviations, or calls Main or Replay with four or more
arguments. Comments and string literals are ignored. The shared harness,
src/tests/rust_parity/common/, is on the review list itself and is not scanned.

Usage:
  check_parity_deviations.py --root DIR           scan a checkout
  check_parity_deviations.py --git DIR --rev SHA  scan a revision of a repository
Prints one parity test directory per line (repository-relative), sorted.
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
SOURCE_SUFFIXES = (".cpp", ".h", ".hpp", ".inc")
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
    """The parity test directory holding `path`, or None for the shared harness and other files."""
    parts = path.split("/")
    prefix = PARITY_DIRECTORY.split("/")
    if parts[:len(prefix)] != prefix or len(parts) < len(prefix) + 2:
        return None
    name = parts[len(prefix)]
    if name == SHARED_HARNESS or not path.endswith(SOURCE_SUFFIXES):
        return None
    return "/".join(prefix + [name])


def declaring_in_checkout(root: Path) -> set[str]:
    declaring = set()
    base = root / PARITY_DIRECTORY
    if not base.is_dir():
        return declaring
    for path in sorted(base.rglob("*")):
        relative = path.relative_to(root).as_posix()
        directory = test_directory(relative)
        if directory and path.is_file() and declares_deviations(path.read_text(errors="replace")):
            declaring.add(directory)
    return declaring


def git(repository: str, *arguments: str) -> str:
    result = subprocess.run(["git", "-C", repository, *arguments], capture_output=True, text=True,
                            errors="replace")
    if result.returncode != 0:
        print(f"check_parity_deviations: git {' '.join(arguments)}: {result.stderr.strip()}", file=sys.stderr)
        sys.exit(UNREADABLE_EXIT)
    return result.stdout


def declaring_at_revision(repository: str, revision: str) -> set[str]:
    declaring = set()
    for path in git(repository, "ls-tree", "-r", "--name-only", revision, "--", PARITY_DIRECTORY).splitlines():
        directory = test_directory(path)
        if directory and declares_deviations(git(repository, "show", f"{revision}:{path}")):
            declaring.add(directory)
    return declaring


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
