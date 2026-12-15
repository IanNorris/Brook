# Brook Rust workspace

Crates: `shared` (brook_shared, no_std, no unsafe), `kernel` (brook_kernel, staticlib plus rlib) and `loader` (brook_loader, empty until the UEFI skeleton).

Build inside `nix-shell`, offline and locked:

    cd rust
    cargo build --offline --locked -p brook_kernel --target x86_64-unknown-none --profile kernel-release
    cargo test --workspace --offline --locked
    cargo fmt --check

Conventions: no external dependencies; TitleCase module files need `#[allow(non_snake_case)]` on their `mod` line; category directories are created by the first task that uses them (see the taxonomy task).

## Unsafe and FFI

Full policy, API and worked examples: [docs/brook/unsafe-policy.md](../docs/brook/unsafe-policy.md).

**Where unsafe may live**
- `brook_kernel::runtime`: `KernelImports.rs` (the only `unsafe extern "C"`
  blocks), `Panic.rs`, `Allocator.rs`, `KernelLog.rs` (safe),
  `ForeignBoundary.rs`, `ForeignCallbacks.rs`.
- `brook_kernel::memory::RawMemoryAccess`: volatile/MMIO (`MmioRegion`), port
  I/O (`IoPortRange`), physical and user copies.
- `brook_loader::runtime`.
- `brook_kernel::exports`: `#![deny(unsafe_code)]`; each export item carries
  its own `#[allow(unsafe_code)]`, the only place that attribute is allowed.
- Every other module: `#![forbid(unsafe_code)]`.

**Names across the boundary**
- Exports: `brook_rust_<category>_<module>_<verb>`.
- C++ shims Rust calls: `brook_runtime_<verb>` in `src/kernel/src/rust_runtime.cpp`
  (no variadics; Rust never calls `KernelPanic` or `SerialPrintf` directly).
- Generated header types and constants are prefixed `BrookRust`
  (cbindgen `[export] prefix`).

**Exports** (`exports/<Module>Exports.rs`, plain items, no macro)
- Value export: `#[unsafe(no_mangle)] #[allow(unsafe_code)] pub extern "C" fn`,
  scalars and by-value `repr(C)` structs only. One registry entry.
- Pointer- or callback-bearing export: `pub unsafe extern "C" fn` with a
  `# Safety` section, a `// SAFETY:` paragraph and a
  `// FACADE: src/<area>/rust_facade/<Module>.h#<Function>` line above the
  attributes, and exactly one conversion block (same FACADE line) through
  `ForeignBoundary` / `ForeignCallbacks`. Three registry entries: attribute,
  item, block.
- Bodies stay small: convert, call the safe category function, map the result.
  Any edit to an export body re-opens its votes.

**Boundary types**
- `ForeignBytes` / `ForeignBytesMut`: pointer + explicit length, borrowed for
  one call. Null with length 0 is the empty slice; null with a length is an
  error (checked); `is_absent()` keeps null distinct from empty.
- Typed arrays cross as bytes and are decoded safely field by field.
- Results return by value as `repr(C)` structs; the facade fills C++
  out-parameters.
- Callbacks: `Option<unsafe extern "C" fn(context: *mut c_void, ...) -> i32>`
  + opaque context; `CallbackContinue = 0`, `CallbackStop = 1`; one wrapper
  type per signature in `ForeignCallbacks.rs`; category code takes closures.
- Stateful classes: C++ owns a zeroed, aligned byte block of
  `<Type>StateBytes` / `<Type>StateAlignment`; Rust owns its contents as a
  tagged `ForeignState<T>` (`initialize_state`, `exclusive_state`,
  `shared_state`). The facade holds the serializing lock.
- No floats in FFI. Enums as `u32` with explicit values, decoded by
  `TryFrom`. Unit types are `repr(transparent)`. Mirrored layouts are size-
  and offset-asserted on both sides.

**Registry** (portdb `unsafe ...`)
- One entry per site, staged at proposal with
  `portdb unsafe add ... --fingerprint auto --root <worktree>`.
- Approved only by one astra and one fable vote on the current fingerprint,
  neither the proposer. Any change to the site, its comment or its facade's
  C++ needs `unsafe revise` and two new votes.
- When unsafe moves into a central function: register the central site, make
  the call site safe, then `unsafe retire ID -r "moved into ..."` in the same
  branch.

**Context rules**
- No Rust reachable from the NMI or #DF handlers.
- Panic handler: `PanicMessageBytes` = 512 stack buffer, no allocation, no
  unwinding.
- Never allocate in an ISR, NMI or #DF context; use `try_reserve` on syscall
  and driver paths. `GlobalAlloc` alignment above 64 returns null.
