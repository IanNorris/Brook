# Rust objects audit

`scripts/check_rust_objects.py` runs after every kernel link (POST_BUILD in
`src/kernel/CMakeLists.txt`, after the init-array and segment checks). It reads
`libbrook_kernel.a`, the linked `BROOK.elf` and the linker's `-Map` file
(`BROOK.map`), which names the object each input section came from. That is how
the audit tells Rust code apart from C++ in the final image. It takes about
1.5 s.

## Why each rule exists

| Rule | Why |
|------|-----|
| Every instruction of a Rust function on a scalar allowlist (`ScalarMnemonics`), every byte decoded; no soft-float calls in Brook crates | The kernel does not save FPU/vector state on kernel entry. A kernel FP instruction corrupts the user thread's registers. An allowlist instead of capstone's FPU/SSE groups, because some state instructions (`fnstsw ax`, `fxrstor`, `xrstor`) are in no group, and an unknown instruction must fail rather than pass. `x86_64-unknown-none` is soft-float, so an `f64` shows up as a call to `__adddf3` and the like, and the audit looks for those calls too. |
| Relocations from an allowlist (64, PC32, PC64, PLT32, GOTPCREL\*, 32S) | The kernel is linked at -2 GiB with `-mcmodel=kernel`. A 32-bit zero-extended (`R_X86_64_32`) or TLS relocation cannot be resolved there. |
| No `.init_array`/`.ctors`/`.tdata`/`.tbss`/`.got` | The kernel runs no constructors (also `check_kernel_init_array.py`) and has no thread-local storage. `.got` would mean code that is not a static link. |
| No `.eh_frame` from Brook crates, no Rust `.eh_frame` in `BROOK.elf` | See the decision below. |
| Globals: `brook_rust_*`, Rust-mangled, LLVM `anon.*`, the panic handler | The C++ side sees only the `brook_rust_` namespace (unsafe-policy section 2), so Rust cannot replace a kernel symbol by accident. A Rust-mangled name may end in `.llvm.<n>`: ThinLTO's suffix when it promotes a private function or static to a global so another codegen unit of the crate can call it (kernel-dev builds 16 units at opt-level 1; #116, control `test_thinlto_promoted_private_function_passes`). It is still the crate's own item and cannot collide with a C++ name; the suffix is accepted on Rust-mangled names only. |
| `brook_rust_test_*` only with `--test-hooks` | Test entry points must not ship in a normal kernel. CMake passes the flag when any `BROOK_*_TEST_HOOKS` option is on. |
| Imports: `brook_runtime_*`, `kmalloc`/`kfree`/`krealloc`, mem\* routines, listed intrinsics | The same unsafe-policy section 2 contract, enforced on the object. |
| compiler_builtins globals in `BROOK.elf` from `rust/policy/compiler-builtins-symbols.txt` | Integer and stack-probe helpers only. A new entry needs a reviewer. |
| Frame of every Rust function at most `RustFrameBudgetBytes` (4096); panic handler at most 1024 and reported | Kernel stacks are small (32 KiB boot and thread stacks, 4 KiB NMI IST). The frame is the deepest stack on any control-flow path, not a linear sum: an epilogue on one branch cannot hide an allocation on another. The walk follows fallthrough, both sides of each conditional jump and direct jumps. An indirect jump (jump table) is assumed to reach every block nothing falls into; paths that would pop past the return address are dropped as infeasible. Table edges are followed after all decoded edges (fallthrough, direct jumps). A table edge is dropped when it would enter an instruction that the decoded-only paths from the entry reach, at a depth those paths never use. That rests on an assumption, not a guarantee: a block is entered at one stack depth. It holds for ordinary compiled code, but blocks ending in a noreturn call can be shared between paths at different depths, so only table edges are ever dropped, and only against depths seen before the first table edge; depths found behind a table edge drop nothing (Fable N890: a nested switch otherwise under-sized 264 as 256; control `test_nested_jump_tables_fail_closed`) (#115: a direct `jmp` just before a shrink-wrapped prologue made the prologue a leader, and the table re-entered it at ever greater depths until the state cap; control `test_jump_table_does_not_reenter_a_shrink_wrapped_prologue`, the real `AmlReader::integer`). A block only a table reaches is still sized at the table's depth. Modelled stack writes: push/pop, `sub`/`add rsp, imm`, `lea rsp, [rsp±N]` or `[rbp-N]`, `and rsp, -2^k` (counted as 2^k-1, its worst case), `mov rsp, rbp`, `leave`, the inline probe loop (only the exact verified sequence `mov r11, rsp; sub r11, N; sub rsp, 0x1000; mov qword ptr [rsp], 0; cmp rsp, r11; jne` back to the step, N a whole number of pages: it counts N once and skips only that page step; an `r11` setup without the loop suppresses nothing), and `mov eax, N; call __rust_probestack; sub rsp, rax`. The last counts only when the call really goes to `__rust_probestack` (relocation in the archive, address in `BROOK.elf`). Any other write to rsp, a stack write no path reaches, a jump into an instruction or a stack that grows in a loop fails closed. `__rust_probestack` itself is exempt: it walks rsp down page by page and restores it. On today's archive every one of 1,307 functions is sized (largest 1480 bytes, in `core::num::flt2dec`). The panic handler is the v0-mangled `_RNvCs…_7___rustc17rust_begin_unwind`. |
| No direct call path to Rust from a handler on an interrupt stack: `ExceptionHandler2` and `PanicNmiHandlerAsm` (NMI, IST2), `ExceptionHandler8` (#DF, IST1), `ExceptionHandler18` (#MC, IST3) | Those handlers run on tiny or last-chance stacks while kernel state may be broken. `PanicNmiHandlerAsm` (smp.cpp) is the live NMI handler. `ExceptionHandler2` handles NMIs until SmpInit replaces it, and for good if SmpInit never does (see below). Functions are keyed by address range, never by name: the kernel has dozens of same-named static functions from different translation units. A direct target counts as Rust when the link map puts its address in a Rust input section. A direct call into no sized function fails, because the search cannot continue there. The search follows direct `call`/`jmp` only. A `switch` is not an indirect call: the first entry of its jump table must point into the function, which tells it from a tail call through a table of functions. The live NMI handler may make no indirect call at all; the #MC handler may make them only in the two functions that write through `ExcPutsRaw` and `ExcPutHex`, which are searched too. For `ExceptionHandler2` and `ExceptionHandler8` the audit only reports how many functions call through pointers, so those must not reach Rust that way either (review rule, documented limit). |

## The boot-time NMI stub

The other exception handlers may end the faulting process. That path sleeps,
closes the process's sockets and so reaches the Rust network code. It must not
run on the 4 KiB NMI stack, so `ExceptionHandler2` uses
`HandleException<false>`, which has no such path: every NMI it takes prints the
full dump and halts the machine. User code does not normally run while the stub
is live. It can if SmpInit never installs `PanicNmiHandlerAsm`: the ACPI tables
are unusable, or the AP trampoline is over 4 KiB.

## Decision: memory routine providers

`memcpy`, `memset`, `memmove`, `memcmp`, `bcmp` and `strlen` in `BROOK.elf`
must all come from `src/kernel/src/runtime.cpp` (the map's object basename must
be exactly `runtime.cpp.obj`; `flight_recorder_runtime.cpp.obj` is not it), or (for the last three) be
absent because nothing calls them. `runtime.cpp` now defines `extern "C"`
`memcmp`, `bcmp` and `strlen` next to the existing three. It does not include
`string.h`, whose `static inline` versions C++ keeps using.

Why not let compiler_builtins provide them: one provider means one behaviour,
and one place to fix or instrument. compiler_builtins' `mem` feature exports
weak versions; the kernel's strong definitions win at link time, and the audit
checks that they did. Rust slice comparison lowers to `memcmp`/`bcmp`, so
without these definitions the first Rust `==` on slices would quietly pull in
compiler_builtins code. A probe build confirmed the link resolves to
`runtime.cpp.obj`. The new functions contain no calls (`-fno-builtin` keeps
clang from turning the byte loops back into `memcmp`).

## Decision: allocated `.eh_frame`

Since task #27, `src/kernel/linker.ld` has `/DISCARD/ : { *(.eh_frame
.eh_frame_hdr) }`. The kernel has no unwinder (Rust is `panic = "abort"`,
backtraces walk frame pointers) and nothing reads unwind tables. The rule
covers every input because ld.lld ignores file patterns for `.eh_frame` in
`/DISCARD/`: archive-qualified rules and `EXCLUDE_FILE` were tested and do
nothing. Because the image can no longer show unwind tables, the audit
checks the inputs instead:

- **Brook crate objects in the archive** must have no `.eh_frame`. The kernel
  profile is `panic = "abort"` with `-C force-unwind-tables=no`; unwind tables
  appearing means those flags regressed. The one exception is rustc's
  `#[global_allocator]` shim object, which rustc emits without `nounwind`, so
  LLVM gives its two functions FDEs. It is recognised by content, not file
  name: its defined symbols must be exactly the two v0-mangled shim names
  (`_RNvCs<hash>_7___rustc26___rust_alloc_error_handler` and
  `..._7___rustc35___rust_no_alloc_shim_is_unstable_v2`), and it may contain
  no other function or object symbol, global or local.
- **Every other linked input** (C, C++, assembly objects and members of other
  archives, as named in the link map) must have no `.eh_frame`. C and C++ are
  built with `-fno-asynchronous-unwind-tables`; this check is what catches an
  object that is not, now that the discard hides it from
  `scripts/check_kernel_segments.py`.
- **In `BROOK.elf`**, any Rust input section in `.eh_frame` still fails, and
  `check_kernel_segments.py` still fails on any allocated `.eh_frame`: either
  means the discard rule is gone.

Prebuilt `core`, `alloc` and `compiler_builtins` objects carry `.eh_frame`
too. Before the discard, their FDEs pointed only at functions
`--gc-sections` removed, so nothing reached the image; with the discard that
is no longer observable in `BROOK.elf`, and the audit does not check those
prebuilt objects for unwind tables (they are not Brook crates). Their
unwind tables are harmless for the same reason as above.

## Controls

`src/tests/test_rust_objects_audit/` (ctest `rust_objects_audit`, label
`rust`, registered when the dev shell sets `BROOK_CARGO`) builds a fixture
crate once clean and once per Cargo feature, each adding one violation:

- an `f64` computation;
- an x87 instruction, plus byte-level controls for `fnstsw ax`, `fnstsw` and
  `fnstcw` to memory, `fxrstor`, `xrstor` (and their 64-bit forms), SSE and
  undecodable bytes;
- a thread-local `.tbss` section (`#[thread_local]` is nightly-only, so the
  section is written directly);
- unwind tables (`-C force-unwind-tables=yes`), alone and next to an
  allocator-shim stand-in (whose own `.eh_frame` is accepted);
- an allocator-shim stand-in next to clean crate code (passes: the shim is
  noted). The stand-in is a C object with the two shim symbols and unwind
  tables, added to the archive under a Brook crate member name: the fixture
  crate cannot define a `#[global_allocator]`, because `GlobalAlloc` needs
  `unsafe` and the test-crate policy forbids it. The real shim is audited on
  every kernel link;
- a stand-in kernel linking a C object built with
  `-fasynchronous-unwind-tables` (fails; the clean stand-in kernel passes);
- an export not named `brook_rust_*`;
- a `brook_rust_test_*` export without `--test-hooks`;
- a 16 KiB stack frame, a 2 KiB panic handler frame, and byte-level frame
  controls (split allocations, `lea` and `and` allocations, an allocation after
  an early-return branch, the probe loop, `__rust_probestack` versus an
  ordinary call after `mov eax, N`, a jump-table block, a small decimal branch
  target, a jump into an instruction, an unmodelled or unsized rsp write, an `r11` setup with no loop, a loop
  without the `r11` compare, a non-mask `and rsp`);
- an `R_X86_64_32` relocation.

A stand-in kernel linked from small C files covers a wrong `memcpy` provider,
a provider named `flight_recorder_runtime.cpp.obj`, an NMI handler that calls
Rust, and an NMI path through one of two same-named static functions from
different files, where only that one calls Rust. For each other handler, and for
a #MC callback, one kernel has only that handler reaching Rust, so the control
fails if its root is removed. Others make the live NMI handler call through a
pointer, tail-call through a table of functions, call an assembly routine without a size, or go missing. The test asserts
the clean case passes and every control fails with its own message.
A missing handler fails, except that a test-hook kernel without SmpInit may lack
the live NMI handler: the Rust panic hook never returns, so the linker drops
the rest of boot. `IstHandlerTableTest` reads the IDT code in `src/kernel/src` and fails unless the
audit's table names exactly the handlers installed on IST vectors.
