#!/usr/bin/env python3
"""Post-build audit of the Rust objects and of the linked kernel.

Rules and the reasons for them: docs/brook/rust-objects-audit.md. In short:

On libbrook_kernel.a
  * our crates' objects (brook_*): every instruction on the scalar allowlist
    (no x87/MMX/SSE/AVX or FPU state handling) and no soft-float calls; no
    .init_array/.ctors/.tdata/.tbss/.got/.eh_frame (except in rustc's
    allocator shim, recognised by its exact symbol set, whose .eh_frame
    linker.ld discards); global symbols are
    brook_rust_* (brook_rust_test_* only with --test-hooks), Rust-mangled
    (with or without ThinLTO's .llvm.<n> promotion suffix), LLVM-private
    anon.* or the panic handler; imports limited to
    brook_runtime_*, kmalloc/kfree/krealloc, the mem* routines, Rust symbols
    and listed intrinsics; every function's frame fits RustFrameBudgetBytes
    and the panic handler's PanicHandlerFrameBudgetBytes;
  * every object: relocations in allocated sections come from the allowlist
    for a -mcmodel=kernel static link; no .init_array/.ctors/.tdata/.tbss/.got.
    Prebuilt core and compiler_builtins may carry .eh_frame; the kernel
    check below keeps it out of BROOK.elf.

On BROOK.elf (with the -Map file, which names each symbol's input object)
  * Rust-origin functions: the same instruction and frame rules (the panic
    handler's frame is reported);
  * no Rust input in .init_array/.ctors/.tdata/.tbss/.eh_frame;
  * no other linked input object (C, C++, assembly, other archives) carries
    .eh_frame: linker.ld discards unwind tables globally, so this is where a
    C++ object built with unwind tables is caught;
  * globals provided by the Rust archive: brook_rust_*, Rust-mangled, anon.*,
    or the reviewed compiler_builtins list rust/policy/compiler-builtins-symbols.txt;
  * memcpy, memset, memmove, memcmp, bcmp, strlen: provided by the object
    named exactly runtime.cpp.obj (memcmp, bcmp and strlen may be absent);
  * no direct call path from the handlers in IstHandlers (NMI, #DF, #MC)
    reaches Rust code or leaves the sized functions (functions keyed by address
    range; indirect calls are not followed, but the live NMI handler may make
    none and the #MC handler only those listed);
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

# The two functions of rustc's #[global_allocator] shim object, v0-mangled
# into the private ___rustc crate (_RNvCs<hash>_7___rustc<length><name>).
AllocatorShimSymbolPatterns = (
    re.compile(r"_RNvCs[0-9A-Za-z_]+_7___rustc26___rust_alloc_error_handler"),
    re.compile(r"_RNvCs[0-9A-Za-z_]+_7___rustc35___rust_no_alloc_shim_is_unstable_v2"),
)
ForbiddenSectionPrefixes = (".init_array", ".ctors", ".tdata", ".tbss", ".got")
UnwindSections = (".eh_frame", ".eh_frame_hdr")
MemoryRoutines = ("memcpy", "memset", "memmove", "memcmp", "bcmp", "strlen")
RequiredMemoryRoutines = ("memcpy", "memset", "memmove")
# Exact object basename: a suffix match would also accept flight_recorder_runtime.cpp.obj.
MemoryRoutineProvider = "runtime.cpp.obj"


@dataclasses.dataclass(frozen=True)
class IstHandler:
    """A handler that runs on an interrupt stack table (IST) stack and must never reach Rust."""
    entry: str
    # Functions whose addresses the handler passes on as callbacks: searched like direct callees.
    callbacks: tuple[str, ...] = ()
    # The only functions that may call through a pointer (they call the callbacks). None: such calls
    # are counted and reported, not refused.
    indirect_callers: tuple[str, ...] | None = None
    # The function that installs the handler, if IdtInit does not. A kernel with a test hook may lack
    # both: the Rust panic hook never returns, so the linker drops everything boot does after it.
    installer: str | None = None


# Every handler ever installed on an IST vector. rust_objects_audit compares this table with the
# IDT code in src/kernel/src, so a handler installed there and missing here fails that test.
IstHandlers = (
    # NMI, IST2: until SmpInit, and after it if SmpInit never installs PanicNmiHandlerAsm.
    IstHandler("ExceptionHandler2"),
    # NMI, IST2: the live handler (smp.cpp, InstallPanicNmiHandler).
    IstHandler("PanicNmiHandlerAsm", indirect_callers=(), installer="SmpInit"),
    # #DF, IST1.
    IstHandler("ExceptionHandler8"),
    # #MC, IST3. FaultGuardMachineCheck writes through the two output functions idt.cpp hands it.
    IstHandler("ExceptionHandler18", callbacks=("ExcPutsRaw", "ExcPutHex"),
               indirect_callers=("FaultGuardMachineCheck", "FaultGuardDumpCrumbs")),
)

# rustc emits the #[panic_handler] as rust_begin_unwind, v0-mangled into the
# private ___rustc crate: _RNvCs<hash>_7___rustc17rust_begin_unwind.
PanicHandlerPattern = re.compile(r"^(rust_begin_unwind|_RNvCs[0-9A-Za-z_]+_7___rustc17rust_begin_unwind)$")
ProbestackSymbol = "__rust_probestack"
ProbestackFunctionPattern = re.compile(r"^(__rust_probestack|_RNvCs[0-9A-Za-z_]+_7___rustc17___rust_probestack)$")
# docs/brook/unsafe-policy.md section 2: what Brook Rust may import from C++.
KernelImportPattern = re.compile(r"^(brook_runtime_[a-z0-9_]+|kmalloc|kfree|krealloc)$")

OurCratePattern = re.compile(r"^brook_[a-z_]+-[0-9a-f]+\.")
# A Rust-mangled name, optionally with the `.llvm.<decimal>` suffix ThinLTO adds when it promotes a
# private function or static to a global so another codegen unit of the same crate can reach it
# (kernel-dev builds many units at opt-level 1, #116). The suffix changes the linkage, not what the
# symbol is: it is still the crate's own Rust item and cannot match a C++ name.
RustMangledPattern = re.compile(r"^(_R[A-Za-z0-9_]+|_ZN.*17h[0-9a-f]{16}E)(\.llvm\.\d+)?$")
LlvmPrivatePattern = re.compile(r"^anon\.[0-9a-f]+\.\d+(\.llvm\.\d+)?$")
ExportPattern = re.compile(r"^brook_rust_[a-z0-9_]+$")
TestExportPattern = re.compile(r"^brook_rust_test_")
SoftFloatPattern = re.compile(
    r"^__(add|sub|mul|div|neg|pow[i]?|cmp|eq|ne|ge|gt|le|lt|unord)[sdtx]f[23]$"
    r"|^__(float|fix|extend|trunc)[a-z]*[sdtx]f[a-z0-9]*$"
    r"|^(f?mod|fmod|sqrt|floor|ceil|trunc|round|exp|log|pow|sin|cos|tan)f?$"
)
VectorRegisterPattern = re.compile(r"\b([xyz]mm\d+|k[0-7]|mm\d|st\(\d\)|st)\b")
# General-purpose-register instructions kernel Rust may contain. Anything else
# (x87, MMX, SSE, AVX, FXSAVE/XRSTOR state handling, unclassified) fails. A new
# entry needs a reviewer: it must not touch FPU/vector state.
ScalarMnemonics = frozenset("""
    mov movabs movzx movsx movsxd movbe lea push pop xchg xadd cmpxchg cmpxchg8b cmpxchg16b
    add sub adc sbb and or xor not neg inc dec cmp test imul mul idiv div
    shl shr sar sal rol ror rcl rcr shld shrd bt bts btr btc bsf bsr bswap tzcnt lzcnt popcnt
    cbw cwd cwde cdq cdqe cqo clc stc cmc cld std lahf sahf
    jmp call ret leave nop int3 ud2 ud1 pause lfence mfence hlt cli sti endbr64
    movsb movsw movsd movsq stosb stosw stosd stosq lodsb lodsq scasb cmpsb
    cpuid rdtsc rdtscp rdmsr wrmsr in out invlpg swapgs
""".split())
# Condition-code families: jcc, setcc and cmovcc.
ScalarMnemonicFamilies = re.compile(r"^(j[a-z]{1,4}|set[a-z]{1,3}|cmov[a-z]{1,3})$")
InstructionPrefixes = frozenset({"rep", "repe", "repne", "repz", "repnz", "lock", "notrack", "bnd"})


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


def relocation_targets(elf: ELFFile) -> dict[int, dict[int, str]]:
    """Section index -> {offset: symbol name} for every relocation in the object."""
    symbols = elf.get_section_by_name(".symtab")
    targets: dict[int, dict[int, str]] = {}
    for section in elf.iter_sections():
        if isinstance(section, RelocationSection):
            names = targets.setdefault(section["sh_info"], {})
            for relocation in section.iter_relocations():
                names[relocation["r_offset"]] = symbols.get_symbol(relocation["r_info_sym"]).name
    return targets


def object_functions(elf: ELFFile):
    """(name, bytes, start, section index) of every function defined in a relocatable object."""
    table = elf.get_section_by_name(".symtab")
    if not isinstance(table, SymbolTableSection):
        return
    for symbol in table.iter_symbols():
        if symbol["st_info"]["type"] != "STT_FUNC" or not isinstance(symbol["st_shndx"], int):
            continue
        section = elf.get_section(symbol["st_shndx"])
        start = symbol["st_value"]
        yield symbol.name, section.data()[start:start + symbol["st_size"]], start, symbol["st_shndx"]


# ---------------------------------------------------------------------------
# Instruction checks
# ---------------------------------------------------------------------------

def make_disassembler(detail: bool) -> capstone.Cs:
    disassembler = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    disassembler.detail = detail
    disassembler.skipdata = True
    return disassembler


def instruction_text(instruction) -> str:
    return f"{instruction.mnemonic} {instruction.op_str}".strip()


def unscalar_instruction(disassembler: capstone.Cs, code: bytes, address: int) -> str | None:
    """First instruction that is not on the scalar allowlist, or None.

    An allowlist rather than a list of FP/vector groups: capstone leaves some
    state instructions (fnstsw ax, fxrstor, xrstor) outside its FPU/SSE groups,
    and an unclassified instruction must fail rather than pass. Every byte of
    the function must decode.
    """
    decoded = 0
    for instruction in disassembler.disasm(code, address):
        if instruction.id == 0:
            return f"undecodable bytes at {instruction.address:#x}"
        decoded += instruction.size
        mnemonic = instruction.mnemonic
        while True:
            prefix, _, rest = mnemonic.partition(" ")
            if not rest or prefix not in InstructionPrefixes:
                break
            mnemonic = rest
        if VectorRegisterPattern.search(instruction.op_str):
            return instruction_text(instruction)
        if mnemonic not in ScalarMnemonics and not ScalarMnemonicFamilies.match(mnemonic):
            return instruction_text(instruction)
    if decoded != len(code):
        return f"undecodable bytes at {address + decoded:#x}"
    return None


ImmediatePattern = r"(0x[0-9a-f]+|\d+)"


@dataclasses.dataclass(frozen=True)
class StackState:
    """Stack bookkeeping at one instruction on one control-flow path."""
    depth: int                   # bytes below the return address
    frame_base: int | None       # depth when rbp was set from rsp
    probe_loop_step: int | None  # inside a verified probe loop: address of its page step
    pending_eax: int | None      # mov eax, N waiting for a call
    probed: int | None           # size __rust_probestack just probed, waiting for sub rsp, rax


# A function whose blocks reach one instruction with more distinct stack states
# than this grows the stack in a loop; the audit cannot size it.
MaximumStatesPerInstruction = 64
BlockEndMnemonics = frozenset({"jmp", "ret", "ud2", "int3", "hlt"})
StackPointerNames = ("rsp", "esp", "sp", "spl")


def frame_bytes(disassembler: capstone.Cs, code: bytes, address: int, is_probestack_call) -> int | None:
    """Deepest stack the function reserves below its return address, or None.

    Follows control flow (fallthrough, both sides of every conditional jump,
    direct jumps inside the function) and keeps the deepest stack seen on any
    path, so an epilogue on one branch cannot hide a later allocation on another.
    Modelled stack writes: push/pop, sub/add rsp with an immediate, lea rsp from
    rsp or rbp, and rsp with an alignment mask (counted as its worst case),
    mov rsp, rbp, leave, rustc's inline probe loop (only the exact sequence
    verified_probe_loops accepts; its page step is not counted twice) and mov eax, N; call __rust_probestack; sub rsp, rax,
    counted only when is_probestack_call(instruction) is true. Any other write
    to rsp, a stack-adjusting instruction no path reaches, a jump into the
    middle of an instruction or a stack that grows in a loop returns None:
    the audit fails closed. An indirect jump (jump table) is assumed to reach
    every block nothing falls into, carrying its stack state there; paths that
    then pop below the return address are infeasible and dropped. Jump-table
    edges are followed only after every decoded edge. A table edge is dropped
    when it would enter an instruction that the decoded-only paths from the
    entry reach, at a depth those paths never use (#115: back into a
    shrink-wrapped prologue that a direct jmp precedes). This rests on an
    ASSUMPTION, not a guarantee: a block is entered at one stack depth. It
    holds for ordinary compiled code, but blocks ending in a noreturn call can
    be shared between paths at different depths, so the rule only ever
    discards a table edge, never a decoded one, and only against depths seen
    before the first table edge was followed.
    """
    instructions = {}
    order = []
    for instruction in disassembler.disasm(code, address):
        if instruction.id == 0:
            return None
        instructions[instruction.address] = instruction
        order.append(instruction.address)
    if not order:
        return 0
    end = address + len(code)
    following = {current: order[i + 1] if i + 1 < len(order) else None for i, current in enumerate(order)}
    # Instructions nothing falls into: the only places a jump table can send control
    # that a direct edge might not.
    block_leaders = [following[current] for current in order
                     if following[current] is not None and instructions[current].mnemonic in BlockEndMnemonics]

    deepest = 0
    seen: dict[int, set[StackState]] = {}
    reached: set[int] = set()
    # Stack depths each instruction is entered with on the paths from the function entry
    # that use decoded edges only (fallthrough, conditional and direct jumps): real depths.
    # Assumption: compiled code enters a block at one stack depth, so a jump-table edge
    # that would enter such an instruction at another depth is not a real target (#115).
    # Only these depths may drop a table edge, and only a table edge: anything reached
    # after a table edge is an over-approximation and records nothing (Fable N890: a
    # nested switch would otherwise drop the inner table's real edge and under-size).
    decoded_depths: dict[int, set[int]] = {}
    following_table_edges = False
    probe_loops = verified_probe_loops(order, instructions)
    work = [(address, StackState(0, None, None, None, None))]
    # Jump-table edges wait until every decoded edge has been followed.
    table_edges: list[tuple[int, StackState]] = []
    while work or table_edges:
        if not work:
            following_table_edges = True
            for leader, table_state in table_edges:
                known = decoded_depths.get(leader)
                if known is None or table_state.depth in known:
                    work.append((leader, table_state))
            table_edges = []
            continue
        current, state = work.pop()
        if current not in instructions:
            return None  # jump into the middle of an instruction
        states = seen.setdefault(current, set())
        if state in states:
            continue
        states.add(state)
        if len(states) > MaximumStatesPerInstruction:
            return None
        reached.add(current)
        if not following_table_edges:
            decoded_depths.setdefault(current, set()).add(state.depth)
        instruction = instructions[current]
        next_state = stack_effect(instruction, state, is_probestack_call, probe_loops)
        if next_state is None:
            return None
        if next_state.depth < 0 and instruction.mnemonic != "ret":
            # Popping past the return address before ret happens on no real path; only
            # the jump-table over-approximation creates such paths, so drop them.
            continue
        deepest = max(deepest, state.depth, next_state.depth)
        edges = successors(instruction, next_state, following[current], address, end, block_leaders)
        if is_indirect_jump(instruction):
            table_edges.extend(edges)
        else:
            work.extend(edges)

    for current in order:
        if current not in reached and writes_stack_pointer(instructions[current]):
            return None  # e.g. a block only a jump table reaches; cannot be sized
    return deepest


def writes_stack_pointer(instruction) -> bool:
    if instruction.mnemonic in ("push", "pop", "leave", "enter", "pushfq", "popfq"):
        return True
    destination = instruction.op_str.split(",", 1)[0].strip()
    if destination in StackPointerNames:
        return instruction.mnemonic not in ("cmp", "test")
    if instruction.mnemonic == "xchg":
        return any(operand.strip() in StackPointerNames for operand in instruction.op_str.split(","))
    return False


# rustc's inline stack probe touches one page per step (x86-64 4 KiB pages).
ProbePageBytes = 0x1000


def verified_probe_loops(order: list[int], instructions: dict) -> dict[int, tuple[int, int]]:
    """Inline probe loops, as LLVM emits them for a frame of N bytes:

        mov r11, rsp
        sub r11, N                  ; N a whole number of pages
    step:
        sub rsp, 0x1000
        mov qword ptr [rsp], 0
        cmp rsp, r11
        jne step

    Returns {address of sub r11: (step address, N)}. Only these exact,
    consecutive sequences are treated as a loop; anything else is sized as
    ordinary instructions.
    """
    expected = ["mov r11,rsp", "sub r11,{size}", f"sub rsp,{ProbePageBytes:#x}", "mov qword ptr[rsp],0",
                "cmp rsp,r11", "jne {step}"]
    loops = {}
    texts = [f"{instructions[a].mnemonic} " + instructions[a].op_str.replace(", ", ",").replace(" [", "[")
             for a in order]
    for index in range(len(order) - len(expected) + 1):
        window = texts[index:index + len(expected)]
        size_match = re.fullmatch(rf"sub r11,{ImmediatePattern}", window[1])
        step = order[index + 2]
        if not (window[0] == expected[0] and size_match and window[2] == expected[2] and window[3] == expected[3]
                and window[4] == expected[4] and window[5] in (f"jne {step:#x}", f"jne {step}")):
            continue
        size = int(size_match.group(1), 0)
        if size > 0 and size % ProbePageBytes == 0:
            loops[order[index + 1]] = (step, size)
    return loops


def stack_effect(instruction, state: StackState, is_probestack_call,
                 probe_loops: dict[int, tuple[int, int]]) -> StackState | None:
    """State after instruction, or None for a stack write the audit does not model."""
    mnemonic = instruction.mnemonic
    operands = instruction.op_str.replace(" ", "")
    replace = dataclasses.replace
    if mnemonic == "push":
        return replace(state, depth=state.depth + RegisterBytes)
    if mnemonic == "pop":
        return replace(state, depth=state.depth - RegisterBytes)
    if mnemonic == "mov" and operands == "rbp,rsp":
        return replace(state, frame_base=state.depth)
    if instruction.address in probe_loops:
        # sub r11, N of a verified loop: the loop takes rsp down by exactly N.
        step, size = probe_loops[instruction.address]
        return replace(state, depth=state.depth + size, probe_loop_step=step)
    if mnemonic == "cmp" and operands in ("rsp,r11", "r11,rsp"):
        return state
    if mnemonic == "call":
        probed = state.pending_eax if state.pending_eax is not None and is_probestack_call(instruction) else None
        return replace(state, pending_eax=None, probed=probed)
    if (match := re.fullmatch(rf"(eax|rax),{ImmediatePattern}", operands)) and mnemonic == "mov":
        return replace(state, pending_eax=int(match.group(2), 0))
    if not writes_stack_pointer(instruction):
        return state
    if mnemonic == "sub" and (match := re.fullmatch(rf"rsp,{ImmediatePattern}", operands)):
        if instruction.address == state.probe_loop_step:
            return state  # the verified loop's page step: already in depth (from sub r11, N)
        return replace(state, depth=state.depth + int(match.group(1), 0))
    if mnemonic == "add" and (match := re.fullmatch(rf"rsp,{ImmediatePattern}", operands)):
        return replace(state, depth=state.depth - int(match.group(1), 0))
    if mnemonic == "sub" and operands == "rsp,rax" and state.probed is not None:
        return replace(state, depth=state.depth + state.probed, probed=None)
    if mnemonic == "lea" and (match := re.fullmatch(r"rsp,\[(rsp|rbp)([+-])(0x[0-9a-f]+|\d+)\]", operands)):
        offset = int(match.group(3), 0) * (1 if match.group(2) == "+" else -1)
        base = state.depth if match.group(1) == "rsp" else state.frame_base
        if base is None:
            return None
        return replace(state, depth=base - offset)
    if mnemonic == "and" and (match := re.fullmatch(r"rsp,(0x[0-9a-f]+|-?\d+)", operands)):
        mask = int(match.group(1), 0)
        mask = mask - (1 << 64) if mask >= 1 << 63 else mask
        if mask >= 0 or (-mask) & (-mask - 1):
            return None  # not an alignment mask
        return replace(state, depth=state.depth + (-mask) - 1)  # worst case, never negative
    if mnemonic == "mov" and operands == "rsp,rbp" and state.frame_base is not None:
        return replace(state, depth=state.frame_base)
    if mnemonic == "leave" and state.frame_base is not None:
        return replace(state, depth=state.frame_base - RegisterBytes)
    return None


def is_indirect_jump(instruction) -> bool:
    """A jmp whose target is not an immediate: a jump table (or a computed tail call)."""
    return instruction.mnemonic == "jmp" and not CallTargetPattern.match(instruction.op_str)


def successors(instruction, state: StackState, fallthrough: int | None, start: int, end: int,
               block_leaders: list[int]):
    """Control-flow successors inside the function, with the probe-loop flag handled."""
    mnemonic = instruction.mnemonic
    if mnemonic in BlockEndMnemonics and mnemonic != "jmp":
        return []
    target = None
    if match := CallTargetPattern.match(instruction.op_str):
        target = int(match.group(1), 0)
    if mnemonic == "jmp" and target is None:
        # Indirect jump (a jump table): its targets are not decoded, so assume it may
        # reach any block nothing falls into, with this stack state.
        return [(leader, state) for leader in block_leaders]
    if mnemonic == "jmp":
        # A direct jump outside the function is a tail call.
        return [(target, state)] if start <= target < end else []
    if mnemonic.startswith("j"):
        result = []
        if target is not None and start <= target < end:
            result.append((target, state))
        if fallthrough is not None:
            # The not-taken edge of the verified loop's back edge leaves the loop.
            leaving = state.probe_loop_step is not None and target == state.probe_loop_step
            exit_state = dataclasses.replace(state, probe_loop_step=None) if leaving else state
            result.append((fallthrough, exit_state))
        return result
    return [(fallthrough, state)] if fallthrough is not None else []


# ---------------------------------------------------------------------------
# Archive audit
# ---------------------------------------------------------------------------

def is_allocator_shim(elf: ELFFile) -> bool:
    """True for the object rustc generates for #[global_allocator]: its
    defined function and object symbols, global or local, are exactly the two
    allocator-shim names, fully matched. rustc does not mark those functions
    nounwind, so LLVM gives them .eh_frame entries even with panic=abort and
    -C force-unwind-tables=no; linker.ld discards them. Identified by content,
    never by file name, so crate code with unwind tables still fails."""
    table = elf.get_section_by_name(".symtab")
    if not isinstance(table, SymbolTableSection):
        return False
    names = [symbol.name for symbol in table.iter_symbols()
             if symbol["st_shndx"] != "SHN_UNDEF" and symbol["st_info"]["type"] in ("STT_FUNC", "STT_OBJECT")]
    if len(names) != len(AllocatorShimSymbolPatterns):
        return False
    return all(any(pattern.fullmatch(name) for name in names) for pattern in AllocatorShimSymbolPatterns)


def audit_archive(audit: Audit, archive: Path, intrinsics: frozenset[str]) -> None:
    plain = make_disassembler(False)
    for member, body in archive_members(archive):
        try:
            elf = ELFFile(io.BytesIO(body))
        except Exception:  # noqa: BLE001 - a non-ELF member is itself the finding
            audit.fail(f"{archive.name}({member}): not an ELF object")
            continue
        ours = bool(OurCratePattern.match(member))
        where = f"{archive.name}({member})"
        allocator_shim = ours and is_allocator_shim(elf)
        if allocator_shim:
            audit.notes.append(f"{where}: rustc allocator shim; its .eh_frame is discarded by linker.ld")
        for section in elf.iter_sections():
            name = section.name
            if name.startswith(ForbiddenSectionPrefixes):
                audit.fail(f"{where}: forbidden section {name}")
            if ours and name in UnwindSections and not allocator_shim:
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
                      or reference in intrinsics or PanicHandlerPattern.match(reference)):
                audit.fail(f"{where}: imports {reference}; Brook Rust may import only brook_runtime_*, "
                           "kmalloc/kfree/krealloc, the mem* routines and listed intrinsics")
        relocations = relocation_targets(elf)
        for name, code, start, section_index in object_functions(elf):
            called = relocations.get(section_index, {})

            def is_probestack_call(instruction, called=called) -> bool:
                # The call's rel32 field (one byte after the E8 opcode) is relocated to the callee.
                return bool(ProbestackFunctionPattern.match(called.get(instruction.address + 1, "")))

            check_rust_function(audit, where, name, code, start, is_probestack_call, plain)


def check_rust_function(audit: Audit, where: str, name: str, code: bytes, start: int,
                        is_probestack_call, disassembler: capstone.Cs) -> None:
    """Instruction allowlist and stack frame budget for one Rust function."""
    instruction = unscalar_instruction(disassembler, code, start)
    if instruction:
        audit.fail(f"{where}: {name} uses a non-scalar or unclassified instruction '{instruction}'")
    if ProbestackFunctionPattern.match(name):
        # The probe routine itself walks rsp down page by page and restores it
        # (sub rsp, r11 / add rsp, rax): it reserves nothing for itself.
        return
    frame = frame_bytes(disassembler, code, start, is_probestack_call)
    if frame is None:
        audit.fail(f"{where}: {name} adjusts the stack by an amount the audit cannot size")
        return
    if frame > RustFrameBudgetBytes:
        audit.fail(f"{where}: {name} reserves {frame} bytes of stack (budget {RustFrameBudgetBytes})")
    if PanicHandlerPattern.match(name):
        audit.notes.append(f"panic handler {name}: frame {frame} bytes ({where})")
        if frame > PanicHandlerFrameBudgetBytes:
            audit.fail(f"{where}: panic handler {name} frame {frame} bytes exceeds {PanicHandlerFrameBudgetBytes}")


def check_rust_global(audit: Audit, where: str, name: str, allow_intrinsics: bool,
                      intrinsics: frozenset[str] = frozenset()) -> None:
    if TestExportPattern.match(name):
        if not audit.allow_test_exports:
            audit.fail(f"{where}: test export {name} in a kernel built without a test hook")
        return
    if ExportPattern.match(name) or RustMangledPattern.match(name) or LlvmPrivatePattern.match(name):
        return
    if PanicHandlerPattern.match(name):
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


@dataclasses.dataclass(frozen=True, order=True)
class Function:
    """A function in BROOK.elf, identified by its address range, never its name:
    static functions from different translation units share names."""
    start: int
    size: int
    name: str = dataclasses.field(compare=False)


class FunctionIndex:
    def __init__(self, functions: list[Function]):
        unique: dict[tuple[int, int], Function] = {}
        for function in functions:
            unique.setdefault((function.start, function.size), function)  # aliases share a range
        self.functions = sorted(unique.values())
        self.starts = [function.start for function in self.functions]

    def containing(self, address: int) -> Function | None:
        """The function whose range holds address (the narrowest, if ranges nest)."""
        import bisect
        best = None
        index = bisect.bisect_right(self.starts, address) - 1
        while index >= 0 and self.starts[index] > address - MaximumFunctionSearchBytes:
            function = self.functions[index]
            if function.start <= address < function.start + function.size and (best is None or function.size < best.size):
                best = function
            index -= 1
        return best


# How far back containing() looks for a function start; no kernel function is
# larger than this (the largest today is about 40 KiB).
MaximumFunctionSearchBytes = 1 << 20


# Map origins ld.lld invents, such as <internal>; they name no file.
LinkerSynthesisedOrigin = re.compile(r"^<[^<>]+>$")
ArchiveMemberOrigin = re.compile(r"^(.+\.a)\((.+)\)$")


def check_linked_objects_have_no_unwind_tables(audit: Audit, sections: list[InputSection],
                                               link_directory: Path, archive_name: str) -> None:
    """linker.ld discards every .eh_frame (ld.lld cannot scope that rule to
    the Rust archive), so the image can no longer show one. Check the inputs
    instead: every non-Rust object the link used must carry no unwind tables
    (C/C++ is built with -fno-asynchronous-unwind-tables; assembly must not
    emit CFI into .eh_frame). The Rust archive is checked by audit_archive."""
    origins = sorted({section.origin for section in sections if not is_rust_origin(section, archive_name)})
    archives: dict[Path, dict[str, bytes]] = {}
    synthesised = 0
    for origin in origins:
        if LinkerSynthesisedOrigin.match(origin):
            synthesised += 1  # such as <internal>: the linker made it, there is no file to read
            continue
        member = ArchiveMemberOrigin.match(origin)
        try:
            if member:
                path = link_directory / member.group(1)
                if path not in archives:
                    archives[path] = dict(archive_members(path))
                body = archives[path].get(member.group(2))
                if body is None:
                    audit.fail(f"linked input {origin}: member not found in its archive")
                    continue
            else:
                path = link_directory / origin
                if not path.is_file():
                    # Every real input must be checked; a map path the audit cannot
                    # resolve would otherwise hide an object with unwind tables.
                    audit.fail(f"linked input {origin}: no such file under {link_directory}")
                    continue
                body = path.read_bytes()
            elf = ELFFile(io.BytesIO(body))
        except Exception as error:  # noqa: BLE001 - an unreadable input is itself the finding
            audit.fail(f"linked input {origin}: cannot read ({error})")
            continue
        for section in elf.iter_sections():
            if section.name in UnwindSections and section["sh_size"]:
                audit.fail(f"linked input {origin}: {section.name} ({section['sh_size']} bytes); "
                           "kernel C/C++/assembly must be built without unwind tables")
    audit.notes.append(f"unwind-table check: {len(origins) - synthesised} linked inputs read, "
                       f"{synthesised} linker-synthesised (<...>) skipped")


def audit_kernel(audit: Audit, kernel: Path, link_map: Path, archive_name: str, intrinsics: frozenset[str]) -> None:
    sections = parse_map(link_map)
    index = AddressIndex(sections)
    rust_sections = [s for s in sections if is_rust_origin(s, archive_name)]
    for section in rust_sections:
        if section.output.startswith(ForbiddenSectionPrefixes) or section.output in UnwindSections:
            audit.fail(f"BROOK.elf: Rust input {section.name} from {section.origin} placed in {section.output}")

    check_linked_objects_have_no_unwind_tables(audit, sections, link_map.parent, archive_name)

    def rust_address(address: int) -> bool:
        origin = index.find(address)
        return bool(origin and is_rust_origin(origin, archive_name))

    with kernel.open("rb") as stream:
        elf = ELFFile(stream)
        table = elf.get_section_by_name(".symtab")
        text = elf.get_section_by_name(".text")
        text_base, text_data = text["sh_addr"], text.data()
        functions: list[Function] = []
        global_functions: dict[str, Function] = {}
        probestack_addresses: set[int] = set()
        for symbol in table.iter_symbols():
            defined = symbol["st_shndx"] != "SHN_UNDEF"
            if symbol["st_info"]["type"] == "STT_FUNC" and symbol["st_size"] and defined:
                function = Function(symbol["st_value"], symbol["st_size"], symbol.name)
                functions.append(function)
                if symbol["st_info"]["bind"] in ("STB_GLOBAL", "STB_WEAK"):
                    global_functions[symbol.name] = function
            if ProbestackFunctionPattern.match(symbol.name) and defined:
                probestack_addresses.add(symbol["st_value"])
            if symbol["st_info"]["bind"] in ("STB_GLOBAL", "STB_WEAK") and defined and rust_address(symbol["st_value"]):
                check_rust_global(audit, "BROOK.elf", symbol.name, True, intrinsics)
        function_index = FunctionIndex(functions)

        def code_of(function: Function) -> bytes:
            offset = function.start - text_base
            return text_data[offset:offset + function.size]

        def read_pointer(address: int) -> int | None:
            """The 8-byte value the image holds at address, or None (no such data, or .bss)."""
            for section in elf.iter_sections():
                if (section["sh_flags"] & 0x2 and section["sh_type"] == "SHT_PROGBITS"  # SHF_ALLOC
                        and section["sh_addr"] <= address <= section["sh_addr"] + section["sh_size"] - 8):
                    offset = address - section["sh_addr"]
                    return int.from_bytes(section.data()[offset:offset + 8], "little")
            return None

        # Providers of the mem* routines: exactly the object runtime.cpp.obj.
        for routine in MemoryRoutines:
            function = global_functions.get(routine)
            if function is None:
                if routine in RequiredMemoryRoutines:
                    audit.fail(f"BROOK.elf: {routine} is not defined")
                audit.notes.append(f"provider {routine}: absent (no caller)")
                continue
            origin = index.find(function.start)
            provider = origin.origin if origin else "unknown"
            audit.notes.append(f"provider {routine}: {provider}")
            if Path(provider).name != MemoryRoutineProvider:
                audit.fail(f"BROOK.elf: {routine} comes from {provider}, must be {MemoryRoutineProvider}")

        # Rust-origin functions: instructions and frames.
        disassembler = make_disassembler(False)

        def is_probestack_call(instruction) -> bool:
            match = CallTargetPattern.match(instruction.op_str)
            return bool(match) and int(match.group(1), 0) in probestack_addresses

        rust_functions = [function for function in function_index.functions if rust_address(function.start)]
        for function in rust_functions:
            check_rust_function(audit, "BROOK.elf", function.name, code_of(function), function.start,
                                is_probestack_call, disassembler)

        # No call path from the NMI, #DF and #MC handlers into Rust.
        for handler in IstHandlers:
            check_ist_handler(audit, handler, disassembler, function_index, code_of, rust_address, read_pointer)

    text_bytes = sum(s.size for s in rust_sections if s.output.startswith(".text"))
    data_bytes = sum(s.size for s in rust_sections if not s.output.startswith(".text"))
    audit.notes.append(f"Rust in BROOK.elf: text {text_bytes} bytes, data/rodata/bss {data_bytes} bytes, "
                       f"{len(rust_functions)} functions")


# Capstone prints direct targets in hex, or in decimal when they are small.
CallTargetPattern = re.compile(r"^(0x[0-9a-f]+|\d+)$")


# An entry of a table of addresses, as a switch or a call through a function table reads it.
TableEntryPattern = re.compile(r"^qword ptr \[r[a-z0-9]+\*8 ([+-]) (0x[0-9a-f]+|\d+)\]$")


def is_switch(instruction, previous, function: Function, read_pointer) -> bool:
    """True for a jump through a jump table of the function itself:

        jmp qword ptr [reg*8 + table]
    or  mov reg, qword ptr [reg*8 + table]
        jmp reg

    A tail call through a table of function pointers looks the same, so the
    table's first entry must point into the function.
    """
    operand = instruction.op_str
    if instruction.mnemonic != "jmp":
        return False
    if previous is not None and previous.mnemonic == "mov":
        destination, _, source = previous.op_str.partition(", ")
        if destination == operand:
            operand = source
    match = TableEntryPattern.match(operand)
    if not match:
        return False
    displacement = int(match.group(2), 0)
    table = displacement if match.group(1) == "+" else (1 << 64) - displacement
    target = read_pointer(table)
    return target is not None and function.start <= target < function.start + function.size


def symbol_pattern(name: str) -> re.Pattern:
    """Matches the C, file-static and brook-namespace symbols of a function called name."""
    return re.compile(rf"^(?:{name}|_ZL?{len(name)}{name}.*|_ZN5brookL?{len(name)}{name}E.*)$")


def check_ist_handler(audit: Audit, handler: IstHandler, disassembler, function_index: FunctionIndex, code_of,
                      rust_address, read_pointer) -> None:
    """Fails if the handler or one of its callbacks reaches Rust, or if the search cannot see a call it makes."""
    def named(name: str) -> list[Function]:
        pattern = symbol_pattern(name)
        return [function for function in function_index.functions if pattern.match(function.name)]

    if audit.allow_test_exports and handler.installer and not named(handler.entry) and not named(handler.installer):
        audit.notes.append(f"{handler.entry}: not in this test-hook kernel, and neither is {handler.installer}")
        return
    roots = []
    for name in (handler.entry, *handler.callbacks):
        found = named(name)
        if not found:
            audit.fail(f"BROOK.elf: IST handler entry {name} not found")
        roots += found
    if not roots:
        return
    search = reaches(disassembler, function_index, code_of, roots, rust_address, read_pointer)
    if search.path:
        audit.notes.append(f"{handler.entry}: reaches Rust")
        audit.fail(f"BROOK.elf: {handler.entry} reaches Rust code: {' -> '.join(search.path)}")
        return
    audit.notes.append(f"{handler.entry}: {search.visited} functions reachable by direct calls, none in Rust; "
                       f"{len(search.indirect_callers)} of them also call through pointers")
    if search.unresolved:
        # An assembly routine without .type/.size, for example: its own calls were not searched.
        audit.fail(f"BROOK.elf: {handler.entry} calls code outside any sized function: {', '.join(search.unresolved)}")
    if handler.indirect_callers is None:
        return
    allowed = [symbol_pattern(name) for name in handler.indirect_callers]
    for name in search.indirect_callers:
        if not any(pattern.match(name) for pattern in allowed):
            audit.fail(f"BROOK.elf: {handler.entry} reaches {name}, which calls through a pointer the audit cannot follow")


@dataclasses.dataclass(frozen=True)
class CallSearch:
    path: list[str] | None       # the way into Rust, if there is one
    visited: int                 # functions searched
    unresolved: list[str]        # direct calls whose target lies in no sized function
    indirect_callers: list[str]  # functions that call, or jump out, through a register or memory


def reaches(disassembler, function_index: FunctionIndex, code_of, roots: list[Function], rust_address,
            read_pointer) -> CallSearch:
    """Breadth-first search over direct call/jmp edges between address ranges.

    A target counts as Rust when the link map places its address in a Rust input
    section, so a jump into the middle of a Rust function is caught too. Indirect
    calls are not followed; the functions that make them are returned.
    """
    def label(function: Function) -> str:
        return f"{function.name}@{function.start:#x}"

    parents: dict[Function, Function | None] = {root: None for root in roots}
    queue = list(roots)
    unresolved: list[str] = []
    indirect_callers: dict[str, None] = {}  # a dict keeps the order and drops repeats
    while queue:
        function = queue.pop(0)
        current = None
        for instruction in disassembler.disasm(code_of(function), function.start):
            previous, current = current, instruction
            if instruction.mnemonic != "call" and not instruction.mnemonic.startswith("j"):
                continue
            match = CallTargetPattern.match(instruction.op_str)
            if not match:
                if not is_switch(instruction, previous, function, read_pointer):
                    indirect_callers[function.name] = None
                continue
            target = int(match.group(1), 0)
            if function.start <= target < function.start + function.size:
                continue  # branch inside the function
            if rust_address(target):
                chain, cursor = [f"{target:#x} (Rust)"], function
                target_function = function_index.containing(target)
                if target_function:
                    chain = [label(target_function)]
                while cursor is not None:
                    chain.append(label(cursor))
                    cursor = parents[cursor]
                return CallSearch(list(reversed(chain)), len(parents), unresolved, list(indirect_callers))
            callee = function_index.containing(target)
            if callee is None:
                unresolved.append(f"{target:#x} from {label(function)}")
            elif callee not in parents:
                parents[callee] = function
                queue.append(callee)
    return CallSearch(None, len(parents), unresolved, list(indirect_callers))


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
