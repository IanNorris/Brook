#!/usr/bin/env python3
"""Post-build audit of the Rust objects and of the linked kernel.

Rules and the reasons for them: docs/brook/rust-objects-audit.md. In short:

On libbrook_kernel.a
  * our crates' objects (brook_*): no x87/SSE/AVX/MMX instructions and no
    references to soft-float intrinsics; no .init_array/.ctors/.tdata/.tbss/
    .got/.eh_frame; global symbols are brook_rust_* (brook_rust_test_* only
    with --test-hooks), Rust-mangled, LLVM-private anon.* or the panic
    handler; every function's frame fits RustFrameBudgetBytes;
  * every object: relocations in allocated sections come from the allowlist
    for a -mcmodel=kernel static link; no .init_array/.ctors/.tdata/.tbss/.got.
    Prebuilt core and compiler_builtins may carry .eh_frame; the kernel
    check below keeps it out of BROOK.elf.

On BROOK.elf (with the -Map file, which names each symbol's input object)
  * Rust-origin functions: no FP/vector instructions, frames within budget
    (the panic handler's frame is reported);
  * no Rust input in .init_array/.ctors/.tdata/.tbss/.eh_frame;
  * globals provided by the Rust archive: brook_rust_*, Rust-mangled, anon.*,
    or the reviewed compiler_builtins list rust/policy/compiler-builtins-symbols.txt;
  * memcpy, memset, memmove, memcmp, bcmp, strlen: provided by runtime.cpp
    (reported; memcmp, bcmp and strlen may also be absent);
  * no direct call path from the NMI and #DF handlers reaches Rust code;
  * reports Rust text and data size.

Exit codes: 0 pass, 1 violations, 2 usage or unreadable input.
"""

from __future__ import annotations

import argparse
import dataclasses
import io
import re
import sys
import time
from pathlib import Path

import capstone
from capstone import x86_const
from elftools.elf.elffile import ELFFile
from elftools.elf.relocation import RelocationSection
from elftools.elf.sections import SymbolTableSection

# Largest stack frame a Rust function may reserve. Brook's smallest kernel
# stack is the 32 KB boot stack (BOOT_STACK_PAGES in kernel.cpp) and IRQ paths
# nest on top of whatever is running; one page per Rust frame keeps a deep
# Rust call chain from eating it. A bigger buffer belongs in a static or the heap.
RustFrameBudgetBytes = 4096

# docs/brook/unsafe-policy.md section 11: the panic handler's frame stays within 1 KiB.
PanicHandlerFrameBudgetBytes = 1024

# Function prologues are short; frame setup never comes later than this.
PrologueInstructionLimit = 32
RegisterBytes = 8

# Relocation types a static -mcmodel=kernel link handles (x86-64 psABI numbers).
AllowedRelocationTypes = {
    1: "R_X86_64_64",
    2: "R_X86_64_PC32",
    4: "R_X86_64_PLT32",
    9: "R_X86_64_GOTPCREL",
    11: "R_X86_64_32S",
    24: "R_X86_64_PC64",
    41: "R_X86_64_GOTPCRELX",
    42: "R_X86_64_REX_GOTPCRELX",
}

ForbiddenSectionPrefixes = (".init_array", ".ctors", ".tdata", ".tbss", ".got")
UnwindSections = (".eh_frame", ".eh_frame_hdr")
MemoryRoutines = ("memcpy", "memset", "memmove", "memcmp", "bcmp", "strlen")
RequiredMemoryRoutines = ("memcpy", "memset", "memmove")
MemoryRoutineProvider = "runtime.cpp.obj"
# IST entry points (idt.cpp: SetIdtEntry(2, ..., IST_NMI), SetIdtEntry(8, ..., IST_DOUBLE_FAULT)).
IstHandlerEntries = ("ExceptionHandler2", "ExceptionHandler8")
PanicHandlerSymbol = "rust_begin_unwind"
# docs/brook/unsafe-policy.md section 2: what Brook Rust may import from C++.
KernelImportPattern = re.compile(r"^(brook_runtime_[a-z0-9_]+|kmalloc|kfree|krealloc)$")

OurCratePattern = re.compile(r"^brook_[a-z_]+-[0-9a-f]+\.")
RustMangledPattern = re.compile(r"^(_R[A-Za-z0-9_]+|_ZN.*17h[0-9a-f]{16}E)$")
LlvmPrivatePattern = re.compile(r"^anon\.[0-9a-f]+\.\d+(\.llvm\.\d+)?$")
ExportPattern = re.compile(r"^brook_rust_[a-z0-9_]+$")
TestExportPattern = re.compile(r"^brook_rust_test_")
SoftFloatPattern = re.compile(
    r"^__(add|sub|mul|div|neg|pow[i]?|cmp|eq|ne|ge|gt|le|lt|unord)[sdtx]f[23]$"
    r"|^__(float|fix|extend|trunc)[a-z]*[sdtx]f[a-z0-9]*$"
    r"|^(f?mod|fmod|sqrt|floor|ceil|trunc|round|exp|log|pow|sin|cos|tan)f?$"
)
FloatingPointGroups = {
    x86_const.X86_GRP_FPU, x86_const.X86_GRP_MMX, x86_const.X86_GRP_3DNOW,
    x86_const.X86_GRP_SSE1, x86_const.X86_GRP_SSE2, x86_const.X86_GRP_SSE3,
    x86_const.X86_GRP_SSSE3, x86_const.X86_GRP_SSE41, x86_const.X86_GRP_SSE42,
    x86_const.X86_GRP_SSE4A, x86_const.X86_GRP_AVX, x86_const.X86_GRP_AVX2,
    x86_const.X86_GRP_AVX512, x86_const.X86_GRP_FMA, x86_const.X86_GRP_F16C,
}
VectorRegisterPattern = re.compile(r"\b([xyz]mm\d+|mm\d|st\(\d\)|st)\b")


@dataclasses.dataclass
class Audit:
    allow_test_exports: bool
    problems: list[str] = dataclasses.field(default_factory=list)
    notes: list[str] = dataclasses.field(default_factory=list)

    def fail(self, message: str) -> None:
        self.problems.append(message)


# ---------------------------------------------------------------------------
# Archive reading
# ---------------------------------------------------------------------------

def archive_members(path: Path) -> list[tuple[str, bytes]]:
    """Members of a System V / GNU ar archive (the format Cargo writes)."""
    data = path.read_bytes()
    if not data.startswith(b"!<arch>\n"):
        raise ValueError(f"{path}: not an ar archive")
    offset, long_names, members = 8, b"", []
    while offset + 60 <= len(data):
        header = data[offset:offset + 60]
        name = header[:16].decode().rstrip()
        size = int(header[48:58].decode().strip())
        body = data[offset + 60:offset + 60 + size]
        offset += 60 + size + (size & 1)
        if name == "//":
            long_names = body
            continue
        if name in ("/", "/SYM64/"):
            continue
        if name.startswith("/") and name[1:].isdigit():
            start = int(name[1:])
            name = long_names[start:long_names.index(b"/\n", start)].decode()
        members.append((name.rstrip("/"), body))
    return members


def global_definitions(elf: ELFFile) -> list:
    table = elf.get_section_by_name(".symtab")
    if not isinstance(table, SymbolTableSection):
        return []
    return [s for s in table.iter_symbols()
            if s["st_info"]["bind"] in ("STB_GLOBAL", "STB_WEAK") and s["st_shndx"] != "SHN_UNDEF" and s.name]


def undefined_references(elf: ELFFile) -> list[str]:
    table = elf.get_section_by_name(".symtab")
    if not isinstance(table, SymbolTableSection):
        return []
    return [s.name for s in table.iter_symbols() if s["st_shndx"] == "SHN_UNDEF" and s.name]


def object_functions(elf: ELFFile):
    """(name, bytes) of every function symbol defined in a relocatable object."""
    table = elf.get_section_by_name(".symtab")
    if not isinstance(table, SymbolTableSection):
        return
    for symbol in table.iter_symbols():
        if symbol["st_info"]["type"] != "STT_FUNC" or not isinstance(symbol["st_shndx"], int):
            continue
        section = elf.get_section(symbol["st_shndx"])
        start = symbol["st_value"]
        yield symbol.name, section.data()[start:start + symbol["st_size"]], start


# ---------------------------------------------------------------------------
# Instruction checks
# ---------------------------------------------------------------------------

def make_disassembler(detail: bool) -> capstone.Cs:
    disassembler = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    disassembler.detail = detail
    disassembler.skipdata = True
    return disassembler


def floating_point_instruction(disassembler: capstone.Cs, code: bytes, address: int) -> str | None:
    for instruction in disassembler.disasm(code, address):
        if instruction.id == 0:  # skipped data
            continue
        if FloatingPointGroups.intersection(instruction.groups) or VectorRegisterPattern.search(instruction.op_str):
            return f"{instruction.mnemonic} {instruction.op_str}".strip()
    return None


def frame_bytes(disassembler: capstone.Cs, code: bytes, address: int) -> int:
    """Stack the prologue reserves: pushes plus the largest rsp/probe adjustment."""
    pushed, reserved, pending_probe = 0, 0, 0
    for count, instruction in enumerate(disassembler.disasm(code, address)):
        if count >= PrologueInstructionLimit or instruction.mnemonic in ("ret", "call") and pending_probe == 0:
            break
        operands = instruction.op_str.replace(" ", "")
        if instruction.mnemonic == "push":
            pushed += RegisterBytes
        elif instruction.mnemonic == "sub":
            # rsp directly, or r11 for rustc's inline stack-probe loop.
            match = re.fullmatch(r"(rsp|r11),(0x[0-9a-f]+|\d+)", operands)
            if match:
                reserved = max(reserved, int(match.group(2), 0))
        elif instruction.mnemonic == "mov":
            # __rust_probestack convention: mov eax, size; call __rust_probestack.
            match = re.fullmatch(r"(eax|rax),(0x[0-9a-f]+|\d+)", operands)
            if match:
                pending_probe = int(match.group(2), 0)
        elif instruction.mnemonic == "call" and pending_probe:
            reserved = max(reserved, pending_probe)
            pending_probe = 0
    return pushed + reserved


# ---------------------------------------------------------------------------
# Archive audit
# ---------------------------------------------------------------------------

def audit_archive(audit: Audit, archive: Path, intrinsics: frozenset[str]) -> None:
    detail = make_disassembler(True)
    plain = make_disassembler(False)
    for member, body in archive_members(archive):
        try:
            elf = ELFFile(io.BytesIO(body))
        except Exception:  # noqa: BLE001 - a non-ELF member is itself the finding
            audit.fail(f"{archive.name}({member}): not an ELF object")
            continue
        ours = bool(OurCratePattern.match(member))
        where = f"{archive.name}({member})"
        for section in elf.iter_sections():
            name = section.name
            if name.startswith(ForbiddenSectionPrefixes):
                audit.fail(f"{where}: forbidden section {name}")
            if ours and name in UnwindSections:
                audit.fail(f"{where}: {name} in a Brook crate (needs panic=abort and force-unwind-tables=no)")
            if isinstance(section, RelocationSection):
                target = elf.get_section(section["sh_info"])
                if not target["sh_flags"] & 0x2 or target.name in UnwindSections:  # SHF_ALLOC
                    continue
                for relocation in section.iter_relocations():
                    kind = relocation["r_info_type"]
                    if kind not in AllowedRelocationTypes:
                        audit.fail(f"{where}: relocation type {kind} in {target.name} at "
                                   f"{relocation['r_offset']:#x} is not allowed in a kernel static link")
                        break
        if not ours:
            continue
        for symbol in global_definitions(elf):
            check_rust_global(audit, where, symbol.name, allow_intrinsics=False)
        for reference in undefined_references(elf):
            if SoftFloatPattern.match(reference):
                audit.fail(f"{where}: references soft-float routine {reference} (floating point in kernel Rust)")
            elif not (KernelImportPattern.match(reference) or reference in MemoryRoutines
                      or RustMangledPattern.match(reference) or LlvmPrivatePattern.match(reference)
                      or reference in intrinsics or reference == PanicHandlerSymbol):
                audit.fail(f"{where}: imports {reference}; Brook Rust may import only brook_runtime_*, "
                           "kmalloc/kfree/krealloc, the mem* routines and listed intrinsics")
        for name, code, start in object_functions(elf):
            instruction = floating_point_instruction(detail, code, start)
            if instruction:
                audit.fail(f"{where}: {name} uses floating-point/vector instruction '{instruction}'")
            frame = frame_bytes(plain, code, start)
            if frame > RustFrameBudgetBytes:
                audit.fail(f"{where}: {name} reserves {frame} bytes of stack (budget {RustFrameBudgetBytes})")
            if name == PanicHandlerSymbol:
                audit.notes.append(f"panic handler {name}: frame {frame} bytes (archive)")
                if frame > PanicHandlerFrameBudgetBytes:
                    audit.fail(f"{where}: panic handler frame {frame} bytes exceeds {PanicHandlerFrameBudgetBytes}")


def check_rust_global(audit: Audit, where: str, name: str, allow_intrinsics: bool,
                      intrinsics: frozenset[str] = frozenset()) -> None:
    if TestExportPattern.match(name):
        if not audit.allow_test_exports:
            audit.fail(f"{where}: test export {name} in a kernel built without a test hook")
        return
    if ExportPattern.match(name) or RustMangledPattern.match(name) or LlvmPrivatePattern.match(name):
        return
    if name == PanicHandlerSymbol:
        return
    if allow_intrinsics and name in intrinsics:
        return
    audit.fail(f"{where}: global symbol {name} is not brook_rust_*"
               + (" or a listed compiler_builtins intrinsic" if allow_intrinsics else ""))


# ---------------------------------------------------------------------------
# Linked kernel audit
# ---------------------------------------------------------------------------

@dataclasses.dataclass(frozen=True)
class InputSection:
    address: int
    size: int
    output: str
    origin: str  # object path as the map prints it
    name: str


MapInputPattern = re.compile(r"^\s*([0-9a-f]+)\s+[0-9a-f]+\s+([0-9a-f]+)\s+\d+\s{9}(\S.*):\((.+)\)$")
MapOutputPattern = re.compile(r"^\s*([0-9a-f]+)\s+[0-9a-f]+\s+([0-9a-f]+)\s+\d+\s(\S+)$")


def parse_map(path: Path) -> list[InputSection]:
    """Input sections from an ld.lld -Map file (VMA LMA Size Align Out In Symbol)."""
    sections, output = [], ""
    for line in path.read_text(errors="replace").splitlines()[1:]:
        match = MapOutputPattern.match(line)
        if match and not line.startswith(" " * 40):
            output = match.group(3)
            continue
        match = MapInputPattern.match(line)
        if match:
            sections.append(InputSection(int(match.group(1), 16), int(match.group(2), 16),
                                         output, match.group(3), match.group(4)))
    return sections


def is_rust_origin(section: InputSection, archive_name: str) -> bool:
    return f"{archive_name}(" in section.origin


class AddressIndex:
    def __init__(self, sections: list[InputSection]):
        self.sections = sorted((s for s in sections if s.size), key=lambda s: s.address)
        self.starts = [s.address for s in self.sections]

    def find(self, address: int) -> InputSection | None:
        import bisect
        index = bisect.bisect_right(self.starts, address) - 1
        if index >= 0:
            section = self.sections[index]
            if section.address <= address < section.address + section.size:
                return section
        return None


def read_intrinsics(path: Path) -> frozenset[str]:
    if not path.exists():
        return frozenset()
    names = (line.split("#", 1)[0].strip() for line in path.read_text().splitlines())
    return frozenset(name for name in names if name)


def audit_kernel(audit: Audit, kernel: Path, link_map: Path, archive_name: str, intrinsics: frozenset[str]) -> None:
    sections = parse_map(link_map)
    index = AddressIndex(sections)
    rust_sections = [s for s in sections if is_rust_origin(s, archive_name)]
    for section in rust_sections:
        if section.output.startswith(ForbiddenSectionPrefixes) or section.output in UnwindSections:
            audit.fail(f"BROOK.elf: Rust input {section.name} from {section.origin} placed in {section.output}")

    with kernel.open("rb") as stream:
        elf = ELFFile(stream)
        table = elf.get_section_by_name(".symtab")
        text = elf.get_section_by_name(".text")
        text_base, text_data = text["sh_addr"], text.data()
        functions = {}
        by_address = {}
        for symbol in table.iter_symbols():
            if symbol["st_info"]["type"] == "STT_FUNC" and symbol["st_size"]:
                functions[symbol.name] = (symbol["st_value"], symbol["st_size"])
                by_address.setdefault(symbol["st_value"], symbol.name)
            if symbol["st_info"]["bind"] in ("STB_GLOBAL", "STB_WEAK") and symbol["st_shndx"] != "SHN_UNDEF":
                origin = index.find(symbol["st_value"])
                if origin and is_rust_origin(origin, archive_name):
                    check_rust_global(audit, "BROOK.elf", symbol.name, True, intrinsics)

        def code_of(address: int, size: int) -> bytes:
            return text_data[address - text_base:address - text_base + size]

        # Providers of the mem* routines.
        for routine in MemoryRoutines:
            if routine not in functions:
                if routine in RequiredMemoryRoutines:
                    audit.fail(f"BROOK.elf: {routine} is not defined")
                audit.notes.append(f"provider {routine}: absent (no caller)")
                continue
            origin = index.find(functions[routine][0])
            provider = origin.origin if origin else "unknown"
            audit.notes.append(f"provider {routine}: {provider}")
            if not provider.endswith(MemoryRoutineProvider):
                audit.fail(f"BROOK.elf: {routine} comes from {provider}, must be {MemoryRoutineProvider}")

        # Rust-origin functions: instructions and frames.
        detail, plain = make_disassembler(True), make_disassembler(False)
        rust_functions = {}
        for name, (address, size) in functions.items():
            origin = index.find(address)
            if origin and is_rust_origin(origin, archive_name):
                rust_functions[name] = (address, size)
        for name, (address, size) in sorted(rust_functions.items()):
            code = code_of(address, size)
            instruction = floating_point_instruction(detail, code, address)
            if instruction:
                audit.fail(f"BROOK.elf: Rust function {name} uses floating-point/vector instruction '{instruction}'")
            frame = frame_bytes(plain, code, address)
            if frame > RustFrameBudgetBytes:
                audit.fail(f"BROOK.elf: Rust function {name} reserves {frame} bytes of stack (budget {RustFrameBudgetBytes})")
            if name == PanicHandlerSymbol:
                audit.notes.append(f"panic handler {name}: frame {frame} bytes (BROOK.elf)")
                if frame > PanicHandlerFrameBudgetBytes:
                    audit.fail(f"BROOK.elf: panic handler frame {frame} bytes exceeds {PanicHandlerFrameBudgetBytes}")

        # No direct call path from the NMI/#DF handlers into Rust.
        rust_addresses = {address for address, _ in rust_functions.values()}
        for root in IstHandlerEntries:
            # idt.cpp defines them static, so the symbol is _ZL<len><name>P14InterruptFrame...
            pattern = re.compile(rf"^(?:_ZL\d+)?{root}(?:P.*)?$")
            symbol = next((name for name in functions if pattern.match(name)), None)
            if symbol is None:
                audit.fail(f"BROOK.elf: IST handler entry {root} not found")
                continue
            path, visited = reaches(plain, functions, by_address, code_of, symbol, rust_addresses)
            audit.notes.append(f"{root}: {visited} functions reachable by direct calls, none in Rust" if not path
                               else f"{root}: reaches Rust")
            if path:
                audit.fail(f"BROOK.elf: {root} reaches Rust code: {' -> '.join(path)}")

    text_bytes = sum(s.size for s in rust_sections if s.output.startswith(".text"))
    data_bytes = sum(s.size for s in rust_sections if not s.output.startswith(".text"))
    audit.notes.append(f"Rust in BROOK.elf: text {text_bytes} bytes, data/rodata/bss {data_bytes} bytes, "
                       f"{len(rust_functions)} functions")


CallTargetPattern = re.compile(r"^0x([0-9a-f]+)$")


def reaches(disassembler, functions, by_address, code_of, root, targets) -> tuple[list[str] | None, int]:
    """Breadth-first search over direct call/jmp edges; returns a path into targets."""
    start = functions[root][0]
    parents = {start: None}
    queue = [start]
    ranges = {address: size for address, size in functions.values()}
    while queue:
        address = queue.pop(0)
        if address in targets:
            chain, cursor = [], address
            while cursor is not None:
                chain.append(by_address.get(cursor, hex(cursor)))
                cursor = parents[cursor]
            return list(reversed(chain)), len(parents)
        size = ranges.get(address)
        if not size:
            continue
        for instruction in disassembler.disasm(code_of(address, size), address):
            if instruction.mnemonic != "call" and not instruction.mnemonic.startswith("j"):
                continue
            match = CallTargetPattern.match(instruction.op_str)
            if not match:
                continue  # indirect: not followed (see the audit doc)
            target = int(match.group(1), 16)
            if address <= target < address + size:
                continue  # branch inside the function
            if target in ranges and target not in parents:
                parents[target] = address
                queue.append(target)
    return None, len(parents)


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--archive", type=Path, required=True, help="libbrook_kernel.a")
    parser.add_argument("--kernel", type=Path, help="linked BROOK.elf (needs --map)")
    parser.add_argument("--map", type=Path, help="ld.lld -Map output of the kernel link")
    parser.add_argument("--intrinsics", type=Path,
                        default=Path(__file__).resolve().parent.parent / "rust/policy/compiler-builtins-symbols.txt",
                        help="reviewed compiler_builtins globals the kernel may link")
    parser.add_argument("--test-hooks", action="store_true", help="kernel built with a test hook: allow brook_rust_test_*")
    arguments = parser.parse_args(argv)
    if (arguments.kernel is None) != (arguments.map is None):
        parser.error("--kernel and --map go together")

    started = time.monotonic()
    audit = Audit(allow_test_exports=arguments.test_hooks)
    try:
        intrinsics = read_intrinsics(arguments.intrinsics)
        audit_archive(audit, arguments.archive, intrinsics)
        if arguments.kernel:
            audit_kernel(audit, arguments.kernel, arguments.map, arguments.archive.name, intrinsics)
    except (OSError, ValueError) as error:
        print(f"check_rust_objects: {error}", file=sys.stderr)
        return 2
    for note in audit.notes:
        print(f"check_rust_objects: {note}")
    for problem in audit.problems:
        print(f"error: check_rust_objects: {problem}", file=sys.stderr)
    elapsed = time.monotonic() - started
    if audit.problems:
        print(f"check_rust_objects: FAIL ({len(audit.problems)} problems, {elapsed:.1f} s)", file=sys.stderr)
        return 1
    print(f"check_rust_objects: OK ({elapsed:.1f} s)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
