#!/usr/bin/env python3
"""Audit supported compiled x86-64 entry templates; inventory unsupported returns.

Run in nix-shell. This is a bounded structural check under the SysV callee ABI,
not a proof of arbitrary handler bodies or hardware interrupt delivery.
"""
import argparse
import hashlib
import json
import re
from pathlib import Path

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from capstone.x86 import X86_OP_IMM
from elftools.elf.elffile import ELFFile

REGS = "rax rbx rcx rdx rsi rdi rbp r8 r9 r10 r11 r12 r13 r14 r15".split()
UNMODELED_ENTRIES = {
    "_ZN5brookL19ForkChildTrampolineEv",
    "BrookSyscallDispatcher", "_ZN5brook16SwitchToUserModeEmm",
    "PanicNmiHandlerAsm",
}
SPECIAL_ENTRIES = {"_ZN5brookL17LapicTimerHandlerEv": "timer",
                   "_ZN5brookL19TlbShootdownHandlerEv": "tlb",
                   "_ZN5brookL17ReschedIpiHandlerEv": "resched"}
DECODER = Cs(CS_ARCH_X86, CS_MODE_64)
DECODER.detail = True


class Invalid(ValueError):
    pass


def audit(instructions, error_vector=None, profile="irq", probe_target=None, targets=None):
    """Recognize the entire template, including branch targets, not a checklist.

    A mismatch fails for explicitly nominated full-exception stubs. Other return
    paths are unsupported until their complete template/control flow is modeled.
    """
    i = 0

    def take(mnemonic, operands=None):
        nonlocal i
        if i >= len(instructions):
            raise Invalid(f"missing {mnemonic} at end")
        ins = instructions[i]
        if ins.mnemonic != mnemonic or (operands is not None and ins.op_str != operands):
            raise Invalid(f"{ins.address:#x}: expected {mnemonic} {operands or ''}; got {ins.mnemonic} {ins.op_str}")
        i += 1
        return ins

    if error_vector in (6, 128):
        take("push", "0")
    for reg in REGS:
        take("push", reg)
    take("mov", "ecx, 0xc0000101")
    take("rdmsr")
    take("test", "edx, 0x80000000")
    kernel_branch = take("jne")
    take("swapgs")
    take("mov", "ebx, 1")
    done_branch = take("jmp")
    kernel_label = take("xor", "ebx, ebx")
    done_label = instructions[i]
    mask = (1 << 64) - 1
    if kernel_branch.operands[0].imm & mask != kernel_label.address or done_branch.operands[0].imm & mask != done_label.address:
        raise Invalid("GS entry branch target changed")
    vector_save = profile != "tlb"
    if vector_save:
        take("mov", "r14, rsp")
    if error_vector is not None:
        take("mov", "rdi, r14")
        take("mov", f"rsi, {hex(error_vector) if error_vector >= 10 else error_vector}")
    if vector_save:
        take("sub", "rsp, 0x480")
        take("and", "rsp, 0xffffffffffffffc0")
        take("mov", "r15, rsp")
        take("xor", "eax, eax")
        for offset in range(512, 576, 8):
            take("mov", f"qword ptr [r15 + {offset:#x}], rax")
        take("mov", "eax, 7")
        take("xor", "edx, edx")
        take("xsave64", "ptr [r15]")
    if error_vector is not None:
        take("mov", "rdx, r15")
    if profile == "timer":
        take("mov", "rdi, qword ptr [r14 + 0x78]")
        take("mov", "rsi, qword ptr [r14 + 0x80]")
        take("mov", "rdx, qword ptr [r14 + 0x40]")
        take("mov", "rcx, qword ptr [r14 + 0x90]")
    if profile == "resched":
        take("mov", "rdi, qword ptr [r14 + 0x80]")
    take("cld")
    call = take("call")
    if len(call.operands) != 1 or call.operands[0].type != X86_OP_IMM:
        raise Invalid("unmodeled indirect C call")
    if profile in {"timer", "resched"} and (targets is None or
       call.operands[0].imm & mask != targets[profile]):
        raise Invalid("IRQ inner handler target changed")
    if profile in {"timer", "resched"}:
        take("mov", "rdi, r14")
        take("mov", "rsi, r15")
        if profile == "timer": take("xor", "edx, edx")
        else: take("mov", "edx, 1")
        probe=take("call")
        if len(probe.operands)!=1 or probe.operands[0].type!=X86_OP_IMM or \
           (probe_target is not None and probe.operands[0].imm&mask!=probe_target):
            raise Invalid("IRQ signal probe target changed")
    if profile == "timer":
        take("lea", "rdi, [r14 + 0x78]")
        validate = take("call")
        if len(validate.operands) != 1 or validate.operands[0].type != X86_OP_IMM or \
           targets is None or validate.operands[0].imm & mask != targets["validator"]:
            raise Invalid("timer validator target changed")
    if vector_save:
        take("mov", "eax, 7")
        take("xor", "edx, edx")
        take("xrstor64", "ptr [r15]")
        take("mov", "rsp, r14")
    take("test", "ebx, ebx")
    no_swap = take("je")
    take("swapgs")
    first_pop = instructions[i].address
    if no_swap.operands[0].imm & mask != first_pop:
        raise Invalid("GS exit branch target changed")
    for reg in reversed(REGS):
        take("pop", reg)
    if error_vector is not None:
        take("add", "rsp, 8")
    take("pushfq")
    take("and", "qword ptr [rsp], 0xfffffffffffbbbff")
    take("popfq")
    take("iretq")
    if any(ins.mnemonic not in {"nop", "int3"} for ins in instructions[i:]):
        raise Invalid("unmodeled trailing instructions")
    checks = ["all-GPR-save-and-reverse-restore", "frame-slot-discard",
              "DF-clear-before-C", "GS-entry-exit-branch-targets",
              "live-IRET-flags-normalized"]
    if vector_save:
        checks += ["RSP-restored-from-saved-frame", "C-call-64-byte-alignment",
                   "XSAVE-XRSTOR-pair", "XSAVE-header-zeroed"]
    else:
        checks += ["RSP-balanced-pushes-pops", "C-call-alignment-from-hardware-IRQ-frame"]
    if profile == "timer":
        checks += ["interrupted-RIP-CS-RBP-slot-offsets", "validator-before-vector-restore", "IRQ-signal-frame-FP-source"]
    if profile == "resched":
        checks += ["interrupted-CS-slot-offset", "IRQ-signal-frame-FP-source"]
    return {"contract": "full-exception" if error_vector else profile,
            "error_slot_bytes": 8 if error_vector else 0,
            "call_target": hex(call.operands[0].imm & ((1 << 64) - 1)),
            "checks": checks}


def nominated(name):
    return (name in {"ExceptionStub6", "ExceptionStub13", "ExceptionStub14", "ExceptionStub128"} or name in SPECIAL_ENTRIES
            or any(part in name for part in ("SharedIrqStub", "KbdIrqHandler", "MouseIrqHandler")) and not name.endswith("Inner")
            or "RegisterTestIrqWrapper" in name)


def functions(path):
    with path.open("rb") as stream:
        elf = ELFFile(stream)
        if elf.get_machine_arch() != "x64":
            raise Invalid("x86-64 ELF required")
        symbols = elf.get_section_by_name(".symtab")
        if symbols is None:
            raise Invalid("ELF symbol table required; do not audit a stripped image")
        for symbol in symbols.iter_symbols():
            if symbol["st_info"]["type"] != "STT_FUNC" or not symbol["st_size"]:
                continue
            section_id = symbol["st_shndx"]
            if not isinstance(section_id, int):
                continue
            section = elf.get_section(section_id)
            offset = symbol["st_value"] - section["sh_addr"]
            data = section.data()[offset:offset + symbol["st_size"]]
            ins = list(DECODER.disasm(data, symbol["st_value"]))
            if (not nominated(symbol.name) and symbol.name not in UNMODELED_ENTRIES
                    and not any(x.mnemonic in {"iretq", "sysretq", "sysret"} for x in ins)):
                continue
            if sum(x.size for x in ins) != len(data):
                raise Invalid(f"incomplete decode: {symbol.name}")
            yield symbol.name, data, ins


def scalar_leaf(path, address, mutation=None):
    """Prove the non-XSAVE TLB callee has no vector/FPU operations or callees.

    Deliberately narrow scalar instruction model, including local branch bounds.
    A new instruction or out-of-function tail call requires an explicit review.
    """
    # MFENCE is scalar and preserves registers/FPU state; the memory-barrier
    # epoch shares the TLB IPI's existing GPR-only interrupt wrapper.
    allowed = {"push", "pop", "mov", "cmp", "test", "xor", "bt", "ret",
               "ja", "je", "jmp", "jae", "jbe", "invlpg", "nop", "mfence"}
    with path.open("rb") as stream:
        elf = ELFFile(stream)
        symbols = elf.get_section_by_name(".symtab")
        symbol = next((s for s in symbols.iter_symbols() if s["st_value"] == address
                       and s["st_info"]["type"] == "STT_FUNC" and s["st_size"]), None)
        if symbol is None:
            raise Invalid("TLB callee lacks a bounded ELF function")
        section = elf.get_section(symbol["st_shndx"])
        offset = address - section["sh_addr"]
        data = section.data()[offset:offset + symbol["st_size"]]
        if mutation:
            original = list(DECODER.disasm(data, address))
            if mutation == "vector-clobber":
                if data[:4] != b"\x55\x48\x89\xe5":
                    raise RuntimeError("scalar mutation prologue fixture changed")
                data = b"\x66\x0f\xef\xc0" + data[4:]  # PXOR XMM0,XMM0
            else:
                target = next(x for x in original if
                              (mutation in {"callee-call", "external-branch"} and x.size >= 5 and x.mnemonic == "mov")
                              or (mutation == "missing-return" and x.mnemonic == "ret"))
                if mutation == "callee-call":
                    replacement = b"\xe8\0\0\0\0" + b"\x90" * (target.size - 5)
                elif mutation == "external-branch":
                    # A fixed rel8 displacement may land inside a larger leaf.
                    # Always target well past this function, regardless of size.
                    displacement=address+len(data)+4096-(target.address+5)
                    replacement=b"\xe9"+displacement.to_bytes(4,"little",signed=True)+b"\x90"*(target.size-5)
                else:
                    replacement = b"\x90" * target.size
                position = target.address - address
                data = data[:position] + replacement + data[position + target.size:]
        ins = list(DECODER.disasm(data, address))
        if sum(x.size for x in ins) != len(data):
            raise Invalid("incomplete scalar-leaf decode")
        starts = {x.address for x in ins}
        for x in ins:
            if x.mnemonic not in allowed:
                raise Invalid(f"TLB leaf unmodeled instruction: {x.mnemonic} {x.op_str}")
            if x.mnemonic.startswith("j"):
                if len(x.operands) != 1 or x.operands[0].type != X86_OP_IMM or (x.operands[0].imm & ((1 << 64) - 1)) not in starts:
                    raise Invalid("TLB leaf branch is not a local instruction boundary")
            if x.mnemonic == "ret" and x.op_str:
                raise Invalid("unmodeled TLB leaf return stack adjustment")
        if not any(x.mnemonic == "ret" for x in ins):
            raise Invalid("TLB leaf has no return")
        return {"function": symbol.name, "instructions": len(ins),
                "proof": "bounded scalar leaf; no calls, external branches or FPU/vector instructions"}

# Unoptimized (-O0) TLB callee model. An explicit ALLOWLIST: anything not listed here, including
# every FPU, MMX, SSE, AVX and state-restore instruction (FXRSTOR64, XRSTOR64, ...), is rejected as
# unclassified, so a new instruction needs a deliberate review rather than slipping past a denylist.
CLOSURE_SCALAR = {"push", "pop", "mov", "movzx", "movsx", "movsxd", "lea", "add", "sub", "and", "or", "xor",
                  "shl", "shr", "sar", "neg", "not", "inc", "dec", "cmp", "test", "bt", "nop", "mfence",
                  "invlpg", "ret"}
CLOSURE_CONDITIONAL_JUMPS = {"ja", "jae", "jb", "jbe", "je", "jne", "jg", "jge", "jl", "jle", "js", "jns"}
CLOSURE_FUNCTION_LIMIT = 64  # a handler that fans out further needs an explicit review
ADDRESS_MASK = (1 << 64) - 1


def check_closure(root, body_of):
    """Prove everything reachable from `root` is scalar, following every control-flow edge.

    At -O0 the non-XSAVE TLB callee is not a leaf: it keeps a frame and calls helpers, so the leaf
    model's "no calls" rule cannot hold. The property both models protect is that nothing reachable
    runs vector/FPU code without an XSAVE image.

    `body_of(address)` returns (name, bytes) for a bounded function that STARTS at `address`, or
    raises Invalid. Per function the walk is over instructions, not bytes, from the entry:
      * every executed instruction must be on the allowlist (unclassified is rejected);
      * conditional jumps follow both the taken and the not-taken edge;
      * direct jumps and calls must land on a decoded instruction boundary of their own function,
        or on the start of another bounded function (tail call or call); never mid-instruction;
      * falling off the end of a function is rejected; indirect call or jump is rejected;
      * the number of functions is capped.
    Release builds keep the stricter leaf model; build.sh selects this one only for unoptimized kernels.
    """
    functions, pending = {}, [root]
    while pending:
        entry = pending.pop()
        if entry in functions:
            continue
        if len(functions) >= CLOSURE_FUNCTION_LIMIT:
            raise Invalid("TLB closure exceeds the reviewed function limit")
        name, data = body_of(entry)
        decoded = {x.address: x for x in DECODER.disasm(bytes(data), entry)}
        if sum(x.size for x in decoded.values()) != len(data):
            raise Invalid(f"incomplete decode in TLB closure: {name}")
        functions[entry] = name
        end = entry + len(data)
        has_return, walked, work = False, set(), [entry]
        while work:
            at = work.pop()
            if at in walked:
                continue
            walked.add(at)
            x = decoded.get(at)
            if x is None:
                raise Invalid(f"TLB closure edge into {at:#x} is not a decoded instruction boundary of {name}")
            m = x.mnemonic
            direct = len(x.operands) == 1 and x.operands[0].type == X86_OP_IMM
            destination = x.operands[0].imm & ADDRESS_MASK if direct else None
            if m == "call" or m == "jmp" or m in CLOSURE_CONDITIONAL_JUMPS:
                if not direct:
                    raise Invalid(f"TLB closure indirect {m} in {name} at {at:#x}")
                if m == "call" or not entry <= destination < end:
                    if m != "call" and m in CLOSURE_CONDITIONAL_JUMPS:
                        raise Invalid(f"TLB closure conditional jump leaves {name} at {at:#x}")
                    pending.append(destination)  # must be a bounded function start; checked when popped
                else:
                    work.append(destination)
                if m != "jmp":
                    work.append(x.address + x.size)
                continue
            if m not in CLOSURE_SCALAR:
                raise Invalid(f"TLB closure unclassified instruction in {name} at {at:#x}: {m} {x.op_str}")
            if m == "ret":
                if x.op_str:  # RET imm16 would pop extra bytes and shift the interrupted caller's stack
                    raise Invalid(f"TLB closure return with stack adjustment in {name} at {at:#x}")
                has_return = True
                continue
            work.append(x.address + x.size)
        for at in walked:
            if at >= end:
                raise Invalid(f"TLB closure falls off the end of {name}")
        if entry == root and not has_return:
            raise Invalid("TLB closure root has no return")
    return {"functions": functions}


def scalar_closure(path, address, mutation=None):
    """check_closure over the kernel ELF, optionally with a mutation applied to the root function."""
    with path.open("rb") as stream:
        elf = ELFFile(stream)
        symbols = elf.get_section_by_name(".symtab")
        by_address = {s["st_value"]: s for s in symbols.iter_symbols()
                      if s["st_info"]["type"] == "STT_FUNC" and s["st_size"]}

        def body_of(target):
            symbol = by_address.get(target)
            if symbol is None:
                raise Invalid(f"TLB closure target {target:#x} is not the start of a bounded ELF function")
            section = elf.get_section(symbol["st_shndx"])
            offset = target - section["sh_addr"]
            data = section.data()[offset:offset + symbol["st_size"]]
            if mutation and target == address:
                data = _mutate_closure_root(data, target, mutation)
            return symbol.name, data

        result = check_closure(address, body_of)
    return {"function": by_address[address].name, "functions_reached": len(result["functions"]),
            "proof": "unoptimized: every reachable instruction is on the scalar allowlist; all conditional, "
                     "fallthrough, call and jump edges followed to decoded boundaries; no indirect branch"}


def _mutate_closure_root(data, address, mutation):
    original = list(DECODER.disasm(bytes(data), address))
    if mutation == "vector-clobber":
        if bytes(data[:4]) != b"\x55\x48\x89\xe5":
            raise RuntimeError("scalar mutation prologue fixture changed")
        return b"\x66\x0f\xef\xc0" + bytes(data[4:])  # PXOR XMM0,XMM0
    if mutation == "missing-return":
        target = next(x for x in original if x.mnemonic == "ret")
        replacement = b"\x90" * target.size
    else:
        # callee-call: a call to an address that is no bounded function; external-branch: a tail jump there.
        target = next(x for x in original if x.mnemonic == "call")
        opcode = b"\xe8" if mutation == "callee-call" else b"\xe9"
        displacement = (address + len(data) + 1) - (target.address + 5)
        replacement = opcode + displacement.to_bytes(4, "little", signed=True)
    position = target.address - address
    return bytes(data[:position]) + replacement + bytes(data[position + target.size:])


# Synthetic regression controls for check_closure: (name, {address: bytes}, accepted?). Function A at
# 0x1000 is the root. Encodings: 74 xx je, 75 xx jne, eb xx jmp, e8 call, c3 ret, 90 nop.
CLOSURE_FNINIT = b"\xdb\xe3"                  # x87 FNINIT
CLOSURE_FXRSTOR64 = b"\x48\x0f\xae\x0c\x24"   # FXRSTOR64 [rsp]
CLOSURE_XRSTOR64 = b"\x48\x0f\xae\x2c\x24"    # XRSTOR64 [rsp]
CLOSURE_CONTROLS = (
    ("scalar-branchy-accepted", {0x1000: b"\x85\xff\x74\x02\x90\x90\xc3"}, True),
    ("fpu-on-taken-edge", {0x1000: b"\x85\xff\x75\x01\xc3" + CLOSURE_FNINIT + b"\xc3"}, False),
    ("fpu-on-not-taken-edge", {0x1000: b"\x85\xff\x74\x03" + CLOSURE_FNINIT + b"\xc3\xc3"}, False),
    ("fallthrough-into-fpu", {0x1000: b"\x90" + CLOSURE_FNINIT + b"\xc3"}, False),
    ("fallthrough-off-function-end", {0x1000: b"\x85\xff\x74\x00\x90"}, False),
    ("jump-into-instruction-middle", {0x1000: b"\xeb\x01\xb8\xc3\x90\x90\x90\xc3"}, False),
    ("conditional-jump-into-instruction-middle", {0x1000: b"\x85\xff\x74\x01\xb8\xc3\x90\x90\x90\xc3"}, False),
    ("fxrstor64", {0x1000: CLOSURE_FXRSTOR64 + b"\xc3"}, False),
    ("xrstor64", {0x1000: CLOSURE_XRSTOR64 + b"\xc3"}, False),
    ("fpu-in-callee", {0x1000: b"\xe8\xfb\x0f\x00\x00\xc3", 0x2000: CLOSURE_FNINIT + b"\xc3"}, False),
    ("call-to-mid-function", {0x1000: b"\xe8\xfc\x0f\x00\x00\xc3", 0x2000: b"\x90\x90\xc3"}, False),
    ("indirect-call", {0x1000: b"\xff\xd0\xc3"}, False),
    ("ret-with-stack-adjustment-root", {0x1000: b"\xc2\x08\x00"}, False),
    ("ret-with-stack-adjustment-callee", {0x1000: b"\xe8\xfb\x0f\x00\x00\xc3", 0x2000: b"\xc2\x08\x00"}, False),
    ("scalar-callee-accepted", {0x1000: b"\xe8\xfb\x0f\x00\x00\xc3", 0x2000: b"\x90\xc3"}, True),
)


def closure_controls():
    """Run CLOSURE_CONTROLS; a wrong verdict raises, so the audit cannot silently lose a case."""
    results = []
    for name, memory, accepted in CLOSURE_CONTROLS:
        def body_of(target, memory=memory):
            if target not in memory:
                raise Invalid(f"{target:#x} is not the start of a bounded function")
            return f"synthetic{target:#x}", memory[target]
        try:
            check_closure(0x1000, body_of)
            verdict = True
        except Invalid:
            verdict = False
        if verdict != accepted:
            raise Invalid(f"closure control {name}: expected {'accept' if accepted else 'reject'}")
        results.append({"function": "synthetic", "mutation": name, "rejected": not accepted})
    return results


# The compiler's __attribute__((interrupt)) handlers for vectors with an error code, and the functions
# they call, take (InterruptFrame*, unsigned long): this is how that ends in a mangled name.
ERROR_CODE_SIGNATURE = "P14InterruptFramem"
ERROR_CODE_HANDLER = re.compile(r"ExceptionHandler(\d+)" + ERROR_CODE_SIGNATURE)
ERROR_CODE_VECTORS = {8, 10, 11, 12, 17, 21, 29, 30}  # 13 and 14 have assembly stubs, audited above
STACK_ALIGNMENT = 16  # what the SysV ABI promises a called function


def bounded_functions(path):
    """address -> (name, bytes) for every function in the ELF."""
    with path.open("rb") as stream:
        elf = ELFFile(stream)
        sections = {}
        result = {}
        for symbol in elf.get_section_by_name(".symtab").iter_symbols():
            index = symbol["st_shndx"]
            if symbol["st_info"]["type"] != "STT_FUNC" or not symbol["st_size"] or not isinstance(index, int):
                continue
            if index not in sections:
                section = elf.get_section(index)
                sections[index] = section["sh_addr"], section.data()
            start, data = sections[index]
            offset = symbol["st_value"] - start
            result[symbol["st_value"]] = symbol.name, data[offset:offset + symbol["st_size"]]
        return result


def stack_realignment(data, address):
    """The AND that aligns RSP in a function's prologue, whatever RSP was on entry; None without one."""
    prologue = DECODER.disasm(bytes(data), address)
    for x in prologue:
        if x.mnemonic in {"push", "endbr64"} or (x.mnemonic, x.op_str) == ("mov", "rbp, rsp"):
            continue
        if x.mnemonic != "and" or not x.op_str.startswith("rsp, ") or x.operands[1].type != X86_OP_IMM:
            return None
        cleared = -x.operands[1].imm  # AND with -n rounds down to n when n is a power of two
        if cleared < STACK_ALIGNMENT or cleared & (cleared - 1):
            return None
        following = next(prologue, None)
        if following is None or following.mnemonic == "push":
            return None
        if following.mnemonic == "sub" and following.op_str.startswith("rsp, ") and \
           (following.operands[1].type != X86_OP_IMM or following.operands[1].imm % STACK_ALIGNMENT):
            return None
        return x
    return None


def error_code_handler_callees(data, address, body_of):
    """Every function the handler can enter must realign its stack; returns their addresses."""
    end = address + len(data)
    instructions = list(DECODER.disasm(bytes(data), address))
    if sum(x.size for x in instructions) != len(data):
        raise Invalid("incomplete decode of an error-code handler")
    callees = []
    for x in instructions:
        if x.mnemonic != "call" and not x.mnemonic.startswith("j"):
            continue
        if len(x.operands) != 1 or x.operands[0].type != X86_OP_IMM:
            raise Invalid(f"indirect {x.mnemonic} in an error-code handler at {x.address:#x}")
        target = x.operands[0].imm & ((1 << 64) - 1)
        if x.mnemonic != "call" and address <= target < end:
            continue
        name, body = body_of(target)
        if stack_realignment(body, target) is None:
            raise Invalid(f"{name} is called from an error-code handler and does not realign its stack")
        callees.append(target)
    if not callees:
        raise Invalid("error-code handler calls nothing")
    return callees


def error_code_handlers(path, mutations=False):
    """Check all of them. Returns (checked, rejected mutations); raises Invalid for a bad kernel."""
    bodies = bounded_functions(path)

    def body_of(target):
        if target not in bodies:
            raise Invalid(f"error-code handler target {target:#x} is not the start of a bounded function")
        return bodies[target]

    handlers = {address: body for address, body in bodies.items()
                if body[0].split(".")[0].endswith(ERROR_CODE_SIGNATURE)
                and (ERROR_CODE_HANDLER.search(body[0]) or stack_realignment(body[1], address) is None)}
    vectors = {int(match.group(1)) for name, _ in handlers.values()
               if (match := ERROR_CODE_HANDLER.search(name))}
    if vectors != ERROR_CODE_VECTORS:
        raise Invalid(f"error-code handlers changed: {sorted(vectors)}")
    checked, rejected = [], []
    for address, (name, data) in sorted(handlers.items()):
        callees = error_code_handler_callees(data, address, body_of)
        checked.append({"function": name, "checks": ["error-code-callee-realigns-stack"],
                        "callees": [bodies[callee][0] for callee in callees]})
        if not mutations:
            continue
        cases = []
        for callee in callees:
            body = bodies[callee][1]
            align = stack_realignment(body, callee)
            at = align.address - callee
            # What the compiler emits without the attribute, and an alignment that is too small.
            for label, replacement in (("callee-without-realignment", b"\x90" * align.size),
                                       ("callee-aligns-to-8", b"\x48\x83\xe4\xf8" + b"\x90" * (align.size - 4))):
                cases.append((label, data, {callee: body[:at] + replacement + body[at + align.size:]}))
        call = next(x for x in DECODER.disasm(bytes(data), address) if x.mnemonic == "call")
        at = call.address - address
        to_itself = (address - (call.address + call.size)).to_bytes(4, "little", signed=True)
        for label, replacement in (("calls-unaligned-function", b"\xe8" + to_itself),
                                   ("indirect-call", b"\xff\xd0" + b"\x90" * (call.size - 2))):
            cases.append((label, data[:at] + replacement + data[at + call.size:], {}))
        for label, changed, replaced in cases:
            try:
                error_code_handler_callees(changed, address, lambda target: (body_of(target)[0], replaced[target])
                                           if target in replaced else body_of(target))
            except Invalid:
                rejected.append({"function": name, "mutation": label, "rejected": True})
            else:
                raise Invalid(f"error-code handler mutation accepted: {name}: {label}")
    return checked, rejected


def mutation_checks(name, data, instructions, vector, profile="irq", probe_target=None, targets=None):
    """Decode mutated machine bytes and require the audit to reject them."""
    results = []
    cases = [
        ("DF-STD", next(x for x in instructions if x.mnemonic == "cld"), b"\xfd"),
        ("wrong-GPR-pop", next(x for x in instructions if x.mnemonic == "pop" and x.op_str == "r15"), b"\x41\x5e"),
        ("wrong-GS-branch", next(x for x in instructions if x.mnemonic == "jne"), None),
    ]
    if profile != "tlb":
        cases.append(("missing-XSAVE", next(x for x in instructions if x.mnemonic == "xsave64"), None))
    if profile == "timer":
        ins = next(x for x in instructions if x.mnemonic == "mov" and x.op_str == "rdi, qword ptr [r14 + 0x78]")
        cases.append(("wrong-interrupted-RIP-slot", ins, bytes(ins.bytes[:-1]) + b"\x70"))
    if profile == "resched":
        ins = next(x for x in instructions if x.mnemonic == "mov" and x.op_str == "rdi, qword ptr [r14 + 0x80]")
        cases.append(("wrong-interrupted-CS-slot", ins, bytes(ins.bytes[:-4]) + b"\x78\0\0\0"))
    if profile in {"timer","resched"}:
        for label, target in [("wrong-IRQ-inner-target",targets[profile])] + \
                             ([("wrong-validator-target",targets["validator"])] if profile=="timer" else []):
            call=next(x for x in instructions if x.mnemonic=="call" and x.operands[0].type==X86_OP_IMM and
                      x.operands[0].imm&((1<<64)-1)==target)
            changed=bytearray(call.bytes);changed[-1]^=1
            cases.append((label,call,bytes(changed)))
        frame=next(x for x in instructions if x.mnemonic=="mov" and x.op_str=="rdi, r14")
        changed=bytearray(frame.bytes);changed[-1]^=8
        cases.append(("wrong-IRQ-signal-frame-argument",frame,bytes(changed)))
        argument=next(x for x in instructions if x.mnemonic=="mov" and x.op_str=="rsi, r15")
        changed=bytearray(argument.bytes);changed[-1]^=8
        cases.append(("wrong-IRQ-signal-FP-argument",argument,bytes(changed)))
        source=next(x for x in instructions if (x.mnemonic,x.op_str)==
                    (("xor","edx, edx") if profile=="timer" else ("mov","edx, 1")) and
                    x.address>argument.address)
        cases.append(("missing-IRQ-signal-source",source,None))
        probe=next(x for x in instructions if x.mnemonic=="call" and x.operands[0].type==X86_OP_IMM and
                   x.operands[0].imm&((1<<64)-1)==probe_target)
        changed=bytearray(probe.bytes);changed[-1]^=1
        cases.append(("wrong-IRQ-signal-target",probe,bytes(changed)))
    if vector is not None:
        argument=next(x for x in instructions if x.mnemonic=="mov" and x.op_str=="rdx, r15")
        cases.append(("missing-FP-image-argument",argument,None))
        changed=bytearray(argument.bytes);changed[-1]^=8
        cases.append(("wrong-FP-image-argument",argument,bytes(changed)))
        cases.append(("wrong-error-discard", next(x for x in instructions if x.mnemonic == "add" and x.op_str == "rsp, 8"), b"\x48\x83\xc4\x10"))
    for label, ins, replacement in cases:
        if label == "wrong-GS-branch":
            changed = bytearray(ins.bytes)
            changed[-1] ^= 1
            replacement = bytes(changed)
        replacement = replacement or b"\x90" * ins.size
        if len(replacement) != ins.size:
            raise Invalid("mutation fixture length changed")
        offset = ins.address - instructions[0].address
        mutated = data[:offset] + replacement + data[offset + ins.size:]
        try:
            audit(list(DECODER.disasm(mutated, instructions[0].address)), vector, profile, probe_target, targets)
        except Invalid:
            results.append({"function": name, "mutation": label, "rejected": True})
        else:
            raise Invalid(f"mutation accepted: {name}: {label}")
    return results


def syscall_fp_contract(instructions,callee):
    """A narrow call/restore contract; not a full dispatcher return proof."""
    mask=(1<<64)-1
    calls=[i for i,x in enumerate(instructions) if x.mnemonic=="call" and
           len(x.operands)==1 and x.operands[0].type==X86_OP_IMM and
           x.operands[0].imm&mask==callee]
    if len(calls)!=1:raise Invalid("expected one signal-return check call")
    i=calls[0]
    expected=[("mov","rdi, r14"),("mov","rsi, rax"),("mov","rdx, r15")]
    if [(x.mnemonic,x.op_str) for x in instructions[i-3:i]]!=expected:
        raise Invalid("signal check must receive the authoritative R15 XSAVE image")
    jump=instructions[i+1]
    if jump.mnemonic!="jmp" or jump.operands[0].type!=X86_OP_IMM:
        raise Invalid("signal check must use the common restoration path")
    target=jump.operands[0].imm&mask
    indices=[j for j,x in enumerate(instructions) if x.address==target]
    if len(indices)!=1:raise Invalid("missing signal restoration target")
    j=indices[0]
    expected=[("mov","r13, rax"),("mov","eax, 7"),("xor","edx, edx"),
              ("xrstor64","ptr [r15]"),("mov","rsp, r14"),("mov","rax, r13")]
    if [(x.mnemonic,x.op_str) for x in instructions[j:j+6]]!=expected:
        raise Invalid("signal check must restore the same R15 XSAVE image")
    return {"argument_address":hex(instructions[i-1].address),
            "scope":"authoritative signal FP argument and common XRSTOR image only"}


def syscall_bad_return_contract(instructions, callee):
    """A return address outside user space must end the program, never stop a CPU.

    Follow the branch the dispatcher takes before SYSRET. Its target must align
    the stack and call the noreturn C function; the dispatcher may not halt.
    """
    mask = (1 << 64) - 1
    if any(x.mnemonic == "hlt" for x in instructions):
        raise Invalid("syscall dispatcher can halt a CPU")
    shift = [i for i, x in enumerate(instructions) if (x.mnemonic, x.op_str) == ("shr", "rax, 0x2f")]
    if len(shift) != 1:
        raise Invalid("expected one check of the return address before SYSRET")
    i = shift[0]
    expected = [("mov", "rax, rcx"), ("shr", "rax, 0x2f"), ("test", "rax, rax"), ("pop", "rax")]
    if [(x.mnemonic, x.op_str) for x in instructions[i-1:i+3]] != expected:
        raise Invalid("return address check changed")
    branch = instructions[i+3]
    if branch.mnemonic != "jne" or branch.operands[0].type != X86_OP_IMM:
        raise Invalid("a bad return address must leave the SYSRET path")
    target = branch.operands[0].imm & mask
    indices = [j for j, x in enumerate(instructions) if x.address == target]
    if len(indices) != 1:
        raise Invalid("missing bad return address target")
    j = indices[0]
    expected = [("and", "rsp, 0xfffffffffffffff0"), ("cld", ""), ("xor", "ebp, ebp")]
    if [(x.mnemonic, x.op_str) for x in instructions[j:j+3]] != expected:
        raise Invalid("bad return address path must prepare a C call")
    call, end = instructions[j+3], instructions[j+4]
    if call.mnemonic != "call" or call.operands[0].type != X86_OP_IMM or call.operands[0].imm & mask != callee:
        raise Invalid("bad return address path must end the program")
    if end.mnemonic != "ud2":
        raise Invalid("bad return address path must not fall through")
    return {"branch_address": hex(branch.address), "call_address": hex(call.address),
            "scope": "check before SYSRET and the path of a refused return address only"}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--mutations", action="store_true")
    parser.add_argument("--unoptimized", action="store_true",
                        help="-O0 kernel: model the TLB callee by call-graph closure instead of as a scalar leaf")
    parser.add_argument("--require-all", action="store_true", help="Fail if any return path is unsupported")
    args = parser.parse_args()
    report = {"elf": str(args.elf.resolve()), "sha256": hashlib.sha256(args.elf.read_bytes()).hexdigest(),
              "scope": "compiled entry templates under SysV callee ABI; not arbitrary-body verification",
              "checked": [], "failed": [], "unsupported": [], "mutations": []}
    mandatory = {"ExceptionStub6": 6, "ExceptionStub13": 13, "ExceptionStub14": 14}
    seen = set()
    with args.elf.open("rb") as stream:
        elf=ELFFile(stream)
        symbols={s.name:s["st_value"] for s in elf.get_section_by_name(".symtab").iter_symbols()}
        required={"SyscallCheckSignals", "SyscallEndBadReturn", "IrqSignalProbe", "LapicTimerHandlerInner",
                  "ReschedIpiHandlerInner", "ValidateIretFrame"}
        missing=required-symbols.keys()
        if missing:
            parser.error("missing required symbols: " + ", ".join(sorted(missing)))
        if "ExceptionStub128" in symbols:
            mandatory["ExceptionStub128"] = 128
        signal_check=symbols["SyscallCheckSignals"]
        irq_signal_probe=symbols["IrqSignalProbe"]
        targets={"timer":symbols["LapicTimerHandlerInner"], "resched":symbols["ReschedIpiHandlerInner"],
                 "validator":symbols["ValidateIretFrame"]}
    for name, data, ins in functions(args.elf):
        seen.add(name)
        if name == "Ia32RejectCstar":
            expected = bytes.fromhex("89 c9 48 c7 c0 da ff ff ff 0f 07")
            if data != expected:
                report["failed"].append({"function": name, "reason": "CSTAR touched stack or changed return contract"})
            else:
                report["checked"].append({"function": name, "checks": ["CSTAR-leaf-ENOSYS", "no-user-stack-access"]})
            continue
        if name=="BrookSyscallDispatcher":
            try:
                contract=syscall_fp_contract(ins,signal_check)
                report["syscall_signal_fp_contract"]=contract
                if args.mutations:
                    argument=next(x for x in ins if x.address==int(contract["argument_address"],16))
                    changed=bytearray(argument.bytes);changed[-1]^=8
                    for label,replacement in (("missing-FP-image-argument",b"\x90"*argument.size),
                                              ("wrong-FP-image-argument",bytes(changed))):
                        offset=argument.address-ins[0].address
                        mutated=data[:offset]+replacement+data[offset+argument.size:]
                        try:syscall_fp_contract(list(DECODER.disasm(mutated,ins[0].address)),signal_check)
                        except Invalid:report["mutations"].append({"function":name,"mutation":label,"rejected":True})
                        else:raise Invalid("signal FP argument mutation accepted")
            except Invalid as error:report["failed"].append({"function":name,"reason":str(error)})
            try:
                contract = syscall_bad_return_contract(ins, symbols["SyscallEndBadReturn"])
                report["syscall_bad_return_contract"] = contract
                if args.mutations:
                    branch = next(x for x in ins if x.address == int(contract["branch_address"], 16))
                    call = next(x for x in ins if x.address == int(contract["call_address"], 16))
                    wrong_call = bytearray(call.bytes)
                    wrong_call[-1] ^= 1
                    # "\xf4\xeb\xfd" is HLT; JMP back to it: the halt loop this replaced.
                    halt = b"\xf4\xeb\xfd" + b"\x90" * (call.size - 3)
                    for label, changed, replacement in (("missing-bad-return-branch", branch, b"\x90" * branch.size),
                                                        ("wrong-bad-return-target", call, bytes(wrong_call)),
                                                        ("bad-return-halts", call, halt)):
                        offset = changed.address - ins[0].address
                        mutated = data[:offset] + replacement + data[offset + changed.size:]
                        try:
                            syscall_bad_return_contract(list(DECODER.disasm(mutated, ins[0].address)),
                                                        symbols["SyscallEndBadReturn"])
                        except Invalid:
                            report["mutations"].append({"function": name, "mutation": label, "rejected": True})
                        else:
                            raise Invalid(f"bad return mutation accepted: {label}")
            except Invalid as error:
                report["failed"].append({"function": name, "reason": str(error)})
        vector = mandatory.get(name)
        profile = SPECIAL_ENTRIES.get(name, "irq")
        # Explicit family nomination: a damaged known wrapper must fail, rather
        # than silently reclassifying itself as unsupported when its prefix changes.
        if not nominated(name):
            report["unsupported"].append(name)
            continue
        try:
            result = audit(ins, vector, profile, irq_signal_probe, targets)
            if name == "ExceptionStub128" and int(result["call_target"], 16) != symbols.get("HandleIa32Int80"):
                raise Invalid("int80 dispatch target changed")
            if profile == "tlb":
                scalar_check = scalar_closure if args.unoptimized else scalar_leaf
                result["scalar_callee"] = scalar_check(args.elf, int(result["call_target"], 16))
            report["checked"].append({"function": name, **result})
            if args.mutations:
                report["mutations"].extend(mutation_checks(name, data, ins, vector, profile, irq_signal_probe, targets))
                if profile == "tlb":
                    for mutation in ("vector-clobber", "callee-call", "external-branch", "missing-return"):
                        try:
                            scalar_check(args.elf, int(result["call_target"], 16), mutation)
                        except Invalid:
                            report["mutations"].append({"function": result["scalar_callee"]["function"],
                                                        "mutation": mutation, "rejected": True})
                        else:
                            raise Invalid(f"scalar callee mutation accepted: {mutation}")
        except Invalid as error:
            report["failed"].append({"function": name, "reason": str(error)})
    try:
        checked, rejected = error_code_handlers(args.elf, args.mutations)
        report["checked"].extend(checked)
        report["mutations"].extend(rejected)
    except Invalid as error:
        report["failed"].append({"function": "error-code handlers", "reason": str(error)})
    if args.unoptimized and args.mutations:
        try:
            report["mutations"].extend(closure_controls())
        except Invalid as error:
            report["failed"].append({"function": "closure-controls", "reason": str(error)})
    for name in (mandatory.keys() | UNMODELED_ENTRIES | SPECIAL_ENTRIES.keys()) - seen:
        report["failed"].append({"function": name, "reason": "required entry symbol missing"})
    for family, count in (("SharedIrqStub", 4), ("KbdIrqHandler", 1), ("MouseIrqHandler", 1)):
        if sum(family in name and not name.endswith("Inner") for name in seen) != count:
            report["failed"].append({"function": family, "reason": "required handler family missing or changed"})
    report["pass"] = not report["failed"] and (not args.require_all or not report["unsupported"])
    rendered = json.dumps(report, indent=2) + "\n"
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(rendered)
    print(rendered, end="")
    return 0 if report["pass"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
