"""Policy for Cargo crates outside rust/ (test-only crates), see docs/brook/unsafe-policy.md.

Kernel and loader code lives in rust/ and answers to the full policy. A crate elsewhere is
test scaffolding: a twin for the parity harness, a fixture for an audit. The rules keep it
from becoming a back door:

* it lives under src/tests/ and no rust/ crate depends on it or it on kernel or loader code;
* a crate that builds a staticlib (linkable into a C++ test) has its own [workspace], contains
  no `unsafe` except `#[unsafe(no_mangle)]` on safe `pub extern "C" fn`s that take and return
  plain values (no pointers, references or callbacks), imports nothing with `extern` and
  names every export with a test-specific prefix;
* rustfmt, with rust/rustfmt.toml, is clean on those crates.
"""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tomllib

from rust_policy_source import Source

SKIPPED_DIRECTORIES = {".git", "build", "target", "node_modules", "__pycache__", "third_party", "vendor"}
TEST_ROOT = "src/tests/"
# Export prefixes a test-only staticlib may use; none of them can collide with a kernel export,
# whose names are brook_rust_<category>_<module>_<verb> with a category from docs/brook/categories.md.
TEST_SYMBOL_PREFIXES = ("brook_rust_parity_", "brook_rust_fixture_", "brook_rust_test_")
# Known-bad controls for a scanner of the compiled objects. Each deliberately breaks a rule
# above (an unprefixed export, hand-written assembly) so the scanner can be shown to catch it.
KNOWN_BAD_FIXTURES = {"src/tests/test_rust_objects_audit/fixture"}
DEPENDENCY_TABLES = ("dependencies", "dev-dependencies", "build-dependencies")
KERNEL_CRATE_DIRECTORIES = ("kernel", "loader")

NO_MANGLE = re.compile(r"#\s*\[\s*unsafe\s*\(\s*no_mangle\s*\)\s*\]")
EXPORT = re.compile(
    r"#\s*\[\s*unsafe\s*\(\s*no_mangle\s*\)\s*\]\s*(?:#\s*\[[^\]]*\]\s*)*"
    r"pub\s+extern\s*\"\s*fn\s+(?P<name>\w+)\s*\(")
UNSAFE = re.compile(r"\bunsafe\b")
FOREIGN_IMPORT = re.compile(r"\bextern\s*(?:\"\s*)?\{")
INDIRECT_SYMBOL = re.compile(r"\b(?:no_mangle|export_name|link_name|link_section)\b|#\s*\[\s*link\b")
ASSEMBLY = re.compile(r"\b(?:global_|naked_)?asm\s*!")
NON_VALUE = re.compile(r"\*\s*(?:const|mut)\b|&|\bfn\s*\(|\bdyn\b|\bimpl\b|\bunsafe\b")


def crate_manifests(root):
    for directory, subdirs, names in os.walk(root):
        subdirs[:] = [name for name in subdirs if name not in SKIPPED_DIRECTORIES
                      and not (Path(directory) == root and name == "rust")]
        if "Cargo.toml" in names:
            yield Path(directory) / "Cargo.toml"


def dependency_paths(data):
    tables = [data]
    tables += [target for target in data.get("target", {}).values()]
    for table in tables:
        for name in DEPENDENCY_TABLES:
            for dependency in table.get(name, {}).values():
                if isinstance(dependency, dict) and "path" in dependency:
                    yield dependency["path"]


def inside(path, directory):
    return path == directory or directory in path.parents


def check_dependencies(root, manifest, data, error):
    directory = manifest.parent
    for dependency in dependency_paths(data):
        target = (directory / dependency).resolve()
        for name in KERNEL_CRATE_DIRECTORIES:
            if inside(target, (root / "rust" / name).resolve()):
                error(f"test crate must not depend on rust/{name}")


def check_rust_manifests(root, errors):
    """rust/ crates (kernel, loader, shared) must not depend on anything outside rust/."""
    rust = (root / "rust").resolve()
    for manifest in (root / "rust").rglob("Cargo.toml"):
        if "target" in manifest.relative_to(root).parts:
            continue
        data = tomllib.loads(manifest.read_text())
        for dependency in dependency_paths(data):
            if not inside((manifest.parent / dependency).resolve(), rust):
                errors.append(f"{manifest.relative_to(root)}:1: rust/ crate depends on {dependency}, outside rust/")


def check_source(source, relative_crate):
    code = source.code
    known_bad = relative_crate in KNOWN_BAD_FIXTURES
    without_exports = NO_MANGLE.sub(lambda match: " " * len(match[0]), code)
    for match in UNSAFE.finditer(without_exports):
        source.error(match.start(), "test-only crate may not use unsafe except #[unsafe(no_mangle)]")
    for match in FOREIGN_IMPORT.finditer(code):
        source.error(match.start(), "test-only crate may not import foreign symbols")
    if not known_bad:
        for match in ASSEMBLY.finditer(code):
            source.error(match.start(), "test-only crate may not use assembly")
    exports = list(EXPORT.finditer(code))
    for match in exports:
        name = match["name"]
        if not re.search(r'extern\s*"C"\s*fn\s+' + name + r"\b", source.text):
            source.error(match.start(), 'export requires extern "C"')
        if not known_bad and not name.startswith(TEST_SYMBOL_PREFIXES):
            source.error(match.start(), f"export {name} needs a test prefix: {', '.join(TEST_SYMBOL_PREFIXES)}")
        opening = match.end() - 1
        closing = source.pairs.get(opening, opening)
        body = code.find("{", closing)
        signature = code[opening:body if body >= 0 else closing]
        if NON_VALUE.search(signature):
            source.error(match.start(), "test export may take and return only plain values")
    # Anything that names a symbol but is not an export above (old-style #[no_mangle], export_name).
    named = len(INDIRECT_SYMBOL.findall(code)) - len(NO_MANGLE.findall(code))
    if len(NO_MANGLE.findall(code)) != len(exports) or named:
        source.error(0, "symbol attributes are allowed only as #[unsafe(no_mangle)] on pub extern \"C\" fn")


def check_crate(root, manifest, data, errors):
    relative = manifest.parent.relative_to(root).as_posix()
    label = f"{manifest.relative_to(root).as_posix()}:1: "

    def error(message):
        errors.append(label + message)

    if not relative.startswith(TEST_ROOT):
        error(f"crates outside rust/ must live under {TEST_ROOT}")
    check_dependencies(root, manifest, data, error)
    crate_types = data.get("lib", {}).get("crate-type", [])
    if "package" not in data or not {"staticlib", "cdylib"} & set(crate_types):
        return
    if "workspace" not in data:
        error("a test-only staticlib needs its own [workspace]")
    for directory, subdirs, names in os.walk(manifest.parent):
        subdirs[:] = [name for name in subdirs if name not in SKIPPED_DIRECTORIES]
        for name in names:
            if name.endswith(".rs"):
                path = Path(directory) / name
                source = Source(path.relative_to(root).as_posix(), path.read_text(), errors)
                check_source(source, relative)


def check_test_crates(root):
    errors = []
    check_rust_manifests(root, errors)
    for manifest in crate_manifests(root):
        check_crate(root, manifest, tomllib.loads(manifest.read_text()), errors)
    return errors


def rustfmt_path():
    cargo = os.environ.get("BROOK_CARGO")
    if cargo and (Path(cargo).parent / "rustfmt").exists():
        return str(Path(cargo).parent / "rustfmt")
    return shutil.which("rustfmt")


def check_formatting(root):
    """rustfmt --check over each test-only staticlib crate; None when rustfmt is unavailable."""
    rustfmt = rustfmt_path()
    if rustfmt is None:
        return None
    configuration = root / "rust" / "rustfmt.toml"
    errors = []
    for manifest in crate_manifests(root):
        data = tomllib.loads(manifest.read_text())
        if "package" not in data or not {"staticlib", "cdylib"} & set(data.get("lib", {}).get("crate-type", [])):
            continue
        entry = manifest.parent / data.get("lib", {}).get("path", "src/lib.rs")
        command = [rustfmt, "--check", "--edition", data["package"].get("edition", "2021")]
        if configuration.exists():
            command += ["--config-path", str(configuration)]
        result = subprocess.run(command + [str(entry)], capture_output=True, text=True)
        if result.returncode != 0:
            errors.append(f"{manifest.parent.relative_to(root)}:1: rustfmt differences (run rustfmt with rust/rustfmt.toml)")
    return errors
