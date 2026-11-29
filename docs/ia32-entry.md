# IA-32 entry checkpoint

`BROOK_IA32_ENTRY=ON` enables the mixed-mode entry checkpoints from the IA-32
scope study. The default build keeps the previous descriptor map and
leaves the software interrupt gate disabled.

| Selector | Default | Checkpoint |
|---|---:|---:|
| Kernel CS | 0x08 | 0x08 |
| Kernel SS | 0x10 | 0x10 |
| Compatibility CS | unavailable | 0x23 |
| User data/SS | 0x23 | 0x2b |
| Native CS | 0x2b | 0x33 |
| STAR user base | 0x18 | 0x20 |
| BSP TSS | 0x30 | 0x38 |

Compatibility code and user data span the flat 32-bit range. All
user descriptors have their accessed bits set at construction. The opt-in
build uses CPU-local GDTs whose TLS slots are updated at context switch. Native `SYSCALL`, `SYSRET`,
process startup, fork, signal return, and interrupt returns share
the selector constants.

The DPL-3 `int 0x80` gate preserves the interrupted mode, registers
other than RAX, and x87/SSE/AVX state using the existing full exception
frame. It implements i386 syscall 20 (`getpid`) in the caller's PID
namespace and i386 syscalls 243/244 (`set_thread_area` and `get_thread_area`).
TLS uses Linux x86-64 GDT slots 12–14 with per-thread ownership. Fork inherits
the slots and a successful exec clears them. Unsupported numbers and calls
from processes with native seccomp filters return `ENOSYS`.

Asynchronous caught signals are deferred in compatibility mode. Terminal
signals can still stop the task, and recoverable faults use the ordinary VMM
path. SYSENTER is disabled and the AMD CSTAR target returns `ENOSYS` without
touching the user stack. The entry audit verifies the latter sequence.

For a synchronous `#UD` in CS32, a caught and unblocked SIGILL enters an
ELF64 handler with a native signal frame and the native FS/GS bases supplied
by initial TLS setup, native clone or `arch_prctl`. Returning through native
`rt_sigreturn` with CS 0x23 requires the original ucontext address, flat SS
0x2b, PC and SP in `[0x10000, 4 GiB)`, and unchanged interrupted TLS
descriptors. The kernel restores the interrupted selectors and bases.

The same bound ucontext can instead request CS 0x33 and flat SS 0x2b for a
native exception dispatcher. This path accepts the ordinary native user
address range for PC and SP and preserves the handler's live TLS selectors
and bases. Both paths require the native frame's reserved FS/GS fields to
stay zero, require FSGSBASE to be disabled at fault entry, and reuse the
existing FP-state and IRET validation.

Other unresolved compatibility faults remain fatal. The checkpoint keeps
one compatibility frame per thread. A nested native signal can return
without consuming it. A nonlocal exit leaves the record pending until exec
or the next eligible compatibility fault replaces it. Exact-address reuse
by an unrelated native signal before replacement is outside this checkpoint.
Nested compatibility frames and general mixed-mode contexts need further
work. ELF32 loading and the i386 signal ABI are separate milestones.

## Local checks

Inside `nix-shell`, build the checkpoint and boot the four-vCPU
offline KVM fixture.

```sh
cmake -S . -B build/compat -G Ninja -DCMAKE_BUILD_TYPE=Release -DBROOK_IA32_ENTRY=ON
cmake --build build/compat --target bootloader kernel
python3 scripts/audit_entry_state.py build/compat/kernel/BROOK.elf --mutations
python3 scripts/test_ia32_entry_qemu.py --build build/compat --output build/qemu-mixed
```

The guest checks the native control, `int 0x80` in both modes, unsupported
call results, seccomp refusal, deferred caught signals, SIGKILL, fatal
compatibility faults, TLS isolation, native SIGILL recovery back into CS32,
FP and TLS restoration, native64 dispatch with high user addresses and
handler-adjusted TLS, and malformed signal-frame refusal. Use `--native` with a default build to check that
native startup and signal return still work and the gate remains absent.
The host suite builds selector fixtures for both maps.
