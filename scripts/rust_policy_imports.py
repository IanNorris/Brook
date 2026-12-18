"""Foreign imports: every extern "C" function Rust calls needs a C-side declaration.

A Rust import is checked against the C side in one of two ways:
- cbindgen excludes it (rust/kernel/cbindgen.toml [export] exclude), because a
  C++ header already declares it (kmalloc, kfree, krealloc in heap.h), or because
  cbindgen cannot express it (brook_runtime_panic is [[noreturn]]);
- cbindgen emits it into src/rust_interface/generated/brook_rust.h, which the C++
  definition includes, so the C++ compiler checks the signature.

Anything else is a second declaration nobody compiles against, so it is refused.
"""
import re
import tomllib

from rust_policy_source import Source

EXTERN_BLOCK = re.compile(r'\bextern\s*"[^\n{]*\{')
FOREIGN_FUNCTION = re.compile(r"\bfn\s+(\w+)")
# cbindgen writes each emitted declaration as `<type> <name>(...);` at the start of a line.
HEADER_FUNCTION = re.compile(r"^[A-Za-z_][\w \*]*?\b(\w+)\s*\([^()]*\)\s*;", re.M)


def declared_names(root):
    """Names the C side sees: cbindgen exclusions, plus functions in the generated header."""
    names = set()
    config = root / "rust/kernel/cbindgen.toml"
    if config.exists():
        names.update(tomllib.loads(config.read_text()).get("export", {}).get("exclude", []))
    header = root / "src/rust_interface/generated/brook_rust.h"
    if header.exists():
        names.update(HEADER_FUNCTION.findall(header.read_text()))
    return names


def check_imports(source, declared):
    for block in EXTERN_BLOCK.finditer(source.code):
        # `extern "C" fn name() {` is an export or a callback type, not an import block.
        if FOREIGN_FUNCTION.search(block[0]):
            continue
        opening = block.end() - 1
        closing = source.pairs.get(opening)
        if closing is None:
            continue
        for function in FOREIGN_FUNCTION.finditer(source.code, opening, closing):
            name = function[1]
            if name not in declared:
                source.error(
                    function.start(1),
                    f"import {name} has no C declaration: add it to the cbindgen exclude list "
                    "(a C++ header declares it) or let cbindgen emit it into brook_rust.h",
                )
