#!/usr/bin/env python3
"""check_test_names.py -- fail when a host test silently disappears (task #32).

The gate's "all pass after one rerun" rule cannot see a test that is no longer
registered: a test lost to a build option, a glob or an if() block simply stops
being run. This compares the host-test names the gate selects (`ctest -N` with
--selection, the gate's own `-LE stress`, on a fresh configure of src/tests/host)
at <sha> against <base>, so a test relabelled `stress` counts as gone. A name
missing at <sha> fails the check unless a commit in
<base>..<sha> carries a `Removes-Test: <name>` trailer naming it, for example
a golden capture deleted at its cutover (#33). Any other disappearance is a
silent loss. This is the same rule the bootstrap gate applied.

Each commit is configured from `git archive` (plus its submodules, archived
from the checkout's submodule repositories, for those checked out) in a temporary directory, so the
check never touches a build directory. Name lists depend only on the tree and
the selection, so they are cached in --names-dir as
<tree>.<selection digest>.test-names.txt. The trailers are read fresh on every
run.

Usage: check_test_names.py --root DIR --base SHA --sha SHA --names-dir DIR --selection "ARGS"
Exit codes: 0 no undeclared removal, 1 a test disappeared or a configure
failed, 2 usage.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

HostTestsSource = "src/tests/host"
RemovalTrailer = "Removes-Test"
# Enough hex digits of the selection's digest to tell selections apart in a file name.
SelectionDigestLength = 12
# `ctest -N` lists each test as "  Test  #12: name".
CTestListedName = re.compile(r"^\s*Test\s+#\d+:\s+(\S+)\s*$")


class CheckFailure(Exception):
    """A configure or git step failed; the message says which."""


def run(command: list[str], cwd: Path | None = None, stdin: bytes | None = None) -> bytes:
    result = subprocess.run(command, cwd=cwd, input=stdin, capture_output=True)
    if result.returncode != 0:
        raise CheckFailure(f"{' '.join(command)} failed: {result.stderr.decode(errors='replace').strip()}")
    return result.stdout


def git(root: Path, *arguments: str) -> str:
    return run(["git", "-C", str(root), *arguments]).decode()


def extract_commit(root: Path, commit: str, destination: Path) -> None:
    """Write <commit>'s tree, and each submodule at its recorded commit, under destination."""
    archive = run(["git", "-C", str(root), "archive", commit])
    run(["tar", "-x", "-C", str(destination)], stdin=archive)
    for line in git(root, "ls-tree", "-r", commit).splitlines():
        mode_type_object, path = line.split("\t", 1)
        mode, kind, submodule_commit = mode_type_object.split()
        if kind != "commit":
            continue
        submodule_repository = root / path
        if not (submodule_repository / ".git").exists():
            # Not checked out here, so the gated build cannot use it either; a
            # configure that needs it fails loudly below.
            continue
        (destination / path).mkdir(parents=True, exist_ok=True)
        run(["tar", "-x", "-C", str(destination / path)],
            stdin=run(["git", "-C", str(submodule_repository), "archive", submodule_commit]))


def configure_and_list(source_root: Path, build_directory: Path, selection: list[str]) -> list[str]:
    compilers = [f"-DCMAKE_{language}_COMPILER={os.environ[variable]}"
                 for language, variable in (("CXX", "HOST_CXX"), ("C", "HOST_CC")) if os.environ.get(variable)]
    run(["cmake", "-S", str(source_root / HostTestsSource), "-B", str(build_directory), "-G", "Ninja",
         f"-DBROOK_ROOT={source_root}", *compilers])
    listing = run(["ctest", "--test-dir", str(build_directory), "-N", *selection]).decode()
    return sorted({match.group(1) for line in listing.splitlines() if (match := CTestListedName.match(line))})


def registered_names(root: Path, commit: str, names_directory: Path, selection: list[str]) -> list[str]:
    """The host-test names the selection picks at <commit>, cached by tree and selection."""
    tree = git(root, "rev-parse", f"{commit}^{{tree}}").strip()
    selection_digest = hashlib.sha256(" ".join(selection).encode()).hexdigest()[:SelectionDigestLength]
    cache = names_directory / f"{tree}.{selection_digest}.test-names.txt"
    if cache.is_file():
        return cache.read_text().split()
    with tempfile.TemporaryDirectory(prefix="brook-test-names-") as scratch:
        source, build = Path(scratch) / "source", Path(scratch) / "build"
        source.mkdir()
        extract_commit(root, commit, source)
        names = configure_and_list(source, build, selection)
    names_directory.mkdir(parents=True, exist_ok=True)
    cache.write_text("".join(f"{name}\n" for name in names))
    return names


def declared_removals(root: Path, base: str, sha: str) -> set[str]:
    """Names in Removes-Test trailers of the commits in base..sha (comma-separated values allowed)."""
    trailers = git(root, "log", f"--format=%(trailers:key={RemovalTrailer},valueonly)", f"{base}..{sha}")
    return {value.strip() for line in trailers.splitlines() for value in line.split(",") if value.strip()}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--root", required=True, type=Path)
    parser.add_argument("--base", required=True)
    parser.add_argument("--sha", required=True)
    parser.add_argument("--names-dir", required=True, type=Path)
    parser.add_argument("--selection", required=True,
                        help="the ctest selection the gate runs, e.g. '-LE stress' (rust_gate.sh HOST_TEST_SELECTION)")
    arguments = parser.parse_args()
    try:
        selection = shlex.split(arguments.selection)
        base_names = registered_names(arguments.root, arguments.base, arguments.names_dir, selection)
        current_names = set(registered_names(arguments.root, arguments.sha, arguments.names_dir, selection))
        declared = declared_removals(arguments.root, arguments.base, arguments.sha)
    except CheckFailure as failure:
        print(f"check_test_names: FAIL: {failure}")
        return 1
    missing = [name for name in base_names if name not in current_names]
    explained = [name for name in missing if name in declared]
    unexplained = [name for name in missing if name not in explained]
    added = sorted(current_names - set(base_names))
    print(f"check_test_names: {len(base_names)} tests at base {arguments.base[:12]}, "
          f"{len(current_names)} at {arguments.sha[:12]}; {len(added)} added, {len(explained)} removed by a {RemovalTrailer} trailer")
    for name in explained:
        print(f"  declared removal: {name}")
    if unexplained:
        for name in unexplained:
            print(f"  MISSING: {name}")
        print(f"check_test_names: FAIL: {len(unexplained)} test(s) left the gated selection without a {RemovalTrailer} trailer. "
              f"If the removal is deliberate, add '{RemovalTrailer}: <name>' to the commit that drops it; "
              f"deleting or relabelling the test alone is not enough.")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
