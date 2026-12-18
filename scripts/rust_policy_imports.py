"""Foreign imports: every extern "C" function Rust calls needs a C-side declaration.

Two ways a Rust import is accepted, and each is checked against C++ source, not against
the cbindgen output alone (cbindgen emits any non-excluded import into the generated header,
so the header proves nothing by itself):

- cbindgen excludes it (rust/kernel/cbindgen.toml [export] exclude). The exclude list must be
  honest: every excluded name needs a C or C++ declaration under src/ (kmalloc in heap.h,
  brook_runtime_panic in rust_runtime.cpp, the test hook in kernel.cpp).
- cbindgen emits it into src/rust_interface/generated/brook_rust.h. Its C++ definition must sit
  in a .cpp under src/ that includes "brook_rust.h", so the compiler checks the signature.
"""
import re
import tomllib

from rust_policy_source import Source

EXTERN_BLOCK = re.compile(r'\bextern\s*"[^\n{]*\{')
FOREIGN_FUNCTION = re.compile(r"\bfn\s+(\w+)")
# cbindgen writes each emitted declaration as `<type> <name>(...);` at the start of a line.
HEADER_FUNCTION = re.compile(r"^[A-Za-z_][\w \*]*?\b(\w+)\s*\([^()]*\)\s*;", re.M)
GENERATED = "src/rust_interface/generated/"
C_SUFFIXES = (".h", ".hpp", ".inc", ".c", ".cc", ".cpp")
INCLUDES_HEADER = re.compile(r'^[ \t]*#[ \t]*include[ \t]*"brook_rust\.h"', re.M)


def declaration_pattern(name, terminator):
    """A line-start declaration or definition of `name`, not a call.

    The text before the name is type words (`[[noreturn]] void`, `extern "C" void*`); a bare
    call (`    name(...)`) or `return name(...)` has no type word before it, so it does not match.
    """
    return re.compile(
        r'^[ \t]*(?!return\b)[\w:\[\]*&<>"][\w:\[\]*&<>" \t]*\s' + re.escape(name)
        + r"\s*\([^;{)]*\)\s*" + terminator,
        re.M,
    )


class Declarations:
    """What the C side declares, loaded from the tree once per policy run."""

    def __init__(self, root):
        self.root = root
        self.excluded = set()
        self.header = set()
        config = root / "rust/kernel/cbindgen.toml"
        if config.exists():
            self.excluded = set(tomllib.loads(config.read_text()).get("export", {}).get("exclude", []))
        header = root / GENERATED / "brook_rust.h"
        if header.exists():
            self.header = set(HEADER_FUNCTION.findall(header.read_text()))
        self._sources = None

    def sources(self):
        """(relative path, text) of every C or C++ file under src/, outside the generated header."""
        if self._sources is None:
            self._sources = []
            for path in sorted((self.root / "src").rglob("*")):
                relative = path.relative_to(self.root).as_posix()
                if path.suffix in C_SUFFIXES and path.is_file() and not relative.startswith(GENERATED):
                    self._sources.append((relative, path.read_text(errors="replace")))
        return self._sources

    def declared(self, name):
        pattern = declaration_pattern(name, r"[;{]")
        return any(pattern.search(text) for _, text in self.sources())

    def defined_with_header(self, name):
        pattern = declaration_pattern(name, r"\{")
        return any(relative.endswith(".cpp") and INCLUDES_HEADER.search(text) and pattern.search(text)
                   for relative, text in self.sources())


def check_exclusions(root, declarations, errors):
    """Every name cbindgen excludes must be declared by C or C++ under src/."""
    for name in sorted(declarations.excluded):
        if not declarations.declared(name):
            errors.append(f"rust/kernel/cbindgen.toml:1: excluded {name} has no C or C++ declaration under src/")


def check_imports(source, declarations):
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
            if name in declarations.excluded:
                continue  # its C++ declaration is checked by check_exclusions
            if name not in declarations.header:
                source.error(
                    function.start(1),
                    f"import {name} has no C declaration: add it to the cbindgen exclude list "
                    "(a C++ header declares it) or let cbindgen emit it into brook_rust.h",
                )
            elif not declarations.defined_with_header(name):
                source.error(
                    function.start(1),
                    f"import {name}: definition is not compiled against brook_rust.h "
                    "(no .cpp under src/ that includes it defines this function)",
                )
