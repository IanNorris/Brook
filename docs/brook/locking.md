# Brook Rust: locking, IRQ and allocator interop

Status: design (task #39, m1-design-sync). Builds on
[unsafe-policy.md](unsafe-policy.md), whose rules (central unsafe, state
blocks, export shapes) apply unchanged. Worked example: the ext2 open-inode
table and filesystem lock (`src/kernel/src/ext2_vfs.cpp`, an M4 port).

Contents:
1. Goals and what does not change
2. Execution-context tokens
3. Lock wrappers
4. Who owns a lock, phase by phase
5. Calls from C++ into Rust under a C++ lock (and back)
6. Per-CPU data
7. Fallible allocation
8. Opaque C++ handles
9. Host tests
10. Worked example: ext2_vfs.cpp
11. Decisions for the coordinator

## 1. Goals and what does not change

- **The C++ locks stay the implementation.** `SpinLock`, `IrqSpinLock`
  (`spinlock.h`), `KMutex`, `KRwLock` and `KSemaphore` (`sync/`) are not
  reimplemented in Rust before M8. Rust calls them through
  `brook_runtime_*` shims in `rust_runtime.cpp`, so LockWatch
  (`lock_watch.h`), `g_lockDiag` and the TLB-shootdown timeout dump keep
  seeing every acquisition, whichever language took the lock.
- **The C++ rules become types where they can.** The rules in the
  `spinlock.h` and `sync/kmutex.h` comments are: no sleeping under a
  spinlock; `IrqSpinLock` only for data shared with ISRs, short sections;
  `KMutex` and `KRwLock` only from process context; never allocate in an ISR,
  NMI or #DF context. Section 2 makes the first and third compile-time
  rules (no sleeping under a spinlock; sleeping locks need a live process);
  the allocation rule is checked at run time in `kernel-dev` builds.
- **Unsafe stays central.** Every unsafe site this design needs lives in
  `runtime/Locks.rs`, `runtime/ExecutionContext.rs`, `runtime/PerCpu.rs`,
  `runtime/Allocation.rs` and `runtime/ForeignHandles.rs`. Category code
  stays `forbid(unsafe_code)`.

## 2. Execution-context tokens

Zero-sized, `!Send`, `!Sync` values (`PhantomData<*mut ()>`) in
`runtime/ExecutionContext.rs`. Category code cannot construct them.

| Token | Meaning | Who creates it |
|---|---|---|
| `ProcessContext` | a **live, scheduled process** is current (`SchedulerCurrentProcess()` non-null), IF=1, no spinlock held by this call chain: sleeping is allowed | an export's conversion block: `ProcessContext::current(&frame)` checks the process through a shim and returns `None` otherwise; the unsafe part (`assume_no_spinlock_held`) rests on the facade's LOCK CONTEXT line. Later, Rust syscall entry (M5) |
| `AtomicContext` | must not sleep (a spinlock is held, or IRQs are off) | handed to a spinlock's critical-section closure |
| `IrqsOff` | IRQs are off on this CPU: no migration, no ISR on this CPU interleaves | handed to an `IrqSpinLock` critical-section closure, or created by an ISR-context export (`unsafe { IrqsOff::assume(&frame) }`) |

Why `ProcessContext` needs a live process: without one, `KMutexLock`
returns **without locking** (sync/kmutex.cpp:63) and `KRwLock` grants
readers and writers by force (krwlock.cpp:159-166, 262-268). Those paths
must never hand out a data guard, so no guard can be created without a
`ProcessContext`, and no `ProcessContext` exists without a current process.

**Spinlocks are scoped closures, not guards** (Astra N157). With a guard,
lifetime elision ties the guard to `&self` only, so the `&mut ProcessContext`
borrow ends at the call and the caller can sleep while holding the lock
(Astra's `elision.rs` compiles on 1.94.1); and a guard can be
`mem::forget`-ed or dropped out of order, which would hand back a sleeping
context, or restore IF=1 while an inner IRQ lock is still held. So:

```rust
impl<T: Send> SpinLock<T> {
    pub fn with<'lock, R>(&'lock self, process: &mut ProcessContext,
                          section: impl FnOnce(&mut T, &mut AtomicContext) -> R) -> R;
}
impl<T: Send> IrqSpinLock<T> {
    pub fn with<'lock, R>(&'lock self, process: &mut ProcessContext,
                          section: impl FnOnce(&mut T, &mut IrqsOff) -> R) -> R;
    pub fn with_irqs_off<'lock, R>(&'lock self, irqs: &mut IrqsOff,
                                   section: impl FnOnce(&mut T, &mut IrqsOff) -> R) -> R;
}
```

- `process` is mutably borrowed for the whole call, so the closure cannot
  capture it: nothing that takes `&ProcessContext` (sleeping locks, user
  copies, blocking waits) is callable inside. The closure gets only an
  `AtomicContext` / `IrqsOff`, which nothing that sleeps accepts.
- Nesting is strictly LIFO, by construction. An inner `IrqSpinLock` taken
  inside an outer section uses `with_irqs_off`, reborrowing the one
  `&mut IrqsOff`, so the token stays unique across nested locks and its
  saved RFLAGS (IF=0) cannot re-enable interrupts early. IRQ state is
  restored only after the closure returns, when no borrow of the data is
  live.
- Nothing can escape: the closure's `&mut T` is bounded by the call, the
  tokens cannot be stored (`!Send`, no `'static`), and there is no guard to
  forget. A panic aborts the kernel, so there is no unwinding past a held
  lock.
- **One unique token per call chain, across FFI callbacks.** A chain holds
  at most one live `&mut IrqsOff` (and one `&mut ProcessContext`); tokens are
  never minted again inside it. An export entered from C++ creates its token
  in its conversion block from the `ExportFrame`, so if a Rust section calls
  C++ which calls back into **any** Rust export (the same or a different one),
  that inner export would mint a second token while the outer `&mut` borrow
  is live: two `PerCpuLocal::get_mut` borrows of the same slot, or a second
  IRQ restore. That is forbidden: Rust sections that hold a token or a data
  borrow call only C++ shims whose facade line says `// REENTRY: none`, and
  `kernel-dev` keeps a per-CPU "Rust token live" depth counter that the
  conversion block checks, panicking on nested minting. A callback that
  needs to run Rust is given the outer token explicitly through a reborrow
  (`&mut *irqs`), never by re-entering an export.
- A plain `SpinLock` shared with ISR context offers only
  `try_with_irqs_off` (`spinlock.h:52-60`).
- **Sleeping locks keep guards**, because sleeping while holding them is
  allowed and forgetting one only leaks the lock (a deadlock, not unsound):
  `KernelMutex::lock<'lock>(&'lock self, process: &ProcessContext) -> KernelMutexGuard<'lock, T>`;
  the token is borrowed for the call only.
- **Compile-fail tests** (`trybuild`-style doctests with `compile_fail`, in
  `runtime/ExecutionContext.rs`): sleeping inside a `SpinLock` section;
  capturing `process` inside a section; two live `PerCpuLocal::get_mut`
  borrows; storing a token in a static; using `AtomicContext` where
  `ProcessContext` is required; Astra's `elision.rs` shapes.
  The closure shape is checked now in
  [examples/locking_compile_checks.rs](examples/locking_compile_checks.rs):
  it compiles, and the sleep-inside, double-`get_mut` and escape variants
  fail with E0502, E0499 and a lifetime error on 1.94.1.

What the tokens cannot express (a lock already held when an export is
entered, lock ordering) is stated in the facade's `// LOCK CONTEXT:` line
(section 5).

## 3. Lock wrappers

All in `runtime/Locks.rs`, each a `repr(C)` mirror of the C++ lock in an
`UnsafeCell`, plus the protected data in an `UnsafeCell`:

| Rust | C++ | Access | `Sync` when |
|---|---|---|---|
| `SpinLock<T>` | `SpinLock` | `with` closure, `&mut ProcessContext` | `T: Send` |
| `IrqSpinLock<T>` | `IrqSpinLock` | `with` / `with_irqs_off` closure | `T: Send` |
| `KernelMutex<T>` | `KMutex` | guard, `&ProcessContext` | `T: Send` |
| `KernelReadWriteLock<T>` | `KRwLock` | read/write guards, `&ProcessContext` | `T: Send + Sync` (readers share `&T` across CPUs; `Cell` is the counterexample for `Send` alone) |

- Guards are `!Send`. `KernelMutexGuard<T>` and the write guard are `Sync`
  only if `T: Sync`; the read guard likewise. Each `unsafe impl Sync` is one
  registry entry.
- **The mirrors are field-for-field**, so Rust can const-initialize them
  exactly as the C++ init functions do, with size and every field offset
  asserted on both sides (`static_assert(offsetof(...))` in
  `rust_runtime.cpp` against cbindgen constants):
  - `SpinLock`, `IrqSpinLock`: `{ next: u32, serving: u32 }`, zero = unlocked.
  - `KMutex`: all-zero is the `KMutexInit` state (kmutex.cpp:48-58).
  - `KRwLock` is **not** all-zero after init: `KRwLockInit` sets
    `trackOwnership = true` (krwlock.cpp:123). The Rust mirror is the real
    struct (`readerCount: i32`, three `u32`/`i32` counters, four
    `*mut c_void` wait-list pointers Rust never touches, two `u32` guard
    words, `track_ownership: bool`), and `KernelReadWriteLock::new` sets
    `track_ownership: true`. Because the field is a real `bool` in a real
    struct, not bytes in an integer array reinterpreted by C++, the C++
    writes through a properly typed object. A test compares a
    Rust-initialized lock with one initialized by `KRwLockInit`, byte for
    byte (padding zeroed on both sides).
  - So every wrapper has a `const fn new`, Rust statics stay in `.bss` or
    `.data`, and no init call is needed. (C++'s lazy, racy `EnsureLock()`
    for `g_ext2Lock`, ext2_vfs.cpp:573, disappears in the port.)
- Rust never reads or writes the lock fields itself: only the shims do, by
  passing the address to the C++ functions
  (`SpinLockAcquire(reinterpret_cast<SpinLock*>(raw))`).
- **Diagnostics:** the shims call the same C++ functions, so LockWatch and
  `g_lockDiag` record Rust acquisitions as they do C++ ones. The IRQ lock's
  site (`g_lockDiag[cpu].file`, printed with `%s`) comes from
  `irq_spin_lock!(lock, process, |data, irqs| ...)`, which expands to
  `lock.with_at(LockSite::here(), process, ...)` with a `concat!(file!(), "\0")`
  name: the macro and `with_at` take the same token as `with`. Plain `with`
  records `#[track_caller]`'s line and a fixed `"rust"` file.

## 4. Who owns a lock, phase by phase

- **M1-M7: the lock stays where its C++ data is.** A port behind a
  state-block facade (ArpNeighborTable under `g_arpLock`, net.cpp:201) does
  not move the lock: C++ callers take it, then call the facade. Rust gets
  `&mut T` from `exclusive_state` under the facade contract
  ("caller holds g_arpLock"), exactly as unsafe-policy.md section 7 says.
  Rust never takes a C++ lock on behalf of a facade call.
- **When all users of the data are in Rust, the lock moves with it.** The
  cutover of a whole module (for ext2, M4) replaces the C++ lock and data
  with a Rust `SpinLock<T>` / `KernelReadWriteLock<T>` static or field. C++
  callers that remain reach it only through exports, which take the lock in
  Rust. A lock is never split, with some users locking in C++ and others in
  Rust, except through the raw word shared by the shims (which is still one
  lock, and is allowed for a transition inside one cutover).
- **M8 (sync/ port):** the shims are replaced by a Rust ticket lock with the
  same word layout; LockWatch moves too. Nothing above this layer changes.

## 5. Calls from C++ into Rust under a C++ lock (and back)

- **Every facade function states its lock context** next to its contract:
  `// LOCK CONTEXT: caller holds g_arpLock (SpinLock): no sleep, no other lock, no allocation in Rust`.
  The line is part of the facade text, so it is in the export's
  fingerprint and changing it re-opens the unsafe votes.
- **Under a C++ spinlock** the export creates no `ProcessContext` (only `AtomicContext`), so the
  Rust code it calls cannot sleep or take a `KernelMutex`. It may not take
  any lock at all unless the facade names it and its order ("then
  g_arpWaiterLock"); in M1 no export takes a lock.
- **Under a C++ IrqSpinLock or in an ISR** the export may create `IrqsOff`;
  the Rust code must not allocate (section 7).
- **Rust calling back into C++** (the callback ABI, unsafe-policy.md
  section 6) while Rust holds a Rust lock: forbidden unless the callback is
  documented lock-free. In M1, callbacks are only invoked from exports that
  hold no Rust lock (TRIM, ext2 format), and `ArpNeighborTable::ForEach`
  keeps running its C++ callable under the C++ lock, as today.
- **Diagnostics are hints, never proof of ownership.** LockWatch is lossy
  (lock_watch.cpp:76), compiled out under `BROOK_HOST_TEST`, and has no
  `KRwLock` hooks; `g_lockDiag` tracks only IRQ locks. So:
  - correctness rests on the facade contract and review, never on a
    LockWatch query;
  - host tests use explicit shim telemetry (the host `rust_runtime.cpp`
    counts acquire and release per lock address, and tests assert the
    expected sequence);
  - real LockWatch hooks are exercised in QEMU only, as a diagnostic.
- **No re-entry during live borrows:** while a Rust section holds `&mut T`
  of some state, no callback it invokes may re-enter an export on the same
  state or lock (unsafe-policy.md section 6), and no IRQ-state restore
  happens until the section returns (section 2).

## 6. Per-CPU data

- **C++ per-CPU state stays in C++** (the `Cpu` block at `%gs`, cpu.h:118).
  Rust reads the CPU index through
  `current_cpu_index(irqs: &IrqsOff) -> Option<CpuIndex>`; the index means
  something only while the code cannot migrate. It returns `None` until
  gs:176 is valid (smp.h:58); m0-ffi-hello keeps Rust out of that window.
- **Two separate types, never mixed on the same data** (Astra N157):
  - `PerCpuLocal<T>`: only the owning CPU ever touches a slot.
    `get_mut<'a>(&'a self, irqs: &'a mut IrqsOff) -> &'a mut T`. The explicit
    `'a` ties the result to the unique `&mut IrqsOff`, so two live `&mut T`
    need two live `&mut` borrows of one token, which does not compile
    (compile-fail test). With IRQs off nothing else on this CPU runs, no
    other CPU can reach this slot (there is no remote accessor), and NMI and
    #DF never reach Rust (unsafe-policy.md section 11).
  - `PerCpuShared<T: AtomicOnly>`: `get(&self, irqs: &IrqsOff) -> &T` for the
    own slot and `get_remote(&self, cpu: CpuIndex) -> &T` for any slot, shared
    references only. `AtomicOnly` is a sealed marker for types built from
    atomics, so shared access is sound from any CPU. There is no `&mut`.

## 7. Fallible allocation

- **No infallible allocation in kernel category code.** On stable Rust
  `Box::new`, `vec!`, `Vec::push` (on growth), `String::from`, `format!`,
  `to_vec` and `collect` abort on failure, which is a kernel panic. The
  m0-policy check denies them in kernel category modules outside `#[cfg(test)]`.
- **Helpers in `runtime/Allocation.rs`**, all fallible and **bounded**: each
  takes the caller's limit, so an untrusted length can never ask for an
  unbounded allocation:
  - `try_box(value) -> Result<Box<T>, AllocationFailed>`: one central
    unsafe site, because `Box::try_new` is not stable. Zero-sized `T` never
    calls `kmalloc` (which returns null for 0 bytes, heap.h): it uses a
    dangling, aligned pointer, as `Box` does.
  - `try_vec_with_capacity(count, limit: ElementCount)`, `try_push(&mut Vec<T>, value, limit)`
    (reserve one within the limit, then push), `try_string_from(&str, limit: ByteCount)`.
  - `try_extend_from_slice` requires `T: Copy`, so extending never runs a
    user `Clone` that could itself allocate infallibly.
  - Each returns `AllocationFailed` (or `LimitExceeded`), which ports map to
    the C++ failure value (`nullptr`, `-ENOMEM`, `false`).
- **Never allocate, free or block while an IRQ lock is held or in an ISR.**
  - `IrqSpinLock` closures receive `&mut IrqsOff`; values that own memory or
    have a blocking `Drop` are moved **out** of the section and dropped after
    it returns (the closure returns them), as the ext2 C++ frees after
    releasing (section 10). A `Drop` impl must never allocate.
  - Types cannot express "no token exists", so `kernel-dev` checks at run
    time: `GlobalAlloc::alloc`, `realloc` and `dealloc` call
    `brook_runtime_allocation_context_valid()`, which fails if IF=0 or
    `g_lockDiag[cpu].held` is set, and panics with the caller's location.
    Release builds skip the check (it would cost every allocation).
- **Allocation under a plain SpinLock** is legal (the heap lock is an
  `IrqSpinLock`, so there is no inversion) but discouraged: allocate before
  the section.
- **User copies may sleep**, so `RawMemoryAccess::copy_from_user` and
  `copy_to_user` take `&ProcessContext` (an update to unsafe-policy.md
  section 8, made on this branch).

## 8. Opaque C++ handles

- Rust holds C++ objects it does not own (`Vnode*`, `Process*`,
  `Ext2Mount*` until cutover) as `ForeignHandle<Tag>` (`runtime/ForeignHandles.rs`):
  a `NonNull<c_void>` that Rust never dereferences and passes back to
  `brook_runtime_*` shims. `Tag` is a zero-sized type per C++ class, so a
  vnode handle cannot be passed where a process handle is expected.
- **Counted handles** wrap the C++ reference count: `VnodeReference` takes a
  reference when constructed from a borrowed handle and releases it in
  `Drop` through the shim. A borrowed handle (`&'call ForeignHandle<Vnode>`)
  is valid for one export call only, like any other foreign borrow.
- Handles are not `ForeignStateType` fields (no pointers in state); state
  stores `OpaqueContext(usize)` when it only needs to hand a value back.

## 9. Host tests

- `cargo test` on the host uses `cfg(not(target_os = "none"))`
  implementations of the four wrappers: pure-Rust ticket locks with the same
  word layout and semantics, so category code tests without C++. The tokens
  are created by a test-only `ExecutionContext::for_test()`.
- `ctest` links `brook_rust_host` with `rust_runtime.cpp` built for the host
  (`BROOK_HOST_TEST`), so the real shims and `spinlock.h` are exercised too.
- A parity test runs the same lock-contention script against both and
  checks LockWatch records in the C++ build.

## 10. Worked example: ext2_vfs.cpp

The C++ (ext2_vfs.cpp:460-491) holds an open-inode table under
`IrqSpinLock g_ext2OpenLock`, allocates a candidate **outside** the lock, and
re-checks before inserting; the filesystem itself is under
`KRwLock g_ext2Lock`. In Rust after the M4 cutover:

```rust
// file_systems/ext2/Ext2OpenInodes.rs  (#![forbid(unsafe_code)])
static OpenInodes: IrqSpinLock<OpenInodeTable> = IrqSpinLock::new(OpenInodeTable::empty());
static FileSystemLock: KernelReadWriteLock<()> = KernelReadWriteLock::new(());

pub fn hold_inode(mount: &MountReference, inode: InodeNumber,
                  process: &mut ProcessContext) -> Result<OpenInodeReference, Ext2Error> {
    if let Some(found) = OpenInodes.with(process, |table, _irqs| table.find_and_hold(mount, inode)) {
        return Ok(found);
    }
    // Allocate outside the IRQ lock (kernel-dev panics if this ran inside).
    let candidate = try_box(OpenInode::new(mount, inode))?;
    // Another reader may have published the same inode meanwhile; keep one.
    // The losing candidate comes back out of the section and is freed after it.
    match OpenInodes.with(process, |table, _irqs| table.insert_or_hold(mount, inode, candidate)) {
        Inserted(held) => Ok(held),
        AlreadyOpen { held, unused_candidate } => { drop(unused_candidate); Ok(held) }
    }
}

pub fn read_file(file: &OpenInodeReference, destination: UserVirtualAddress,
                 length: ByteCount, process: &mut ProcessContext) -> Result<ByteCount, Ext2Error> {
    let _reading = FileSystemLock.read(process);      // may sleep; borrows `process` for the call only
    let range = OpenInodes.with(process, |table, _irqs| table.block_range(file));
    // copy_to_user(..., process) inside that closure would not compile:
    // `process` is mutably borrowed by `with` and cannot be captured.
    copy_blocks_to_user(range, destination, length, process)
}
```

What the types catch: sleeping (a user copy, a `KernelMutex`) inside the
`OpenInodes` section; keeping table references past the section; taking
`OpenInodes` from an ISR without `IrqsOff`; freeing the losing candidate
under the IRQ lock. What `kernel-dev` catches: an allocation moved inside
the section. What review still owns: lock order between `FileSystemLock`
and `OpenInodes` (documented in the module header, as in the C++ comment).

## 11. Decisions for the coordinator (DECISIONS entry)

1. C++ locks remain the implementation until M8; Rust wraps them via
   `brook_runtime_*` shims so LockWatch and `g_lockDiag` keep working.
2. Locks stay with their C++ data until the whole module is cut over; facade
   exports run under the caller's lock and never take it themselves.
3. `ProcessContext` (live scheduled process required), `AtomicContext` and
   `IrqsOff` tokens; spinlocks are scoped closures that borrow
   `ProcessContext` mutably, so sleeping under a spinlock does not compile,
   nesting is LIFO and nothing escapes; sleeping locks keep guards.
4. Allocation is fallible-only and bounded in kernel category code
   (`runtime/Allocation.rs`); allocating or freeing under an IRQ lock or in an
   ISR is a `kernel-dev` run-time panic; owned values leave IRQ sections
   before they drop.
7. LockWatch and `g_lockDiag` are diagnostics, never ownership proof; host
   tests use shim telemetry.
5. Per-CPU Rust data is either `PerCpuLocal<T>` (own slot, `&mut` under a
   unique `&mut IrqsOff`) or `PerCpuShared<T: AtomicOnly>` (shared
   references only, remote allowed), never both.
6. C++ objects are `ForeignHandle<Tag>` / counted references, never state.
