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
  blocks, one per imported function, each with its own `#fn` FACADE line),
  `Panic.rs`, `Allocator.rs`, `KernelLog.rs` (safe), `ForeignBoundary.rs`,
  `ForeignCallbacks.rs`, `ForeignStates.rs` (the sealed `unsafe impl`s).
- `brook_kernel::memory::RawMemoryAccess`: volatile/MMIO (`MmioRegion`), port
  I/O (`IoPortRange`), physical (`PhysicalMemoryRange`) and user copies. The
  capabilities are `!Send`/`!Sync`, owner-lifetime-bound and range-checked;
  mutation takes `&mut self`; raw device reads and writes are `unsafe fn`
  (a register write can program DMA); drivers use typed per-device register
  wrappers in `RawMemoryAccess/DeviceRegisters/`, whose unsafe constructor
  carries the DMA contract and whose safe methods expose only a reviewed
  register/value subset (M6).
- `brook_loader::runtime`.
- These central modules carry no `unsafe_code` lint; every site in them is
  registered, and `unsafe_op_in_unsafe_fn` and
  `clippy::undocumented_unsafe_blocks` are denied.
- `brook_kernel::exports`: `#![deny(unsafe_code)]`; each export item carries
  its own `#[allow(unsafe_code)]`, the only place that attribute is allowed.
- Every other module: `#![forbid(unsafe_code)]`.

**Names across the boundary**
- Exports: `brook_rust_<category>_<module>_<verb>`.
- C++ shims Rust calls: `brook_runtime_<verb>` in `src/kernel/src/rust_runtime.cpp`
  (no variadics; Rust never calls `KernelPanic` or `SerialPrintf` directly;
  the shim copies text into a bounded NUL-terminated buffer and uses `%s`,
  because the kernel formatter has no `%.*s`).
- Generated header types and constants are prefixed `BrookRust`
  (cbindgen `[export] prefix`).

**Exports** (`exports/<Module>Exports.rs`, plain items, no macro)
- Value export: `#[unsafe(no_mangle)] #[allow(unsafe_code)] pub extern "C" fn`,
  scalars and by-value `repr(C)` structs only. One registry entry.
- Pointer- or callback-bearing export: `pub unsafe extern "C" fn` with a
  `# Safety` section, a `// SAFETY:` paragraph and a
  `// FACADE: src/<area>/rust_facade/<Module>.h#<Function>` line above the
  attributes, and exactly one conversion block (same FACADE line) through
  `ForeignBoundary` / `ForeignCallbacks` (enforced by the policy check, #19,
  not by the lint). Three registry entries: attribute, item, block.
- Bodies stay small: convert, call the safe category function, map the result.
  A pointer-bearing export's item fingerprint covers its body, so any edit
  re-opens its votes. A value export's only site (the attribute) covers the
  signature, not the body; that body is safe code under ordinary review.

**Boundary types**
- `ForeignBytes` / `ForeignBytesMut`: pointer + explicit length, borrowed for
  one call. Null with length 0 is the empty slice; null with a length, and a
  length over `isize::MAX` or wrapping, are errors (checked); `is_absent()`
  keeps null distinct from empty. Assumed (facade contract): one allocation,
  every byte initialized (padding-free records only), no concurrent or
  callback or DMA mutation, no overlap between inputs and outputs.
- Typed arrays cross as bytes and are decoded safely field by field; decoding
  never yields a pointer.
- Inbound flags are `u8` (`!= 0`), never `bool`; returned `bool` is fine.
- Results return by value as `repr(C)` structs; the facade fills C++
  out-parameters.
- Callbacks: `Option<unsafe extern "C" fn(context: *mut c_void, ...) -> i32>`
  + opaque context; `CallbackContinue = 0`, `CallbackStop = 1`; one wrapper
  type per signature in `ForeignCallbacks.rs`, its lifetime bound to the
  export's local `ExportFrame`; category code takes closures; no re-entry and
  no mutation of lent buffers from inside a callback.
- Stateful classes: C++ owns an aligned byte block of `<Type>StateBytes` /
  `<Type>StateAlignment`, zeroed by a `constexpr` constructor (constant
  initialization kept, no Rust during static init), with copy and move
  deleted. The all-zero block is the valid empty state (sealed
  `unsafe trait ForeignStateType`). Rust owns the contents as a tagged
  `ForeignState<T>`: the tag is read raw first, published last on first
  mutable use, built from an explicit per-type literal and `LayoutRevision` (bumped on any
  incompatible change; offsets pinned by a test), never reset. The block crosses as
  `ForeignStateBlock` (or `ForeignStateView` for const methods), never as a
  byte slice; construction parameters (ARP timing) stay C++ members passed
  per call. The facade holds the
  serializing lock. Caller buffers (RouteReply) are lent per call, never
  stored.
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
