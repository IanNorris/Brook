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
7. Stateful C++ classes: the state-block facade
8. `memory/RawMemoryAccess.rs` (skeleton API)
9. The SAFETY comment template
10. Registry, fingerprints, votes and retirement
11. Stack and context rules
12. Worked examples

## 1. Where unsafe may live

| Place | What is allowed | Lint on the file |
|---|---|---|
| `brook_kernel::runtime` | imports from C++, panic handler, `GlobalAlloc`, `ForeignBoundary`, `ForeignCallbacks` | `#![deny(unsafe_code)]` with item-level `#[allow(unsafe_code)]` on each reviewed item |
| `brook_kernel::memory::RawMemoryAccess` | volatile, MMIO, port I/O, physical and user copies | same as runtime |
| `brook_loader::runtime` | the loader's equivalents (M1 BROOKINV.efi only, M3 shipping) | same as runtime |
| `brook_kernel::exports` | one `#[unsafe(no_mangle)]` per export; for pointer-bearing exports also `unsafe extern "C" fn` and **one** conversion block | `#![deny(unsafe_code)]`, per-item `#[allow(unsafe_code)]` |
| everything else | nothing | `#![forbid(unsafe_code)]` |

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
  the shim does, with a fixed format such as `"%.*s"`.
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

- `runtime/KernelImports.rs`: the only `unsafe extern "C"` blocks, one block
  per C++ header they mirror, each wrapped by a safe Rust function in the same
  file. Example:

  ```rust
  // SAFETY: these declarations match src/kernel/src/rust_runtime.cpp
  // exactly (checked by the host link test). Neither function retains the
  // pointer after returning.
  // FACADE: src/kernel/src/rust_runtime.cpp
  unsafe extern "C" {
      fn brook_runtime_log(text: *const u8, length: usize);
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
- `runtime/Allocator.rs` (`cfg(target_os = "none")` only): one
  `unsafe impl GlobalAlloc` over `kmalloc`/`krealloc`/`kfree`.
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

    /// Section 7. Each has the matching `# Safety` contract: the block is the
    /// facade's own state storage, exclusively borrowed (or, for
    /// shared_state, not written) for the call.
    pub unsafe fn initialize_state<T: ForeignStateType>(storage: &mut ForeignBytesMut, value: T)
        -> Result<(), ForeignBoundaryError>;
    pub unsafe fn exclusive_state<'call, T: ForeignStateType>(storage: &'call mut ForeignBytesMut)
        -> Result<&'call mut T, ForeignBoundaryError>;
    pub unsafe fn shared_state<'call, T: ForeignStateType>(storage: &'call ForeignBytes)
        -> Result<&'call T, ForeignBoundaryError>;
}
```

Rules:
- **Checked, not assumed:** "null only with length 0" is a check that returns
  `NullWithLength`, never an assumption. Null with length 0 yields an empty
  slice (`&[]`, because `slice::from_raw_parts` needs a non-null pointer even
  for length 0). `is_absent()` keeps null distinct from empty, so a port can
  reproduce a C++ `if (!ptr) return false;` exactly.
- **What is assumed** (and stated by the facade): validity for the length,
  no concurrent writes for `ForeignBytes`, exclusivity for `ForeignBytesMut`,
  and that the borrow does not outlive the export call (the `'call` lifetime
  is tied to the by-value argument on the export's stack, so it cannot).
- **Typed arrays** (`TrimRange[]`, `iovec[]`, on-disk records) cross as
  `ForeignBytes` and are decoded safely field by field
  (`u64::from_ne_bytes`, or `from_le_bytes` for on-disk formats). There is no
  `slice::from_raw_parts::<TrimRange>`: decoding avoids alignment and
  bit-validity hazards (a C++ `bool` or enum field) and needs no `unsafe
  impl` per record type. If decoding is ever a measured bottleneck, a typed
  view gets its own design task (CODE-RULES 9).
- **Out-parameters:** results come back **by value** as a `repr(C)` struct
  (`Ext2ExtendedTimeDecodeResult { decoded: bool, time: Ext2ExtendedTime }`),
  and the facade unpacks it into the C++ reference or pointer. Only caller
  buffers (DMA scratch, copy destinations) travel as `ForeignBytesMut`.
- No floats in any FFI type (PLAN 1.2). Enums cross as `u32` with explicit
  values and are decoded with `TryFrom` (an unknown value is an error, never
  a transmute). Unit types are `repr(transparent)` and appear in the header as
  integer typedefs. `bool` may cross: C++ `bool` is always 0 or 1.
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
  naming the C++ function that upholds the contract.
- Exactly **one** conversion block in the body, converting every pointer and
  callback through `ForeignBoundary` / `ForeignCallbacks`, with its own
  SAFETY comment and the same `// FACADE:` line.
- Registry: **three** sites, so three entries, reviewed together: the
  attribute (covers the signature), the `unsafe extern "C" fn` item (covers
  the whole body) and the conversion block. That is what portdb's site parser
  finds (section 10); the comment block above the attributes is the SAFETY
  section of both the attribute and the item, because attribute lines are
  skipped when collecting it.
- The facade header `src/<area>/rust_facade/<Module>.h` keeps the original
  C++ signature as a one-line-per-step inline forward: it establishes each
  precondition (null with length 0, the bitmap length, the held lock), builds
  the `BrookRustForeignBytes`, and calls the export. Its text is part of the
  fingerprint, so removing a check from it invalidates the votes.

## 6. Callbacks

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
      pub unsafe fn from_foreign(function: Option<TrimEmitFunction>, context: *mut c_void)
          -> Result<Self, ForeignBoundaryError>;
      /// Safe: the contract was established at construction.
      pub fn invoke(&mut self, start: Ext2BlockNumber, length: BlockCount) -> CallbackOutcome;
  }
  ```

  The type is neither `Clone`, `Send` nor `'static`, so it cannot escape the
  export call. `invoke` holds the one unsafe block per signature.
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
- **Re-entrancy:** a callback must not call back into the same export's state
  (section 7). The facade documents this where it matters (ForEach).

## 7. Stateful C++ classes: the state-block facade

For ArpNeighborTable and RouteReply (and later any stateful module):

- **C++ owns the storage, Rust owns the contents.** The facade class keeps
  its public C++ surface and holds a zero-initialized, aligned byte block:

  ```cpp
  alignas(BrookRustArpNeighborTableStateAlignment)
  unsigned char state_[BrookRustArpNeighborTableStateBytes] {};
  ```

  `StateBytes` and `StateAlignment` are Rust `pub const`s emitted by cbindgen.
  Rust asserts `size_of::<ForeignState<T>>() <= StateBytes` and the
  alignment at compile time. C++ never reads or writes the fields.
- **Why not a mirrored struct:** cbindgen would expose the fields, and C++
  could write a value Rust considers invalid (an enum discriminant). Why not a
  heap handle: these objects are globals or members with a static lifetime,
  so a handle adds an allocation failure path for nothing. A heap handle
  (`brook_rust_<...>_create` / `_destroy`, Rust allocates and frees) is used
  only when C++ cannot know the size or the object is heap-lived anyway.
- **Tagged state:** Rust stores `#[repr(C)] ForeignState<T> { tag: u64, value: T }`.
  `ForeignStateType` (a safe trait) gives each state type a
  `const StateTag: u64` and requires `!needs_drop::<T>()` (checked at compile
  time), so C++ can destroy the block without calling Rust.
  `initialize_state` (called from the facade constructor) checks length and
  alignment and writes tag and value. `exclusive_state` / `shared_state` check
  length, alignment and the tag. A zeroed or foreign block is reported as
  `StateNotInitialized` instead of being reinterpreted. The tag is defence in
  depth; the contract is still that the facade passes its own block.
- **Exclusivity:** `exclusive_state` returns `&'call mut T`, so the facade
  contract includes "the caller holds the lock that serializes this object"
  (for ArpNeighborTable, the caller-held lock at net.cpp:196). m1-design-sync
  (#39) decides how Rust later takes that lock itself.
- **Opaque C++ pointers stored in state** (ArpNeighborTable's per-frame
  `void* context`) are kept as `OpaqueContext(usize)`: Rust stores and returns
  them, never dereferences them, so no unsafe is involved.

## 8. `memory/RawMemoryAccess.rs` (skeleton API)

This is the agreed API shape. The M0 file holds only the module doc and
`#![deny(unsafe_code)]` (`todo!` bodies are denied, so no stub functions);
each function below is added, with its registry entries, by its first user,
and M8 completes it when `memory/` is ported. All addresses are
`brook_shared::units` types.

```rust
/// A mapped MMIO window. Constructing one is the only unsafe step.
pub struct MmioRegion { base: VirtualAddress, length: ByteCount }
impl MmioRegion {
    /// # Safety
    /// `base..base+length` is mapped uncached for the region's lifetime,
    /// belongs to one device, and no other code treats it as normal memory.
    pub unsafe fn from_mapping(base: VirtualAddress, length: ByteCount) -> Self;
    pub fn read32(&self, offset: ByteOffset) -> Option<u32>;   // bounds- and alignment-checked, volatile
    pub fn write32(&self, offset: ByteOffset, value: u32) -> Option<()>;
    // read8/16/64 and write8/16/64 as their users arrive
}

/// The right to touch one range of I/O ports, owned by one driver.
pub struct IoPortRange { first: IoPort, count: IoPortCount }
impl IoPortRange {
    /// # Safety
    /// The ports belong to this device and no other driver uses them.
    pub unsafe fn claim(first: IoPort, count: IoPortCount) -> Self;
    pub fn read8(&self, port: IoPort) -> Option<u8>;           // range-checked
    pub fn write8(&self, port: IoPort, value: u8) -> Option<()>;
}

/// Copies through the kernel direct map (memory/direct_map_limit.h).
pub fn copy_from_physical(source: PhysicalAddress, destination: &mut [u8]) -> Result<(), PhysicalCopyError>;

/// User copies call the C++ CopyFromUserBytes / CopyToUserBytes
/// (user_copy.h) through runtime shims; they validate and fault-handle, so
/// the Rust API is safe and reports the copied prefix length.
pub fn copy_from_user(source: UserVirtualAddress, destination: &mut [u8]) -> UserCopyOutcome;
pub fn copy_to_user(destination: UserVirtualAddress, source: &[u8]) -> UserCopyOutcome;
```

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
  and two new votes. An export's item site covers its whole body, which is
  why export bodies stay small (section 5).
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
        return SsdTrimParseResult::Rejected;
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
    // SAFETY: the conversions are sound because:
    // - disk and memory are readable for ceil(blocks / 8) bytes and frozen
    //   while allocation is excluded (facade contract, ssd_trim_plan.h);
    // - emit_function is the facade's trampoline and emit_context points at
    //   the facade's Emit object, alive for this whole call.
    // FACADE: src/kernel/src/rust_facade/SsdTrimPlan.h#TrimVisitCommonFreeRuns
    let converted = unsafe { (
        ForeignBoundary::readable_bytes(&disk),
        ForeignBoundary::readable_bytes(&memory),
        TrimEmitCallback::from_foreign(emit_function, emit_context),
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

Registry: three entries here, plus the one `TrimEmitCallback::invoke` block
and the `from_foreign` item in `runtime/ForeignCallbacks.rs`, registered once
for all users of that signature.

### 12.4 Stateful class: `ArpNeighborTable`

```rust
// exports/ArpNeighborExports.rs (sketch; m1-port-arp-neighbor fills it in)
pub unsafe extern "C" fn brook_rust_networking_arp_table_resolve(
    storage: ForeignBytesMut, ip: Ipv4Address, now: Nanoseconds, create: bool) -> ArpLookup {
    let mut storage = storage;
    // SAFETY: exclusive_state is sound because the facade passes its own
    // state_ block (initialized in its constructor, tag-checked here) and its
    // caller holds the lock that serializes the table (net.cpp:196).
    // FACADE: src/kernel/src/rust_facade/ArpNeighbor.h#Resolve
    let Ok(table) = (unsafe { ForeignBoundary::exclusive_state::<ArpNeighborTable>(&mut storage) })
        else { return ArpLookup::failed() };
    table.resolve(ip, now, create)
}
```

```cpp
class ArpNeighborTable {
public:
    ArpNeighborTable() { brook_rust_networking_arp_table_initialize({state_, sizeof state_}); }
    // Caller holds the table lock (net.cpp:196).
    Lookup Resolve(uint32_t ip, uint64_t now, bool create) {
        return FromRust(brook_rust_networking_arp_table_resolve({state_, sizeof state_}, ip, now, create));
    }
private:
    alignas(BrookRustArpNeighborTableStateAlignment)
    unsigned char state_[BrookRustArpNeighborTableStateBytes] {};
};
```

`initialize` is a pointer-bearing export of the same shape: its one
conversion block is the call to `ForeignBoundary::initialize_state`, whose
internal `ptr::write` block is the central site, registered once for every
state type.
