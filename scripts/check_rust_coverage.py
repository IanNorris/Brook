#!/usr/bin/env python3
"""Function-coverage gate for the Rust workspace (CODE-RULES section 6).

Every function in brook_shared and in the brook_kernel category modules must be
hit by at least one host unit test. The check runs `cargo llvm-cov` on the host
(or reads a report it produced earlier) and fails, naming each function, when
one has zero hits.

Counting rules (PLAN.md section 4, test layer 1):
  * Generic functions count once: every instantiation of one source function
    shares its source span, so the span is the key, and any instantiation with
    a hit covers it.
  * Closures, async blocks and nested items are attributed to their enclosing
    function: a record whose span lies inside another record's span in the same
    file is folded into the outermost one. Derived impls are not instrumented
    by rustc (`#[automatically_derived]`), so they never appear.
  * Exemptions come only from the reviewed list rust/policy/coverage-exempt.txt.
    Code under cfg(target_os = "none") is never compiled on the host, so it
    needs no entry.

Exit codes: 0 pass, 1 uncovered functions or a bad exemption list, 2 usage or
tool failure.
"""

from __future__ import annotations

import argparse
import dataclasses
import json
import os
import re
import subprocess
import sys
from pathlib import Path

# Source trees the gate covers, relative to the repository root.
DefaultScopeDirectories = ("rust/shared/src", "rust/kernel/src")
DefaultExemptList = "rust/policy/coverage-exempt.txt"
DefaultWorkspace = "rust"

# Indices into an llvm-cov export region: [lineStart, columnStart, lineEnd,
# columnEnd, executionCount, fileId, expandedFileId, kind].
RegionLineStart = 0
RegionColumnStart = 1
RegionLineEnd = 2
RegionColumnEnd = 3
RegionFileId = 5
# File id 0 is the function's own file (filenames[0]); other ids are macro
# expansions, whose spans would not nest with the function's.
OwnFileId = 0

NoCoverageDataMessage = "no coverage data found"
EmptyReport = {"type": "llvm.coverage.json.export", "data": [{"functions": [], "files": []}]}

FunctionNamePattern = re.compile(r"\bfn\s+([A-Za-z_][A-Za-z0-9_]*)")


class ToolFailure(Exception):
    """cargo llvm-cov could not produce a report."""


@dataclasses.dataclass(frozen=True)
class SourcePosition:
    line: int
    column: int


@dataclasses.dataclass
class SourceFunction:
    """One source-level function: all instantiations of one span."""

    file: Path
    start: SourcePosition
    end: SourcePosition
    mangled_names: list[str]
    hits: int

    def contains(self, other: "SourceFunction") -> bool:
        return (
            self.file == other.file
            and (self.start.line, self.start.column) <= (other.start.line, other.start.column)
            and (other.end.line, other.end.column) <= (self.end.line, self.end.column)
            and (self.start, self.end) != (other.start, other.end)
        )


@dataclasses.dataclass
class Exemption:
    path: str  # repository-relative file, or directory ending in "/"
    function: str | None  # source name of one function, or None for the whole path
    reason: str
    line_number: int
    used: bool = False

    def matches(self, relative_path: str, function_name: str | None) -> bool:
        if self.path.endswith("/"):
            path_matches = relative_path.startswith(self.path)
        else:
            path_matches = relative_path == self.path
        if not path_matches:
            return False
        return self.function is None or self.function == function_name


def parse_exemptions(path: Path) -> tuple[list[Exemption], list[str]]:
    """Read `PATH[::function] | reason` lines. A reason is mandatory."""
    exemptions: list[Exemption] = []
    errors: list[str] = []
    if not path.exists():
        return exemptions, errors
    for line_number, raw_line in enumerate(path.read_text().splitlines(), start=1):
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        target, separator, reason = line.partition("|")
        target = target.strip()
        reason = reason.strip()
        if not separator or not reason:
            errors.append(f"{path}:{line_number}: exemption needs a reason: 'PATH[::function] | reason'")
            continue
        file_part, _, function_part = target.partition("::")
        exemptions.append(
            Exemption(
                path=file_part.strip(),
                function=function_part.strip() or None,
                reason=reason,
                line_number=line_number,
            )
        )
    return exemptions, errors


def run_cargo_llvm_cov(workspace: Path, report_path: Path) -> None:
    command = [
        os.environ.get("BROOK_CARGO_LLVM_COV", "cargo"),
        "llvm-cov",
        "--offline",
        "--locked",
        "--workspace",
        "--json",
        "--output-path",
        str(report_path),
    ]
    result = subprocess.run(command, cwd=workspace, stderr=subprocess.PIPE, text=True)
    sys.stderr.write(result.stderr)
    if result.returncode == 0:
        return
    # An almost empty workspace (only placeholders) has no instrumented
    # function, and llvm-cov refuses to export that. The tests ran and passed
    # by then, so it is an empty report, not a failure.
    if NoCoverageDataMessage in result.stderr and "test result: FAILED" not in result.stderr:
        report_path.write_text(json.dumps(EmptyReport))
        print("check_rust_coverage: no instrumented functions in the workspace yet")
        return
    raise ToolFailure(f"{' '.join(command)} failed with exit code {result.returncode}")


def function_span(record: dict) -> tuple[SourcePosition, SourcePosition] | None:
    own_regions = [region for region in record["regions"] if region[RegionFileId] == OwnFileId]
    if not own_regions:
        return None
    start = min((region[RegionLineStart], region[RegionColumnStart]) for region in own_regions)
    end = max((region[RegionLineEnd], region[RegionColumnEnd]) for region in own_regions)
    return SourcePosition(*start), SourcePosition(*end)


def collect_source_functions(report: dict) -> list[SourceFunction]:
    by_span: dict[tuple, SourceFunction] = {}
    for export in report["data"]:
        for record in export["functions"]:
            span = function_span(record)
            if span is None or not record["filenames"]:
                continue
            file = Path(record["filenames"][0]).resolve()
            key = (file, span)
            function = by_span.get(key)
            if function is None:
                function = SourceFunction(file, span[0], span[1], [], 0)
                by_span[key] = function
            function.mangled_names.append(record["name"])
            function.hits += record["count"]
    return list(by_span.values())


def fold_enclosed(functions: list[SourceFunction]) -> list[SourceFunction]:
    """Attribute closures and nested items to their outermost enclosing function."""
    by_file: dict[Path, list[SourceFunction]] = {}
    for function in functions:
        by_file.setdefault(function.file, []).append(function)
    result: list[SourceFunction] = []
    for file_functions in by_file.values():
        outermost = [f for f in file_functions if not any(other.contains(f) for other in file_functions)]
        for function in file_functions:
            if any(function is container for container in outermost):
                continue
            container = next(c for c in outermost if c.contains(function))
            container.hits += function.hits
        result.extend(outermost)
    return result


def source_name(function: SourceFunction, source_cache: dict[Path, list[str]]) -> str | None:
    if function.file not in source_cache:
        try:
            source_cache[function.file] = function.file.read_text().splitlines()
        except OSError:
            source_cache[function.file] = []
    lines = source_cache[function.file]
    line_index = function.start.line - 1
    if 0 <= line_index < len(lines):
        match = FunctionNamePattern.search(lines[line_index], max(function.start.column - 1, 0))
        if match is None:
            match = FunctionNamePattern.search(lines[line_index])
        if match is not None:
            return match.group(1)
    return None


def check(report: dict, root: Path, scope: list[str], exemptions: list[Exemption]) -> list[str]:
    scope_paths = [(root / directory).resolve() for directory in scope]
    in_scope = [
        f
        for f in fold_enclosed(collect_source_functions(report))
        if any(f.file.is_relative_to(directory) for directory in scope_paths)
    ]
    source_cache: dict[Path, list[str]] = {}
    failures = []
    for function in sorted(in_scope, key=lambda f: (str(f.file), f.start.line, f.start.column)):
        relative_path = function.file.relative_to(root.resolve()).as_posix()
        name = source_name(function, source_cache)
        exemption = next((e for e in exemptions if e.matches(relative_path, name)), None)
        if exemption is not None:
            exemption.used = True
            continue
        if function.hits == 0:
            label = f"fn {name}" if name else function.mangled_names[0]
            failures.append(f"{relative_path}:{function.start.line}:{function.start.column}: {label} has no test hits")
    return failures


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parent.parent, help="repository root")
    parser.add_argument("--workspace", default=DefaultWorkspace, help="Cargo workspace, relative to --root")
    parser.add_argument("--exempt", default=DefaultExemptList, help="exemption list, relative to --root")
    parser.add_argument("--scope", action="append", help="covered source directory relative to --root (repeatable)")
    parser.add_argument("--report", type=Path, help="read this llvm-cov JSON report instead of running cargo llvm-cov")
    parser.add_argument("--keep-report", type=Path, help="where to write the report when running cargo llvm-cov")
    arguments = parser.parse_args(argv)

    root = arguments.root.resolve()
    exemptions, errors = parse_exemptions(root / arguments.exempt)
    for error in errors:
        print(error, file=sys.stderr)

    try:
        if arguments.report is not None:
            report_path = arguments.report
        else:
            report_path = arguments.keep_report or (root / arguments.workspace / "target" / "llvm-cov-functions.json")
            report_path.parent.mkdir(parents=True, exist_ok=True)
            run_cargo_llvm_cov(root / arguments.workspace, report_path.resolve())
        report = json.loads(report_path.read_text())
    except (ToolFailure, OSError, json.JSONDecodeError) as error:
        print(f"check_rust_coverage: {error}", file=sys.stderr)
        return 2

    failures = check(report, root, arguments.scope or list(DefaultScopeDirectories), exemptions)
    for exemption in exemptions:
        if not exemption.used and not (root / exemption.path).exists():
            failures.append(f"{arguments.exempt}:{exemption.line_number}: exempt path {exemption.path} does not exist")
    for failure in failures:
        print(failure, file=sys.stderr)
    if failures or errors:
        print(f"check_rust_coverage: FAIL ({len(failures) + len(errors)} problems)", file=sys.stderr)
        return 1
    print("check_rust_coverage: OK, every covered function has test hits")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
