#!/usr/bin/env python3
"""Enforce Brook Rust policy on source files, including inactive cfg branches."""
import argparse
from pathlib import Path
import re
import sys
import tomllib

sys.dont_write_bytecode = True
from check_rust_unsafe_registry import candidate_files
from rust_policy_source import Source, blank
from rust_policy_imports import Declarations, check_exclusions, check_imports
from rust_policy_test_crates import check_formatting, check_test_crates
from rust_policy_unsafe import check_unsafe

ROOT = Path(__file__).resolve().parents[1]
CENTRAL = ("rust/kernel/src/runtime/", "rust/loader/src/runtime/",
           "rust/kernel/src/memory/RawMemoryAccess/")
# forbid propagates irreversibly into children. Check these parents directly
# so their runtime, export and raw access descendants can use the approved ABI.
ROUTING = {"rust/kernel/src/lib.rs", "rust/loader/src/lib.rs", "rust/kernel/src/memory/mod.rs"}
TITLE = re.compile(r"[A-Z][A-Za-z0-9]*")
WORDS = re.compile(r"[A-Z]+(?=[A-Z][a-z]|[^A-Za-z]|$)|[A-Z]?[a-z]+")
MACHINE = re.compile(r"(?<![a-z0-9])(?:dell|rtx\d*|tu\d{3}|bdw|broadwell|thinkpad|"
                     r"optiplex|latitude|alienware|turing|geforce|quadro)(?![a-z0-9])", re.I)
NUMBER = re.compile(
    r"\b(0x[\da-fA-F_]+|0o[0-7_]+|0b[01_]+|\d[\d_]*(?:\.\d[\d_]*)?(?:[eE][+-]?[\d_]+)?)"
    r"(?:[ui](?:8|16|32|64|128|size)|f(?:32|64))?\b"
)
DECLARATION = re.compile(r"\b(fn|struct|trait|type|enum|union|mod|let|static|const)\s+"
                         r"(?:mut\s+)?(?:r#)?([A-Za-z_]\w*)")
ALLOCATION = re.compile(r"\b(?:Box\s*::\s*new|String\s*::\s*from|vec\s*!|format\s*!|"
                        r"Vec\s*::\s*push)\s*[\[({]")

LINTS = {
    "rust": ("unsafe_op_in_unsafe_fn",),
    "clippy": ("undocumented_unsafe_blocks", "missing_safety_doc", "unwrap_used",
               "expect_used", "panic", "large_stack_arrays", "todo", "dbg_macro"),
}
PROTECTED = {"warnings", "clippy::all", *LINTS["rust"],
             *("clippy::" + name for name in LINTS["clippy"])}
# Rust traits prescribe the spelling of these items. An unrelated local
# binding or a longer name containing the same abbreviation is still checked.
STANDARD_ITEMS = {
    "type": {"Err"},
    "fn": {"write_str", "from_str", "as_ref", "len", "alloc", "alloc_zeroed"},
}


def variants(source):
    """Yield top-level variant identifiers without entering payloads."""
    for declaration in re.finditer(r"\benum\s+\w+[^{;]*\{", source.code):
        opening = declaration.end() - 1
        end = source.pairs.get(opening, opening)
        pos = opening + 1
        while pos < end:
            if source.code[pos] == "#":
                pos = source.code.find("[", pos, end)
                if pos < 0:
                    break
                pos = source.pairs.get(pos, pos) + 1
            elif source.code[pos].isspace():
                pos += 1
            else:
                if match := re.compile(r"\w+").match(source.code, pos):
                    yield match
                while pos < end and source.code[pos] != ",":
                    pos = source.pairs.get(pos, pos) + 1
                pos += 1


def check_names(source, abbreviations):
    def name_at(name, offset):
        for word in WORDS.findall(name):
            if word.lower() in abbreviations:
                source.error(offset, f"{name}: use {abbreviations[word.lower()]} instead of {word}")

    path = Path(source.path)
    if path.parts[2:3] == ("src",):
        for directory in path.parts[3:-1]:
            name_at(directory, 0)
    if path.name not in ("mod.rs", "lib.rs", "main.rs", "build.rs"):
        if not TITLE.fullmatch(path.stem):
            source.error(0, "Rust files must use TitleCase")
        name_at(path.stem, 0)
    for match in DECLARATION.finditer(source.code):
        kind, name = match.groups()
        if name == "_" or name in STANDARD_ITEMS.get(kind, ()):
            continue
        # A let pattern may name a constructor or a qualified path first.
        if kind == "let" and re.match(r"\s*(?:\(|\{|::)", source.code[match.end():]):
            continue
        # Exclude *const T pointers and const fn qualifiers.
        if kind == "const" and not re.match(r"\s*:(?!:)", source.code[match.end():]):
            continue
        if kind in ("static", "const") and not TITLE.fullmatch(name):
            source.error(match.start(), f"{kind} {name} must use TitleCase")
        name_at(name, match.start(2))

    for variant in variants(source):
        name_at(variant[0], variant.start())
    # Named fields and parameters, excluding paths with a double colon.
    for item in re.finditer(r"[(,{]\s*(?:pub(?:\([^)]*\))?\s+)?(?:mut\s+)?"
                            r"(?:r#)?([a-z_]\w*)\s*:(?!:)", source.code):
        name_at(item[1], item.start(1))
    for pattern in re.finditer(r"\blet\s+[\w:]+\s*\(([^()]*)\)|"
                               r"(?:[=(,]|\bmove)\s*\|([^|{};]*)\|", source.code):
        group = 1 if pattern[1] is not None else 2
        for binding in re.finditer(r"(?:^|,)\s*(?:mut\s+)?([a-z_]\w*)\b", pattern[group]):
            name_at(binding[1], pattern.start(group) + binding.start(1))


def outside_tests(source):
    code = list(source.code)
    for start, end, attr in source.attributes():
        for lint in re.finditer(r"\b(?:warn|allow|expect)\(([^)]*)\)", attr):
            for name in lint[1].split(","):
                if name in PROTECTED:
                    source.error(start, f"cannot weaken workspace lint {name}")
        if attr in ("#[cfg(test)]", "#[test]"):
            stop = source.item_end(end)
            code[start:stop] = blank(source.code[start:stop])
        if "cfg" in attr and MACHINE.search(source.text[start:end]):
            source.error(start, "machine-specific cfg")
    for match in re.finditer(r"\bcfg\s*!\s*[(\[{]", source.code):
        end = source.pairs.get(match.end() - 1, match.end())
        if MACHINE.search(source.text[match.start():end]):
            source.error(match.start(), "machine-specific cfg")
    return "".join(code)


def check_numbers(source, code):
    # Enum discriminants are named constants. Layout attributes require
    # literals. Generic arguments and static initializers can use named consts.
    values = list(code)
    for match in re.finditer(r"\bconst\s+\w+\s*:(?!:)", code):
        end = source.item_end(match.end())
        values[match.start():end] = blank(code[match.start():end])
    for variant in variants(source):
        if assignment := re.compile(r"\s*=\s*-?\s*").match(code, variant.end()):
            if number := NUMBER.match(code, assignment.end()):
                values[number.start():number.end()] = blank(number[0])
    for start, end, attr in source.attributes():
        if attr.startswith("#[repr("):
            values[start:end] = blank(code[start:end])
    for match in NUMBER.finditer("".join(values)):
        prefix = code[max(0, match.start() - 2):match.start()]
        if prefix.endswith(".") and prefix != "..":
            continue  # tuple field, e.g. pair.3
        literal = match[1].replace("_", "")
        try:
            number = int(literal, 0 if literal.startswith(("0x", "0b", "0o")) else 10)
        except ValueError:
            number = None
        if number in (0, 1, 2):
            continue
        line = source.line(match.start())
        reason = source.comments.get(line, "")
        before = source.comments.get(line - 1, "")
        if line > 1 and source.text[source.starts[line - 2]:source.starts[line - 1]].strip() != before:
            before = ""
        if not any(re.match(r"//\s*literal:\s*\S", note) for note in (before, reason)):
            source.error(match.start(), f"give {match[0]} a named const or // literal: reason")


def check_file(root, path, abbreviations, declarations, errors):
    relative = path.relative_to(root).as_posix()
    source = Source(relative, path.read_text(), errors)
    central = relative.startswith(CENTRAL) or relative == "rust/kernel/src/memory/RawMemoryAccess.rs"
    exports = relative.startswith(("rust/kernel/src/exports/", "rust/loader/src/exports/"))
    routing = relative in ROUTING
    check_unsafe(root, source, central, exports, routing)
    check_names(source, abbreviations)
    code = outside_tests(source)
    for match in re.finditer(r"\bstd\b", code):
        source.error(match.start(), "std requires #[cfg(test)]")
    if relative.startswith("rust/kernel/src/") and not central:
        for match in ALLOCATION.finditer(code):
            source.error(match.start(), "use a fallible allocation helper")
    check_numbers(source, code)
    check_imports(source, declarations)


def check_manifest(path, root, errors):
    text = path.read_text()
    data = tomllib.loads(text)
    if "workspace" in data:
        lints = data["workspace"].get("lints", {})
        for group, names in LINTS.items():
            for name in names:
                if lints.get(group, {}).get(name) != "deny":
                    errors.append(f"{path.relative_to(root)}:1: workspace must deny {name}")
    if "package" in data and data.get("lints", {}).get("workspace") is not True:
        errors.append(f"{path.relative_to(root)}:1: crate must inherit workspace lints")
    for feature in data.get("features", {}):
        if MACHINE.search(feature):
            line = text.count("\n", 0, text.find(feature)) + 1
            errors.append(f"{path.relative_to(root)}:{line}: machine-specific feature {feature}")


# Test-only C++ reference copies (src/tests/rust_parity/reference, decision 23 Dec) must never reach the
# shipped code: no kernel, driver, bootloader or tool source may include one.
REFERENCE_INCLUDE = re.compile(r'^\s*#\s*include\s*["<]([^">]*\breference/[^">]*)[">]', re.M)
REFERENCE_GUARDED_TREES = ("src/kernel", "src/drivers", "src/bootloader", "src/shared", "tools")
REFERENCE_SUFFIXES = {".c", ".cc", ".cpp", ".h", ".hh", ".hpp", ".inc"}


def check_reference_isolation(root, errors):
    for tree in REFERENCE_GUARDED_TREES:
        base = root / tree
        if not base.exists():
            continue
        for path in sorted(base.rglob("*")):
            if not path.is_file() or path.suffix not in REFERENCE_SUFFIXES:
                continue
            text = path.read_text(errors="replace")
            for match in REFERENCE_INCLUDE.finditer(text):
                line = text.count("\n", 0, match.start()) + 1
                errors.append("%s:%d: includes a test-only reference copy (%s); "
                              "src/tests/rust_parity/reference may only be used by tests"
                              % (path.relative_to(root).as_posix(), line, match.group(1)))


def check_tree(root):
    errors = []
    words = root / "rust/policy/abbreviations.txt"
    abbreviations = dict(line.split(None, 1) for line in words.read_text().splitlines()
                         if line.strip() and not line.lstrip().startswith("#"))
    paths = [path for path in candidate_files(root) if path.suffix == ".rs"]
    declarations = Declarations(root)
    if not paths:
        errors.append("rust:1: no Rust sources found")
    for path in paths:
        check_file(root, path, abbreviations, declarations, errors)
    for manifest in (root / "rust").rglob("Cargo.toml"):
        if "target" not in manifest.relative_to(root).parts:
            check_manifest(manifest, root, errors)
    errors += check_test_crates(root)
    check_exclusions(root, declarations, errors)
    check_reference_isolation(root, errors)
    header = Path("src/rust_interface/generated/brook_rust.h")
    if (root / header).exists():
        source = Source(header, (root / header).read_text(), errors)
        for match in re.finditer(r"\b(?:float|double)\b", source.code):
            source.error(match.start(), "floating point is forbidden in the C ABI")
    return errors


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    args = parser.parse_args()
    try:
        errors = check_tree(args.root.resolve())
    except (OSError, ValueError) as error:
        parser.error(str(error))
    # rustfmt is a toolchain check, so it runs here and not in check_tree, whose callers use fixture trees.
    errors += check_formatting(args.root.resolve())
    if errors:
        print(*errors, sep="\n", file=sys.stderr)
        return 1
    print("Rust policy passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
