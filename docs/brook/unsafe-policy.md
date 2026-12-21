# Brook Rust: unsafe and FFI boundary policy

Status: design (task #10, m0-design-unsafe). Binding once approved by one
astra and one fable agent. Rules come from CODE-RULES.md section 1 and
PLAN.md sections 1.3, 1.6 and 2.1. This page says **where** `unsafe` may live,
**what shape** it takes, and **how** each site is registered and reviewed.

Contents:
1. Where unsafe may live
2. Naming across the boundary
3. `runtime/`: panic, allocator, kernel log, imports
4. `runtime/ForeignBoundary.rs`: pointers in, slices out
5. Exports: value and pointer-bearing
6. Callbacks
7. Stateful C++ classes: state-block and value-state facades
8. `memory/RawMemoryAccess.rs` (skeleton API)
9. The SAFETY comment template
10. Registry, fingerprints, votes and retirement
11. Stack and context rules
12. Worked examples

## 1. Where unsafe may live

| Place | What is allowed | Lint on the file |
|---|---|---|
| `brook_kernel::runtime` | imports from C++, panic handler, `GlobalAlloc`, `ForeignBoundary`, `ForeignCallbacks`, `ForeignStates` | no `unsafe_code` lint (unsafe permitted); every site registered; `unsafe_op_in_unsafe_fn` and `undocumented_unsafe_blocks` deny |
| `brook_kernel::memory::RawMemoryAccess` | volatile, MMIO, port I/O, physical and user copies | same as runtime |
| `brook_loader::runtime` | the loader's equivalents (M1 BROOKINV.efi only, M3 shipping) | same as runtime |
| `brook_kernel::exports` | one `#[unsafe(no_mangle)]` per export; for pointer-bearing exports also `unsafe extern "C" fn` and **one** conversion block | `#![deny(unsafe_code)]`, per-item `#[allow(unsafe_code)]` |
| everything else | nothing | `#![forbid(unsafe_code)]` |

`#[allow(unsafe_code)]` appears **only** directly on an export item in
`exports/` (PLAN 1.3, #19); the central modules need no allow because they
carry no `unsafe_code` lint at all, and the policy check confines them to
their listed paths.

Why: the goal (CODE-RULES 1) is that once `memory/` is ported only a small set
of central functions contain `unsafe`. Category code (`file_systems/`,
`storage/`, `networking/`, ...) is pure safe Rust that takes slices, closures
and strong unit types, so it is host-testable without any FFI.

Crate-wide lints (enforced by m0-policy, #19):
`unsafe_op_in_unsafe_fn = "deny"`, `clippy::undocumented_unsafe_blocks`,
`clippy::missing_safety_doc`, plus the panic and stack lints in PLAN.md 1.6.
`unsafe_op_in_unsafe_fn` matters: in an `unsafe fn` every unsafe operation
still needs its own block and its own SAFETY argument.

## 2. Naming across the boundary

- **Exports (Rust, called by C++):** `brook_rust_<category>_<module>_<verb>`,
  all snake_case, category from the DB taxonomy (task #9). Example:
  `brook_rust_storage_trim_visit_common_free_runs`.
- **Imports (C++ shims, called by Rust):** `brook_runtime_<verb>` in
  `src/kernel/src/rust_runtime.cpp`, `extern "C"`, no variadics, no C++ types.
  Rust never calls a C++ variadic (`KernelPanic`, `SerialPrintf`) directly:
  the shim does. `KernelPanic`'s formatter (panic.cpp, kprintf.cpp) has no
  `%.*s`, so each shim copies the `(pointer, length)` text into a bounded,
  NUL-terminated scratch buffer of named size (truncating) and passes it with
  `"%s"`. (Task #24's description says `%.*s`; this supersedes it.)
  `kmalloc`, `kfree` and `krealloc` are already `extern "C"` and are imported
  as they are.
- **Types and constants in the generated header:** cbindgen
  (`rust/kernel/cbindgen.toml`, task #22) uses `[export] prefix = "BrookRust"`,
  so the C side sees `BrookRustForeignBytes`, `BrookRustCallbackContinue` and
  never pollutes the global namespace with bare TitleCase names. Rust code
  keeps the unprefixed names.
- The objects audit (m0-objects-audit) allows Rust to define only
  `brook_rust_*` (plus allowlisted compiler_builtins) and to reference only
  `brook_runtime_*`, `kmalloc`, `kfree`, `krealloc` and the decided mem\*
  providers.

## 3. `runtime/`: panic, allocator, kernel log, imports

Files (TitleCase, `#[allow(non_snake_case)]` on each `mod` line):

- `runtime/KernelImports.rs`: the `unsafe extern "C"` blocks for the
  `brook_runtime_*` shims (the heap imports live in `runtime/Allocator.rs`,
  their only user), **one block per imported function**, each with a `// FACADE: <file>#<function>`
  line naming that one C++ definition, and each wrapped by a safe Rust
  function in the same file. One function per block keeps each fingerprint
  local: adding a shim adds an entry instead of re-opening the votes on every
  existing import (a whole-file FACADE reference would). Example:

  ```rust
  // SAFETY: this declaration matches the definition in rust_runtime.cpp
  // (reviewed: the FACADE line hashes that definition, so a changed C++
  // signature re-opens the vote; a host round-trip test checks argument
  // values, since a link alone cannot prove a signature); it reads `length`
  // bytes at `text` and does not retain the pointer.
  // FACADE: src/kernel/src/rust_runtime.cpp#brook_runtime_log
  unsafe extern "C" {
      fn brook_runtime_log(text: *const u8, length: usize);
  }

  // SAFETY: as above; never returns, so no borrow outlives the call.
  // FACADE: src/kernel/src/rust_runtime.cpp#brook_runtime_panic
  unsafe extern "C" {
      fn brook_runtime_panic(message: *const u8, message_length: usize,
                             file: *const u8, file_length: usize, line: u32) -> !;
  }
  ```

  The safe wrappers (`log_bytes(&[u8])`, `panic_with(&[u8], &str, u32)`) each
  contain one SAFETY-commented block passing a slice's pointer and length.
- `runtime/KernelLog.rs`: a `core::fmt::Write` sink over a stack buffer of
  `KernelLogLineBytes` (256) that flushes through `log_bytes`; a `klog!` macro
  formats into it. Safe code; no allocation.
- `runtime/Panic.rs` (`cfg(target_os = "none")` only): `#[panic_handler]`
  formats the message into `PanicMessageBytes` (512, at most 1 KiB by rule)
  and calls `panic_with`. It never allocates and never unwinds (panic=abort).
  On the host, `std`'s handler is used.
- `runtime/Allocator.rs` (the `GlobalAlloc` part `cfg(target_os = "none")`
  only): the one allocator boundary module. It declares `kmalloc`, `kfree`
  and `krealloc` (FACADE `heap.h`; `kmalloc` as `safe fn`, since it takes no
  pointer and accepts every size) and has one `unsafe impl GlobalAlloc`
  calling them directly.
  `KernelHeapAlignment = 64` (heap.h). A layout with a larger alignment
  returns null rather than over-allocating, because the C++ heap has no
  aligned entry point and silently mis-aligned memory is worse than a clean
  allocation failure. `realloc` with alignment above 64 returns null too.
  Callers use `try_reserve` and handle failure; nothing on a syscall or driver
  path uses infallible allocation.
- `runtime/ForeignBoundary.rs` and `runtime/ForeignCallbacks.rs`: sections 4
  and 6.

Never allocate in an ISR, NMI or #DF context. The heap lock is `IrqSpinLock
g_heapLock` (heap.cpp:156), so the reason is not an IRQ deadlock: heap growth
calls `PmmAllocPage` and `VmmTryMapPage` (heap.cpp:417-420), whose cost and
lock order are unbounded for an interrupt, and an NMI can arrive while
`g_heapLock` is held.

Locks (`SpinLock<T>`, `IrqSpinLock<T>`, `KMutex`, the `IrqsOff` token) are
designed in m1-design-sync (#39); until then Rust takes no C++ lock itself,
and stateful exports require the facade to hold the lock (section 7).

## 4. `runtime/ForeignBoundary.rs`: pointers in, slices out

Every pointer that crosses into Rust carries an explicit length. Rust never
infers a length from another argument (a bitmap of `blocks` bits arrives as
`ForeignBytes` of `ceil(blocks / 8)` bytes, and Rust checks that it is long
enough).

```rust
/// Read-only bytes lent by C++ for the duration of one call.
#[repr(C)]
pub struct ForeignBytes { pointer: *const u8, length: usize }

/// Writable bytes lent by C++ for the duration of one call.
#[repr(C)]
pub struct ForeignBytesMut { pointer: *mut u8, length: usize }

pub enum ForeignBoundaryError {
    NullWithLength,      // pointer null but length non-zero
    LengthTooLarge,      // length above isize::MAX
    Overlapping,         // an output shares bytes with an input
    Misaligned,          // state block not aligned for its type
    TooShort,            // state block smaller than its type
    StateNotInitialized, // state tag missing or for another type
    MissingCallback,     // callback function pointer is null
}

impl ForeignBytes {
    /// True when C++ passed no buffer at all, as opposed to an empty one.
    pub fn is_absent(&self) -> bool;            // safe: only compares the pointer
}

impl ForeignBoundary {
    /// # Safety
    /// If `bytes.pointer` is non-null it is valid for reads of
    /// `bytes.length` bytes, and nothing writes them until the returned
    /// borrow ends.
    pub unsafe fn readable_bytes<'call>(bytes: &'call ForeignBytes)
        -> Result<&'call [u8], ForeignBoundaryError>;

    /// # Safety
    /// If non-null, valid for reads and writes of `length` bytes, and no other
    /// reference (Rust or C++) touches them until the borrow ends.
    pub unsafe fn writable_bytes<'call>(bytes: &'call mut ForeignBytesMut)
        -> Result<&'call mut [u8], ForeignBoundaryError>;

    /// # Safety
    /// If non-null, one live allocation valid for writes of `length` bytes,
    /// and nothing else reads or writes them until the borrow ends. The
    /// bytes need not be initialized.
    pub unsafe fn output_bytes<'call>(bytes: &'call mut ForeignBytesMut)
        -> Result<&'call mut [MaybeUninit<u8>], ForeignBoundaryError>;

    /// Safe: compares the two address ranges only (Overlapping).
    pub fn disjoint(input: &ForeignBytes, output: &ForeignBytesMut)
        -> Result<(), ForeignBoundaryError>;
    pub fn disjoint_mut(first: &ForeignBytesMut, second: &ForeignBytesMut)
        -> Result<(), ForeignBoundaryError>;

    /// Section 7. # Safety: the block is the facade's own state storage for
    /// this T (zero-initialized by its constexpr constructor or written only
    /// by Rust since), exclusively borrowed for the call (shared_state: not
    /// written during the call).
    pub unsafe fn exclusive_state<'call, T: ForeignStateType>(storage: &'call mut ForeignStateBlock)
        -> Result<&'call mut T, ForeignBoundaryError>;
    pub unsafe fn shared_state<'call, T: ForeignStateType>(storage: &'call ForeignStateView)
        -> Result<&'call T, ForeignBoundaryError>;
}

/// A zero-sized value created at the top of each pointer-bearing export.
/// Borrowing it bounds every converted reference and callback to the
/// export's own stack frame (section 6).
pub struct ExportFrame { not_send: PhantomData<*mut ()> }
```

Rules:
- **Checked, not assumed:** "null only with length 0" is a check that returns
  `NullWithLength`, never an assumption. Null with length 0 yields an empty
  slice (`&[]`, because `slice::from_raw_parts` needs a non-null pointer even
  for length 0). `is_absent()` keeps null distinct from empty, so a port can
  reproduce a C++ `if (!ptr) return false;` exactly.
- **Checked too:** `length <= isize::MAX` and `pointer + length` does not
  wrap (`LengthTooLarge`).
- **Output-only or read-modify-write.** A buffer the export only writes is
  converted with `output_bytes`: a `&mut [MaybeUninit<u8>]`, which is sound
  over uninitialized memory because `MaybeUninit<u8>` has no validity
  invariant, and which safe code can write (`MaybeUninit::write`) but never
  read. C++ callers may therefore lend uninitialized stack or heap buffers.
  `writable_bytes` (a `&mut [u8]`) is only for buffers the export also
  reads; their facade states that every byte is initialized. Code that
  writes through `output_bytes` never reads its output back: a checksum over
  written bytes is computed from the sources, over exactly the bytes the C++
  covered, zero fill included (#104, `LastLogEncode`).
- **Overlap is checked where it can be:** before converting any ranges, an
  export calls `ForeignBoundary::disjoint` on each input/output pair and
  `ForeignBoundary::disjoint_mut` on each pair of exclusive buffers, returning
  any refusal. These checks compare addresses only. The facade's exclusivity
  contract still covers access from another CPU, a callback or DMA.
- **What is assumed** (and stated by the facade):
  - the range lies in **one allocation** and is valid for the length;
  - every byte of a `ForeignBytes` or `writable_bytes` range is
    **initialized**, padding included: only padding-free
    records cross as bytes (the facade `static_assert`s
    `std::has_unique_object_representations_v<Record>`), and a padded C++
    array is first serialized by the facade into initialized records;
  - for `ForeignBytes`, nothing writes the bytes while Rust borrows them, not
    a callback, another CPU or DMA; for `ForeignBytesMut`, nothing else reads
    or writes them;
  - inputs and outputs of one call do not overlap (a write-only output is
    its own `ForeignBytesMut`, never an alias of an input; `disjoint`
    checks the ranges, the facade vouches for everything else);
  - the borrow does not outlive the export call (the `'call` lifetime is tied
    to the by-value argument on the export's stack, so it cannot).
- **Typed arrays** (`TrimRange[]`, `iovec[]`, on-disk records) cross as
  `ForeignBytes` and are decoded safely field by field
  (`u64::from_ne_bytes`, or `from_le_bytes` for on-disk formats). There is no
  `slice::from_raw_parts::<TrimRange>`: decoding avoids alignment and
  bit-validity hazards (a C++ `bool` or enum field) and needs no `unsafe
  impl` per record type. Decoding never produces a pointer: a pointer value
  found in bytes is not dereferenceable (it carries no provenance), so
  pointers only ever arrive as their own typed parameters. If decoding is ever a measured bottleneck, a typed
  view gets its own design task (CODE-RULES 9).
- **Out-parameters:** results come back **by value** as a `repr(C)` struct
  (`Ext2ExtendedTimeDecodeResult { decoded: bool, time: Ext2ExtendedTime }`),
  and the facade unpacks it into the C++ reference or pointer. Only caller
  buffers (DMA scratch, copy destinations) travel as `ForeignBytesMut`.
- No floats in any FFI type (PLAN 1.2). Enums cross as `u32` with explicit
  values and are decoded with `TryFrom` (an unknown value is an error, never
  a transmute). Unit types are `repr(transparent)` and appear in the header as
  integer typedefs.
- **Inbound flags are `u8`, never `bool`.** A C++ `bool` that is
  uninitialised or came through `memcpy` or a union can hold 2..255, which is
  instant undefined behaviour in a Rust `bool` parameter, even in a safe
  value export. Export parameters and inbound `repr(C)` struct fields use
  `u8`, decoded as `flag != 0`; the facade passes `create ? 1 : 0`. Returned
  `bool` is fine (Rust always produces 0 or 1).
- Mirrors of a C++ or on-disk layout get `const _: () = assert!(size_of ...)`
  in Rust and `static_assert(sizeof ...)` in the facade, against the same
  constants. The side that allocates frees.

## 5. Exports

All exports live in `exports/<Module>Exports.rs`, one file per ported module,
as explicit items (no macro: cbindgen only sees macro output through nightly
`parse.expand`). An export body is **small**: convert, call the category
function, map the result. Logic lives in the category module, where it is
safe and unit-tested, and where editing it does not invalidate any unsafe
fingerprint.

### 5.1 Value export

Scalars and by-value `repr(C)` structs only. Rust types are built safely from
the validated inputs. The only unsafe is the `#[unsafe(no_mangle)]`
attribute: **one** registry entry. No `// FACADE:` line is needed (there is no
caller contract), though the module still has a facade header for its C++
callers.

### 5.2 Pointer- or callback-bearing export

- `pub unsafe extern "C" fn` with a `/// # Safety` doc section stating the
  caller contract.
- One comment block above the attributes: the `# Safety` doc, a
  `// SAFETY:` paragraph, and `// FACADE: src/<area>/rust_facade/<Module>.h#<Function>`
  naming the C++ function that upholds the contract. Further `// FACADE:`
  lines, after it, name facade helpers that function relies on for the
  contract, so their text is fingerprinted too: a C-string export also names
  `src/kernel/src/rust_facade/ForeignText.h#LendNulTerminatedText`, the
  bounded measurement that sets the length (#103).
- Exactly **one** conversion block in the body, converting every pointer and
  callback through `ForeignBoundary` / `ForeignCallbacks`, with its own
  SAFETY comment and the same `// FACADE:` lines. The per-item
  `#[allow(unsafe_code)]` would let the compiler accept any number of unsafe
  blocks, so "exactly one, and only conversions" is enforced by the m0-policy
  check (`scripts/check_rust_policy.py`, #19), not by the lint.
- Registry: **three** sites, so three entries, reviewed together: the
  attribute (its fingerprint covers the attribute and the signature only),
  the `unsafe extern "C" fn` item (covers the whole body) and the conversion
  block. That is what portdb's site parser
  finds (section 10); the comment block above the attributes is the SAFETY
  section of both the attribute and the item, because attribute lines are
  skipped when collecting it.
- The facade header `src/<area>/rust_facade/<Module>.h` keeps the original
  C++ signature as a one-line-per-step inline forward: it establishes each
  precondition (null with length 0, the bitmap length, the held lock), builds
  the `BrookRustForeignBytes`, and calls the export. Its text is part of the
  fingerprint, so removing a check from it invalidates the votes.

## 6. Callbacks

Task #123 requires a new design ruling before activating the callback ABI.
The #51 ARP facade uses a bounded per-entry step that returns a by-value view;
its C++ callable runs under the caller's lock after the Rust borrow ends.
The following ABI remains the design for a future approved callback port.

For the C++ templates that take a callable (`TrimVisitPayloads<Submit>`,
`TrimVisitCommonFreeRuns<Emit>`, `BrkvolExt2Format<Write>`,
`Ext2TrimScanClean<Read, Emit>`, `ArpNeighborTable::ForEach<F>`):

- **ABI:** `Option<unsafe extern "C" fn(context: *mut c_void, ...) -> i32>`
  plus an opaque `context: *mut c_void`, as two export parameters. The `i32`
  is a named status: `CallbackContinue = 0`, `CallbackStop = 1`; any other
  value is treated as `CallbackStop`.
- **Rust side:** `runtime/ForeignCallbacks.rs` defines one type per callback
  signature (`TrimSubmitCallback`, `TrimEmitCallback`, ...):

  ```rust
  pub struct TrimEmitCallback<'call> {
      function: TrimEmitFunction,      // non-null, checked at construction
      context: *mut c_void,            // opaque; Rust never dereferences it
      lifetime: PhantomData<&'call mut ()>,
  }
  impl<'call> TrimEmitCallback<'call> {
      /// # Safety
      /// `function` may be called with `context` any number of times until
      /// the export returns, from this thread, with no lock held by Rust.
      pub unsafe fn from_foreign(function: Option<TrimEmitFunction>, context: *mut c_void,
                                 frame: &'call ExportFrame) -> Result<Self, ForeignBoundaryError>;
      /// Safe: the contract was established at construction.
      pub fn invoke(&mut self, start: Ext2BlockNumber, length: BlockCount) -> CallbackOutcome;
  }
  ```

  The lifetime is not free: it is the borrow of the export's local
  `ExportFrame`, so the compiler rejects any attempt to keep the callback
  past the export's return (in state, in a static). The type is neither
  `Clone` nor `Send`. The unsafe contract covers what the type cannot (the
  context really is the trampoline's callable). `invoke` holds the one
  unsafe block per signature.
- **Category code** never sees the callback type: it takes
  `impl FnMut(Ext2BlockNumber, BlockCount) -> CallbackOutcome`, and the export
  passes `|start, length| emit.invoke(start, length)`. Host tests pass plain
  closures.
- **C++ side (facade):** a captureless lambda trampoline casts `context` back
  to the C++ callable and maps its `bool` to the status. The lambda converts
  to a plain function pointer; on x86-64 SysV C and C++ function pointers
  share the calling convention.
- **No unwinding** either way: Rust is panic=abort and the kernel C++ is
  built without exceptions.
- **Re-entrancy and live borrows:** while a callback runs, Rust still holds
  the call's borrows. The callable must not re-enter the same export or any
  export on the same state block, and must not write any buffer lent to the
  call (or read a `ForeignBytesMut` one). This is part of every
  callback-bearing facade's contract.

## 7. Stateful C++ classes: state-block and value-state facades

### State-block facade

For ArpNeighborTable and other stateful modules using a state block:

- **C++ owns the storage, Rust owns the contents.** The facade class keeps
  its public C++ surface and holds an aligned byte block, zeroed by a
  **`constexpr`** constructor:

  ```cpp
  constexpr ArpNeighborTable() = default;
  ArpNeighborTable(const ArpNeighborTable&) = delete;
  ArpNeighborTable& operator=(const ArpNeighborTable&) = delete;
  ...
  alignas(BrookRustArpStateAlignment)
  unsigned char state_[BrookRustArpStateBytes] {};
  ```

  `StateBytes` and `StateAlignment` are Rust `pub const`s emitted by cbindgen.
  Rust asserts `size_of::<ForeignState<T>>() == StateBytes` and the alignment
  at compile time. C++ never reads or writes the bytes after construction.
- **The all-zero block is the valid empty state** (Fable N100 item 1, Astra
  N104 item 1). This is the "lazy, under the lock" option: the
  initialization is the zeroed BSS itself, and the first mutable access
  under the caller's lock publishes the tag. Why: `g_arpTable` (net.cpp:200) is
  `[[clang::require_constant_initialization]]` with a constexpr constructor,
  so the facade constructor cannot call Rust (it would stop being constant
  initialization, or become a dynamic initializer running Rust before
  HeapInit, against section 11). And an explicit or lazy `T::new()` would
  build the value on the stack first: the ARP table holds 16 frame slots of
  ETH_FRAME_MAX, far over the 1 KiB stack rule. So every state type is
  designed so that all-zero bytes mean "empty" (integers and indices zero,
  `bool` false, every enum with an explicit zero variant such as `Free`,
  `Option<NonZero...>` as `None`), and Rust never constructs it in one piece.
- **`unsafe trait ForeignStateType`** asserts exactly that: every field is
  valid when zero, all-zero is the empty state, there are no pointers or
  references (into itself or elsewhere: positions are indices), and no
  `Drop` (also checked by a const assertion on `needs_drop`). Its impls live
  in `runtime/ForeignStates.rs`, **one `unsafe impl` per state type**, each a
  registry entry whose SAFETY comment walks the fields; a unit test per type
  checks that the zero value behaves as the empty table. Category modules
  stay `forbid(unsafe_code)`.
- **Sealed:** `ForeignStateType` has a private supertrait, so only
  `runtime/ForeignStates.rs` can implement it.
- **Dedicated opaque state types:** the block crosses as
  `ForeignStateBlock { pointer: *mut u8, length: usize }` (mutating methods)
  or `ForeignStateView { pointer: *const u8, length: usize }` (C++ `const`
  methods, so no `const_cast` is needed), never as `ForeignBytes`, and Rust never forms a byte slice over it (after Rust
  writes `T`, its padding bytes may be uninitialized).
- **Tagged state:** The shipped `runtime/ForeignStates.rs` stores `#[repr(C)] ForeignState<T> { tag: u64, value: T }`.
  The tag is built from two explicit per-type constants on the trait (no
  hashing: `core::any::type_name` is not `const` on stable):
  `const StateTypeLiteral: u32` (a literal chosen once per type, e.g.
  `0x4152_5031`, "ARP1") and `const LayoutRevision: u32`;
  `StateTag = (StateTypeLiteral as u64) << 32 | LayoutRevision as u64`, never
  zero. Size and alignment cannot see a same-size field reorder, so any
  incompatible layout change **must bump `LayoutRevision`**; a unit test per type pins every field's `offset_of!`
  and the revision together, so a reorder without a bump fails the test. A
  test over all impls checks the tags are unique.
  - The tag is read **raw** (`ptr::read` of the aligned `u64` at offset 0)
    before any typed access.
  - `exclusive_state`, after the length and alignment checks: tag 0 is the
    untouched zero block, which is already the initialized empty `T` in
    place (by the trait), so Rust publishes `StateTag` **last** (after any
    in-place initialization a future type might need) and returns `&mut T`;
    `StateTag` is accepted; anything else is `StateNotInitialized`.
  - `shared_state` accepts 0 or `StateTag` and never writes.
  - A refused ARP mutation (`accepted == false`) signals that the facade's
    storage contract failed. The facade reports it and stops before using the
    result: a kernel panic in the shipping build, and `abort()` in the hosted
    test build. Ordinary unsuccessful operations still have `accepted == true`.
    The boundary test checks a refused invalid-tag operation and the same
    fail-closed facade check in a child process.
  - **No reinitialization:** no export resets the tag or rewrites a tagged
    block wholesale; `Flush`-style operations are ordinary methods on `&mut T`.
  - The tag is defence in depth against passing another type's block (or
    garbage); the contract is still that the facade passes its own block.
- **Threads:** state types are neither `Send` nor `Sync` in Rust's eyes for
  this purpose: a borrow lives only for one export call, on the calling CPU,
  under the facade's lock. Rust never stores a reference to the block.
- **Size and alignment both sides:** Rust `const _: () = assert!(...)` that
  `ForeignState<T>` exactly matches `StateBytes` / `StateAlignment`, and the facade
  `static_assert(sizeof(StateStorage) == BrookRustArpStateBytes && alignof(StateStorage) == BrookRustArpStateAlignment)`.
- **No copies:** every state-block facade **deletes copy and move**
  (construction and assignment), so the block is never duplicated or
  relocated while Rust may hold a borrow, and no two C++ objects share
  "unique" state. Since state types contain no pointers, a future decision
  to allow moves would need only this rule revisited, not the trait.
- **Exclusivity:** `exclusive_state` returns `&'call mut T`, so the facade
  contract includes "the caller holds the lock that serializes this object"
  (for ArpNeighborTable, `g_arpLock`, net.cpp:201). m1-design-sync (#39)
  decides how Rust later takes that lock itself.
- **Construction parameters stay in C++.** ArpNeighborTable also has
  `constexpr explicit ArpNeighborTable(ArpNeighborTiming)` (arp_neighbor.h:67,
  used by the host test). C++ cannot write the Rust-owned block, so the
  facade keeps `ArpNeighborTiming timing_` as an ordinary constexpr C++
  member (zero fields still mean "default", as today) and passes it **by
  value on every call** that needs it (`Resolve`, `NextProbe`). Both
  constructors stay constexpr and the global stays in `.bss`.
- **Opaque C++ pointers stored in state** (ArpNeighborTable's per-frame
  `void* context`) are kept as `OpaqueContext(usize)`: Rust stores and returns
  them and never dereferences them, so the "no pointers" rule holds and no
  unsafe is involved.
- **Caller buffers are never state.** Any class holding a pointer into memory
  it does not own lends that buffer separately on each call through the
  appropriate `ForeignBytes` or `ForeignBytesMut`. State holds only values
  such as offsets and flags. This rule applies to both facade patterns.
- **Heap handles** (`brook_rust_<...>_create` / `_destroy`, Rust allocates
  and frees) are used only when C++ cannot know the size or the object is
  heap-lived anyway; never for constant-initialized globals.

### Value-state facade

Fable's ruling N1004 on #50 approves a second convention. C++ keeps a
plain state value matching Rust's `repr(C)` type, passes it by value to
Rust, and stores the state returned by each updating call. All five
conditions must hold:

1. State consists of pointer-free plain integers, with inbound flags as
   `u8`, and occupies at most 256 bytes.
2. Rust validates the incoming state on every entry against that call's
   parameters. Refused state fails closed.
3. Rust never reads memory on the strength of the state. Output uses
   write-only, slice-bounded `MaybeUninit` bytes. Forged state cannot cause
   Rust undefined behavior, and its effects are limited to those already
   possible through the original C++ members.
4. The original C++ class was copyable and was neither a
   constant-initialized nor a lock-shared global. Such globals, including
   ArpNeighborTable, keep the state-block facade.
5. A facade mutation test must kill a mutant that drops the returned state.

RouteReply (#50) uses this pattern, with a 144-byte `RouteReplyProgress`
containing offsets and flags. The caller buffer is lent separately per call
as `ForeignBytesMut`. `ReplyFraming::resume` checks progress and `refused()`
produces failed state. Plan-then-write over a `ReplySink` is the approved
form for multi-message encoders. Under N1004 the usual 256-byte plan cap has an exception for plans
containing by-value state, up to 512 bytes total with a const size assertion.

## 8. `memory/RawMemoryAccess.rs` (skeleton API)

This is the agreed API shape. The M0 file holds only the module doc (no
stub functions: `todo!` bodies are denied); each function below is added,
with its registry entries, by its first user, and M8 completes it when
`memory/` is ported. All addresses are `brook_shared::units` types.

Common rules for every capability here:
- **Not `Send`, not `Sync`**, explicitly (`PhantomData<*mut ()>`), so two
  CPUs can never use one capability; any sharing goes through a lock
  designed in m1-design-sync (#39).
- **Bounded by an owner lifetime** (`'mapping`, `'owner`), so the
  capability cannot outlive the mapping, port claim or allocation behind it.
- **Constructors check ranges:** a range whose end wraps, or which exceeds
  `isize::MAX` bytes, is refused (`None`), not assumed away.
- **Anything that changes device or memory state takes `&mut self`.**
- **Raw device access is `unsafe`, reads and writes alike** (coordinator
  decision on the Fable/Astra difference). A register write can program DMA
  to arbitrary RAM, and a read can have side effects (read-to-clear,
  FIFO pops), so no general safe "access any in-range offset" exists.
- **Drivers use typed register wrappers.** Each device gets one wrapper
  type in `memory/RawMemoryAccess/DeviceRegisters/<Device>Registers.rs`
  (central, so driver category code stays `forbid(unsafe_code)`). Its
  `unsafe` constructor takes the `MmioRegion` / `IoPortRange` and carries
  the DMA and side-effect contract for the whole register set; its safe
  methods expose only a reviewed register/value subset (named registers,
  typed values, required sequences), each calling the raw functions from one
  SAFETY-commented site. The wrapper design is part of the first driver
  port (M6, with m1-design-modules #40). No M0-M2 code touches MMIO or ports.

```rust
/// A mapped MMIO window belonging to one device.
pub struct MmioRegion<'mapping> {
    base: VirtualAddress, length: ByteCount,
    owner: PhantomData<&'mapping DeviceMapping>, not_thread_safe: PhantomData<*mut ()>,
}
impl<'mapping> MmioRegion<'mapping> {
    /// # Safety
    /// `base..base+length` is mapped uncached (or as the device requires)
    /// for 'mapping, belongs to one device, and is used by no other code as
    /// MMIO or as normal memory.
    pub unsafe fn from_mapping(base: VirtualAddress, length: ByteCount,
                               owner: &'mapping DeviceMapping) -> Option<Self>;
    /// # Safety
    /// Reading `offset` has only the side effects the device documents and
    /// the caller's register wrapper accounts for. Bounds- and
    /// alignment-checked, volatile.
    pub unsafe fn read32(&mut self, offset: ByteOffset) -> Option<u32>;
    /// # Safety
    /// Writing `value` at `offset` has only effects the driver owns: in
    /// particular it cannot direct DMA at, or otherwise change, memory the
    /// driver has not handed to the device (see the driver's register table).
    pub unsafe fn write32(&mut self, offset: ByteOffset, value: u32) -> Option<()>;
    // read8/16/64 and write8/16/64 as their users arrive
}

/// The right to touch one range of I/O ports, owned by one driver.
pub struct IoPortRange<'owner> {
    first: IoPort, count: IoPortCount,
    owner: PhantomData<&'owner DeviceClaim>, not_thread_safe: PhantomData<*mut ()>,
}
impl<'owner> IoPortRange<'owner> {
    /// # Safety
    /// The ports belong to this device and no other driver uses them while
    /// the range exists.
    pub unsafe fn claim(first: IoPort, count: IoPortCount, owner: &'owner DeviceClaim) -> Option<Self>;
    /// # Safety: as MmioRegion::read32. Range-checked.
    pub unsafe fn read8(&mut self, port: IoPort) -> Option<u8>;
    /// # Safety
    /// As MmioRegion::write32: the write has only effects the driver owns
    /// (no DMA programming outside its buffers, no machine reset, no other
    /// device's registers).
    pub unsafe fn write8(&mut self, port: IoPort, value: u8) -> Option<()>;
}

/// A physical RAM range the holder exclusively owns, reached through the
/// direct map (memory/direct_map_limit.h).
pub struct PhysicalMemoryRange<'owner> {
    base: PhysicalAddress, length: ByteCount,
    owner: PhantomData<&'owner mut ()>, not_thread_safe: PhantomData<*mut ()>,
}
impl<'owner> PhysicalMemoryRange<'owner> {
    /// # Safety
    /// `base..base+length` is ordinary RAM (not MMIO or a firmware hole),
    /// lies inside the direct map, is initialized, stays allocated to the
    /// holder and stable (no DMA or other CPU writes it) for 'owner, is
    /// disjoint from every other live range, and no Rust reference to it
    /// exists meanwhile.
    pub unsafe fn from_owned_ram(base: PhysicalAddress, length: ByteCount,
                                 owner: &'owner mut PhysicalAllocation) -> Option<Self>;
    pub fn copy_out(&self, offset: ByteOffset, destination: &mut [u8]) -> Result<(), PhysicalCopyError>;
    pub fn copy_in(&mut self, offset: ByteOffset, source: &[u8]) -> Result<(), PhysicalCopyError>;
    // both bounds-checked with non-wrapping offset + length arithmetic
}

/// User copies call the C++ CopyFromUserBytes / CopyToUserBytes
/// (user_copy.h) through runtime shims; they validate and fault-handle, so
/// the Rust API is safe and reports the copied prefix length.
/// They may sleep (prefault, retry), so they take the ProcessContext token
/// (docs/brook/locking.md section 2).
pub fn copy_from_user(source: UserVirtualAddress, destination: &mut [u8],
                      process: &ProcessContext) -> UserCopyOutcome;
pub fn copy_to_user(destination: UserVirtualAddress, source: &[u8],
                    process: &ProcessContext) -> UserCopyOutcome;
```

- `DeviceMapping`, `DeviceClaim` and `PhysicalAllocation` are the owners
  that M6 and M8 define (the mapping, the port claim, the frame
  allocation); the skeleton names them so the lifetimes are part of the
  agreed shape.
- Volatile access is only through `MmioRegion`; nothing else calls
  `read_volatile` / `write_volatile`.
- Port I/O uses `core::arch::asm!` inside `IoPortRange`, one block per width.
- User-copy rules from user_copy.h carry over: it may sleep, so never under
  the inode publication gate or address-space or page-table locks.
- New unit types this needs (`ByteOffset`, `IoPort`, `IoPortCount`,
  `UserVirtualAddress`) are added to `brook_shared::units` through the code
  map, not defined locally.

## 9. The SAFETY comment template

```rust
// SAFETY: <the operation> is sound because:
// - <precondition 1>: <why it holds, naming where it is established>
// - <precondition 2>: ...
// FACADE: src/<area>/rust_facade/<Module>.h#<Function>   (exports and conversion blocks)
```

- Argue each precondition of the unsafe operation (`from_raw_parts`: non-null,
  aligned, valid for the length, not mutated, length within `isize::MAX`), and
  say **where** each is guaranteed: a check just above, the facade, or the
  type's construction.
- "The caller guarantees it" is only acceptable inside an `unsafe fn`, and
  then the `# Safety` section must say exactly what.
- The `portdb unsafe add -j` justification is a one-paragraph summary of the
  same argument, written for the reviewer.

## 10. Registry, fingerprints, votes and retirement

- **One entry per site.** A site is what portdb's parser finds: an `unsafe`
  block with its braces; an `unsafe fn/impl/trait/extern` item with its body;
  or an `#[unsafe(...)]` attribute plus the item signature after it. Function
  pointer *types* (`unsafe extern "C" fn(...)`) and `unsafe` in comments,
  strings and lint names are not sites.
- **Canonical fingerprint inputs** (`brook-unsafe-fp-v2`, `unsafe_fingerprint`
  in portdb.py): sha256 over, NUL-separated and with whitespace runs collapsed:
  1. the version string;
  2. the SAFETY section: the `//` and `///` comment lines directly above the
     site, skipping attribute lines, without the slashes and without FACADE
     lines;
  3. the FACADE section: for each `// FACADE: <path>#<fn>` reference, sorted,
     the reference and the C++ text it names (every declaration or definition
     of `<fn>` in that file, with its leading comment, signature and body;
     `<path>` alone means the whole file), resolved under `--root`;
  4. the site's code.

  Consequences for authors: reformatting is free; any token change in the
  site, its comment, the facade reference or the facade's C++ needs a revise
  and two new votes. A **pointer-bearing** export's item site covers its
  whole body, which is why those bodies stay small (section 5). A **value**
  export has only the attribute site, which covers the signature but not
  the body: its body is safe code (swapping two `u32` arguments is a logic
  bug, not a safety one), reviewed by ordinary task review and tests, not by
  the unsafe votes.
- **Staging:** the entry is added when the code is proposed, before any vote:
  `portdb unsafe add --file F --symbol S --line N --task ID --fingerprint auto --root <worktree> -j "..." [--central]`.
  `--central` marks a use that should later move into a central function.
- **Votes:** one astra and one fable agent, neither the proposer, each with
  `unsafe vote ID --reviewer astra|fable --approve|--reject --fingerprint FP`
  (at least 16 hex digits of the fingerprint they read). A reject needs a
  comment. A changed fingerprint fails the gate; it never clears votes by
  itself. Only the proposer's `unsafe revise ID --fingerprint auto --line N --root WT`
  rebinds the entry, which clears both votes.
- **Gate:** `portdb unsafe check` / `gate-check` before every fast-forward;
  `unsafe mark-merged` right after it (README.md "Unsafe review backlog").
- **Retire flow (centralising):** when a call site's unsafe moves into a
  central function, in one branch: add the central site's entry (new
  fingerprint, votes), make the call site safe, then
  `portdb unsafe retire ID -r "moved into <path>::<fn> (entry N)"`. Retire
  only once the branch removing the site is ready to merge: an integrated
  entry whose site disappears without retirement fails the gate as
  `integrated_missing`, and a retired entry whose site is still present fails
  as `unregistered`.
- **`task done`** refuses while any entry linked to the task is `proposed` or
  `rejected`; `--force` does not override that.

## 11. Stack and context rules

- **No Rust reachable from the NMI or #DF handlers** (NMI runs on a 4 KiB
  IST2 stack, #DF on 32 KiB IST1, gdt.cpp:73/76). The objects audit checks the
  call graph from both entries.
- **Panic handler frame bounded:** the message buffer is
  `PanicMessageBytes` = 512 (rule: at most 1 KiB); no recursion, no
  allocation. The objects audit checks its frame size.
- **No stack array over 1 KiB** anywhere (`clippy::large_stack_arrays`).
- **Early boot:** the first Rust call runs after HeapInit and the switch to
  the guarded 32 KiB stack (kernel.cpp:560-574); m0-ffi-hello verifies heap
  readiness, IF state and no dependency on per-CPU state or LockWatch there.
- **ISRs:** Rust reachable from an ISR may not allocate, may not take a
  sleeping lock, and uses no floating point (Rust is soft-float anyway).

## 12. Worked examples

### 12.1 Value export: `Ext2ExtendedTimeDecode`

```rust
// rust/kernel/src/exports/Ext2ExtendedTimeExports.rs
#![deny(unsafe_code)]

/// Decode a Linux extended inode timestamp. See
/// docs/os-concepts/ext2-layout.md#extended-timestamps.
// SAFETY: no_mangle is sound because the name carries the brook_rust_ prefix,
// which only Rust defines (objects audit), and the signature uses only
// scalars and a by-value repr(C) result.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_file_systems_ext2_extended_time_decode(
    base: u32, extra: u32) -> Ext2ExtendedTimeDecodeResult {
    Ext2ExtendedTimeDecodeResult::from(decode_extended_time(base, extra))
}
```

```cpp
// src/kernel/src/rust_facade/Ext2ExtendedTime.h
inline bool Ext2ExtendedTimeDecode(uint32_t base, uint32_t extra, Ext2ExtendedTime& out) {
    const auto result = brook_rust_file_systems_ext2_extended_time_decode(base, extra);
    if (result.decoded) out = {result.time.seconds, result.time.nanoseconds};
    return result.decoded;
}
```

One registry entry (the attribute).

### 12.2 Pointer-bearing export: `SsdTrimParseRequest`

```rust
// rust/kernel/src/exports/SsdTrimPlanExports.rs
/// Parse the TRIM request file: empty means a dry run with defaults.
///
/// # Safety
/// `input` must satisfy the ForeignBytes contract (readable for its length,
/// unchanged during the call).
// SAFETY: the name is brook_rust_-prefixed (objects audit); the only caller is
// the facade below, which passes a buffer it owns for the whole call.
// FACADE: src/kernel/src/rust_facade/SsdTrimPlan.h#SsdTrimParseRequest
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_trim_parse_request(input: ForeignBytes)
    -> SsdTrimParseResult {
    // SAFETY: readable_bytes is sound because:
    // - validity for input.length bytes: the facade passes the caller's file
    //   buffer and its exact length;
    // - no writes during the call: the facade's caller owns the buffer and
    //   is blocked in this call;
    // - null with a non-zero length is checked by readable_bytes, not assumed.
    // FACADE: src/kernel/src/rust_facade/SsdTrimPlan.h#SsdTrimParseRequest
    let Ok(input) = (unsafe { ForeignBoundary::readable_bytes(&input) }) else {
        return SsdTrimParseResult::rejected(); // repr(C) struct: parsed = false
    };
    SsdTrimParseResult::from(parse_trim_request(input))
}
```

```cpp
// src/kernel/src/rust_facade/SsdTrimPlan.h
// Contract: input is readable for bytes and unchanged during the call.
// Null with a non-zero length is passed through; Rust rejects it, as the
// C++ original did.
inline bool SsdTrimParseRequest(const char* input, uint32_t bytes, SsdTrimRequest& out) {
    const auto result = brook_rust_storage_trim_parse_request(
        BrookRustForeignBytes{reinterpret_cast<const uint8_t*>(input), bytes});
    out = result.parsed ? SsdTrimRequest{result.run, result.minimumMiB, result.maximumMiB}
                        : SsdTrimRequest{};
    return result.parsed;
}
```

Three registry entries (attribute, item, conversion block), all naming the
same facade function.

### 12.3 Callback: `TrimVisitCommonFreeRuns<Emit>`

```rust
/// # Safety
/// `disk` and `memory` satisfy the ForeignBytes contract; `emit_function`
/// may be called with `emit_context` until this function returns.
// SAFETY: brook_rust_-prefixed name; only the facade below calls it, with
// two bitmap snapshots it owns and a trampoline over its own callable.
// FACADE: src/kernel/src/rust_facade/SsdTrimPlan.h#TrimVisitCommonFreeRuns
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_trim_visit_common_free_runs(
    disk: ForeignBytes, memory: ForeignBytes, blocks: u32, minimum_blocks: u32,
    emit_function: Option<TrimEmitFunction>, emit_context: *mut c_void) -> bool {
    let frame = ExportFrame::new();
    // SAFETY: the conversions are sound because:
    // - disk and memory are readable for ceil(blocks / 8) bytes and frozen
    //   while allocation is excluded (facade contract, ssd_trim_plan.h);
    // - emit_function is the facade's trampoline and emit_context points at
    //   the facade's Emit object, alive for this whole call.
    // FACADE: src/kernel/src/rust_facade/SsdTrimPlan.h#TrimVisitCommonFreeRuns
    let converted = unsafe { (
        ForeignBoundary::readable_bytes(&disk),
        ForeignBoundary::readable_bytes(&memory),
        TrimEmitCallback::from_foreign(emit_function, emit_context, &frame),
    ) };
    let (Ok(disk), Ok(memory), Ok(mut emit)) = converted else { return false };
    visit_common_free_runs(disk, memory, BlockCount::new(blocks),
        BlockCount::new(minimum_blocks), |start, length| emit.invoke(start, length))
}
```

```cpp
template<class Emit>
inline bool TrimVisitCommonFreeRuns(const uint8_t* disk, const uint8_t* memory,
                                    uint32_t blocks, uint32_t minBlocks, Emit emit) {
    if (!disk || !memory) return false;            // the C++ original's null check
    const size_t bitmapBytes = (size_t(blocks) + 7) / 8;
    auto trampoline = [](void* context, uint32_t start, uint32_t length) -> int32_t {
        return (*static_cast<Emit*>(context))(start, length)
            ? BrookRustCallbackContinue : BrookRustCallbackStop;
    };
    return brook_rust_storage_trim_visit_common_free_runs(
        {disk, bitmapBytes}, {memory, bitmapBytes}, blocks, minBlocks, trampoline, &emit);
}
```

Registry: three entries here, plus the `TrimEmitCallback::invoke` block and
the `from_foreign` item in `runtime/ForeignCallbacks.rs`, registered once for
all users of that signature.

### 12.4 Stateful class: `ArpNeighborTable`

A sketch: the attributes, doc and `# Safety` section are as in 12.2 and are
omitted here only for length; copy 12.2, not this, as the template.

```rust
// runtime/ForeignStates.rs
// SAFETY: ArpNeighborTableState is valid and empty when all-zero: entries are
// integers and MAC byte arrays, state is the zero variant Free, slots hold
// integers and OpaqueContext(usize), and there are no pointers or Drop.
unsafe impl ForeignStateType for ArpNeighborTableState {
    const StateTag: u64 = ArpNeighborTableStateTag;
}

// exports/ArpNeighborExports.rs (m1-port-arp-neighbor fills it in)
pub unsafe extern "C" fn brook_rust_networking_arp_table_resolve(
    storage: ForeignStateBlock, ip: Ipv4Address, now: Milliseconds, create: u8) -> ArpLookup {
    let mut storage = storage;
    // SAFETY: exclusive_state is sound because the facade passes its own
    // state_ block (zeroed by its constexpr constructor, never copied, written
    // only by Rust since; tag-checked here) and its caller holds g_arpLock,
    // which serializes the table (net.cpp:201).
    // FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#Resolve
    let Ok(table) = (unsafe { ForeignBoundary::exclusive_state::<ArpNeighborTableState>(&mut storage) })
        else { return ArpLookup::failed() };
    table.resolve(ip, now, create != 0)
}
```

```cpp
// src/kernel/src/rust_facade/ArpNeighbor.h
class ArpNeighborTable {
public:
    constexpr ArpNeighborTable() = default;    // keeps g_arpTable constant-initialized
    ArpNeighborTable(const ArpNeighborTable&) = delete;
    ArpNeighborTable& operator=(const ArpNeighborTable&) = delete;
    // Caller holds g_arpLock (net.cpp:201).
    Lookup Resolve(uint32_t ip, uint64_t now, bool create) {
        return FromRust(brook_rust_networking_arp_table_resolve(
            {state_, sizeof state_}, ip, now, create ? 1 : 0));
    }
private:
    alignas(BrookRustArpNeighborTableStateAlignment)
    unsigned char state_[BrookRustArpNeighborTableStateBytes] {};
};
```

There is no initialize export: the zero block is the empty table, so the
first `exclusive_state` stamps the tag and no Rust runs during static
initialization.

## Test-only crates outside rust/

Fixture and twin crates for tests live under `src/tests/`, never in the kernel workspace. `scripts/rust_policy_test_crates.py` (run by `check_rust_policy.py`) enforces:

- Every Cargo crate outside `rust/` is under `src/tests/`. No `rust/` crate depends by path on a crate outside `rust/`, and no test crate depends on `rust/kernel` or `rust/loader`.
- A crate that builds a `staticlib` has its own `[workspace]` and contains no `unsafe` except `#[unsafe(no_mangle)]`. Its exports are safe `pub extern "C" fn`s taking and returning plain values (no pointers, references, callbacks), named with a test prefix (`brook_rust_parity_` or `brook_rust_fixture_`; `brook_rust_test_` is the kernel's own test-hook namespace and is refused). It may not declare `extern` imports, use assembly or name symbols any other way.
- The rules apply to the crate's path dependencies too, and a test staticlib may have no other kind of dependency. Crates are found everywhere below `src/`, including directories named `vendor`, `build` or `target`; only the repository's own top-level `build/`, `vendor/`, `third_party/` and `rust/` are skipped.
- `rustfmt --check` with `rust/rustfmt.toml` is clean on those crates and their path dependencies. A missing rustfmt fails the check.

`src/tests/test_rust_objects_audit/fixture` is a known-bad control for the object scanner and is exempt from the prefix and assembly rules (`KNOWN_BAD_FIXTURES`). Controls for each rule are in `src/tests/test_rust_policy/test_policy.py`.
