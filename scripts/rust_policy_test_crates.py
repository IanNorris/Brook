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

# Skipped only at the top of the repository (build output, vendored code, the rust/ workspace). Below
# src/ a directory with one of these names is an ordinary place for a crate to hide.
SKIPPED_TOP_LEVEL = {".git", "build", "target", "node_modules", "third_party", "vendor", "rust"}
SKIPPED_ANYWHERE = {".git", "__pycache__"}
CARGO_OUTPUT = "target"
TEST_ROOT = "src/tests/"
# Export prefixes a test-only staticlib may use. brook_rust_test_ is the kernel's own test-hook
# namespace (for example brook_rust_test_runtime_panic), so a twin may not use it.
TEST_SYMBOL_PREFIXES = ("brook_rust_parity_", "brook_rust_fixture_")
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
# include! splices code the scanner never reads, so it is refused outright. include_str! is
# refused for a .rs path or a computed path the checker cannot read; data files stay allowed.
INCLUDE = re.compile(r"\binclude\s*!")
INCLUDE_STR = re.compile(r"\binclude_str\s*!\s*\(")
# Every attribute, outer (#[...]) or inner (#![...]). A path inside one (even under cfg_attr)
# is a module from outside the tree.
ATTRIBUTE_START = re.compile(r"#\s*!?\s*\[")
PATH_KEY = re.compile(r"\bpath\b")
NON_VALUE = re.compile(r"\*\s*(?:const|mut)\b|&|\bfn\s*\(|\bdyn\b|\bimpl\b|\bunsafe\b")


def crate_manifests(root):
    for directory, subdirs, names in os.walk(root):
        top = Path(directory) == root
        subdirs[:] = [name for name in subdirs
                      if name not in SKIPPED_ANYWHERE and not (top and name in SKIPPED_TOP_LEVEL)]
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
    # Each of these can pull in a file the scanner never reads (outside the crate or unlisted).
    for match in INCLUDE.finditer(code):
        source.error(match.start(), "test-only crate may not include! code")
    for match in INCLUDE_STR.finditer(code):
        # Only a plain string literal can be checked; a computed path is refused.
        literal = re.match(r'\s*"([^"\n]*)"\s*\)', source.text[match.end():])
        if literal is None or literal[1].endswith(".rs"):
            source.error(match.start(), "test-only crate may not include_str! a Rust source")
    for match in ATTRIBUTE_START.finditer(code):
        opening = match.end() - 1
        closing = source.pairs.get(opening)
        if closing is not None and PATH_KEY.search(code, opening, closing):
            source.error(match.start(), "test-only crate may not use #[path] (also under cfg_attr); modules come from its own tree")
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


def is_linkable(data):
    return "package" in data and bool({"staticlib", "cdylib"} & set(data.get("lib", {}).get("crate-type", [])))


def path_dependency_manifests(manifest, data, error):
    """Manifests of the path dependencies; any other kind of dependency cannot be inspected."""
    tables = [data] + list(data.get("target", {}).values())
    for table in tables:
        for name in DEPENDENCY_TABLES:
            for dependency_name, dependency in table.get(name, {}).items():
                if not (isinstance(dependency, dict) and "path" in dependency):
                    error(f"test staticlib dependency {dependency_name} must be a path dependency; "
                          "other sources cannot be checked against this policy")
                    continue
                yield (manifest.parent / dependency["path"]).resolve() / "Cargo.toml"


def crate_closure(root, manifest, data, error):
    """The crate and every path dependency outside rust/ (rust/ crates have their own policy)."""
    seen = {manifest.resolve()}
    pending = [(manifest, data)]
    while pending:
        current, current_data = pending.pop()
        yield current, current_data
        for dependency in path_dependency_manifests(current, current_data, error):
            if dependency in seen or inside(dependency, (root / "rust").resolve()):
                continue
            if not inside(dependency, root.resolve()) or not dependency.exists():
                error(f"path dependency {dependency} is missing or outside the repository")
                continue
            seen.add(dependency)
            pending.append((dependency, tomllib.loads(dependency.read_text())))


def source_files(directory):
    for walked, subdirs, names in os.walk(directory):
        subdirs[:] = [name for name in subdirs if name not in SKIPPED_ANYWHERE
                      and not (Path(walked) == directory and name == CARGO_OUTPUT)]
        for name in names:
            if name.endswith(".rs"):
                yield Path(walked) / name


def check_crate(root, manifest, data, errors):
    relative = manifest.parent.relative_to(root).as_posix()
    label = f"{manifest.relative_to(root).as_posix()}:1: "

    def error(message):
        errors.append(label + message)

    if not relative.startswith(TEST_ROOT):
        error(f"crates outside rust/ must live under {TEST_ROOT}")
    check_dependencies(root, manifest, data, error)
    if not is_linkable(data):
        return
    if "workspace" not in data:
        error("a test-only staticlib needs its own [workspace]")
    # The staticlib links its path dependencies, so their sources answer to the same rules.
    for member, _ in crate_closure(root, manifest, data, error):
        for path in source_files(member.parent):
            source = Source(path.relative_to(root).as_posix(), path.read_text(), errors)
            check_source(source, member.parent.relative_to(root).as_posix())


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
    """rustfmt --check over each test-only staticlib crate and its path dependencies.

    A missing rustfmt is an error when there is a crate to check: a skipped check that still
    prints success would hide unformatted code.
    """
    configuration = root / "rust" / "rustfmt.toml"
    errors = []
    entries = []
    for manifest in crate_manifests(root):
        data = tomllib.loads(manifest.read_text())
        if not is_linkable(data):
            continue
        for member, member_data in crate_closure(root, manifest, data, errors.append):
            entries.append((member, member_data))
    if not entries:
        return errors
    rustfmt = rustfmt_path()
    if rustfmt is None:
        return errors + ["rust policy: rustfmt not found; run inside nix-shell (the formatting check cannot be skipped)"]
    for member, member_data in entries:
        entry = member.parent / member_data.get("lib", {}).get("path", "src/lib.rs")
        command = [rustfmt, "--check", "--edition", member_data["package"].get("edition", "2021")]
        if configuration.exists():
            command += ["--config-path", str(configuration)]
        if not entry.exists():
            continue
        result = subprocess.run(command + [str(entry)], capture_output=True, text=True)
        if result.returncode != 0:
            errors.append(f"{member.parent.relative_to(root)}:1: rustfmt differences (run rustfmt with rust/rustfmt.toml)")
    return errors
