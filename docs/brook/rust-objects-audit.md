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
| No x87/SSE/AVX/MMX instructions, no soft-float calls in Brook crates | The kernel does not save FPU/vector state on kernel entry. A kernel FP instruction corrupts the user thread's registers. `x86_64-unknown-none` is soft-float, so an `f64` shows up as a call to `__adddf3` and the like, and the audit looks for those calls too. |
| Relocations from an allowlist (64, PC32, PC64, PLT32, GOTPCREL\*, 32S) | The kernel is linked at -2 GiB with `-mcmodel=kernel`. A 32-bit zero-extended (`R_X86_64_32`) or TLS relocation cannot be resolved there. |
| No `.init_array`/`.ctors`/`.tdata`/`.tbss`/`.got` | The kernel runs no constructors (also `check_kernel_init_array.py`) and has no thread-local storage. `.got` would mean code that is not a static link. |
| No `.eh_frame` from Brook crates, no Rust `.eh_frame` in `BROOK.elf` | See the decision below. |
| Globals: `brook_rust_*`, Rust-mangled, LLVM `anon.*`, the panic handler | The C++ side sees only the `brook_rust_` namespace (unsafe-policy section 2), so Rust cannot replace a kernel symbol by accident. |
| `brook_rust_test_*` only with `--test-hooks` | Test entry points must not ship in a normal kernel. CMake passes the flag when any `BROOK_*_TEST_HOOKS` option is on. |
| Imports: `brook_runtime_*`, `kmalloc`/`kfree`/`krealloc`, mem\* routines, listed intrinsics | The same unsafe-policy section 2 contract, enforced on the object. |
| compiler_builtins globals in `BROOK.elf` from `rust/policy/compiler-builtins-symbols.txt` | Integer and stack-probe helpers only. A new entry needs a reviewer. |
| Frame of every Rust function at most `RustFrameBudgetBytes` (4096); panic handler at most 1024 and reported | Kernel stacks are small (32 KiB boot and thread stacks, 4 KiB NMI IST). The frame is read from the prologue: pushes plus `sub rsp`, the inline probe loop's `sub r11`, or `mov eax, N; call __rust_probestack`. |
| No direct call path from `ExceptionHandler2` (NMI, IST2) or `ExceptionHandler8` (#DF, IST1) to Rust | Those handlers run on tiny or last-chance stacks while kernel state may be broken. The search follows direct `call`/`jmp` only. An indirect call through a function pointer is not followed, so handlers must not reach Rust that way either (review rule). |

## Decision: memory routine providers

`memcpy`, `memset`, `memmove`, `memcmp`, `bcmp` and `strlen` in `BROOK.elf`
must all come from `src/kernel/src/runtime.cpp`, or (for the last three) be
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

No `/DISCARD/` rule for `.eh_frame` in `src/kernel/linker.ld`. The audit fails
instead:

- **in the archive**, when a Brook crate object has `.eh_frame`. The kernel
  profile is `panic = "abort"` with `-C force-unwind-tables=no`. Unwind tables
  appearing means those flags regressed, and a discard rule would hide that.
- **in `BROOK.elf`**, when any Rust input section lands in `.eh_frame`.

Today there are zero `.eh_frame` bytes from Rust in the kernel. Prebuilt
`core` and `compiler_builtins` objects do carry `.eh_frame`, but their FDEs
point only at functions that `--gc-sections` removes, so nothing survives.
If a prebuilt object's FDE does survive one day, adding a reviewed
`/DISCARD/ : { *(.eh_frame) }` is safe: the kernel has no unwinder, and no
code reads unwind tables. That change goes with an update to this section.

## Controls

`src/tests/test_rust_objects_audit/` (ctest `rust_objects_audit`, label
`rust`, registered when the dev shell sets `BROOK_CARGO`) builds a fixture
crate once clean and once per Cargo feature, each adding one violation:

- an `f64` computation;
- an x87 instruction;
- a thread-local `.tbss` section (`#[thread_local]` is nightly-only, so the
  section is written directly);
- unwind tables (`-C force-unwind-tables=yes`);
- an export not named `brook_rust_*`;
- a `brook_rust_test_*` export without `--test-hooks`;
- a 16 KiB stack frame;
- an `R_X86_64_32` relocation.

A stand-in kernel linked from small C files covers a wrong `memcpy` provider
and an NMI handler that calls Rust. The test asserts the clean case passes and
every control fails with its own message.
