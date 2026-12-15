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
  NMI or #DF context. Section 2 turns the first and last into compile-time
  rules; the rest are runtime-checked in `kernel-dev` builds.
- **Unsafe stays central.** Every unsafe site this design needs lives in
  `runtime/Locks.rs`, `runtime/ExecutionContext.rs`, `runtime/PerCpu.rs`,
  `runtime/Allocation.rs` and `runtime/ForeignHandles.rs`. Category code
  stays `forbid(unsafe_code)`.

## 2. Execution-context tokens

Zero-sized, `!Send`, `!Sync` values (`PhantomData<*mut ()>`) in
`runtime/ExecutionContext.rs`. They cannot be constructed by category code.

| Token | Meaning | Who creates it |
|---|---|---|
| `ProcessContext` | running in a process (thread) context, IF=1, no spinlock held by this call chain: sleeping is allowed | the conversion block of an export whose facade contract says "process context, no spinlock held" (`unsafe { ProcessContext::assume(&frame) }`); later, Rust syscall entry (M5) |
| `IrqsOff` | interrupts are disabled on this CPU, so the code cannot migrate and an ISR on this CPU cannot interleave | an `IrqSpinLock` guard (borrowed from it), or an export whose facade contract says "called with IRQs off / from an ISR" (`unsafe { IrqsOff::assume(&frame) }`) |

The single trick that makes "no sleeping under a spinlock" a compile error:

- **Everything that can sleep takes `&ProcessContext`:** `KernelMutex::lock`,
  `KernelReadWriteLock::read/write`, user copies (`RawMemoryAccess`), any
  blocking wait.
- **Every spinlock taken in process context borrows it mutably:**
  `SpinLock::lock(&self, process: &mut ProcessContext) -> SpinLockGuard<'_, T>`
  keeps that `&mut` for the guard's lifetime. While any spinlock guard is
  alive no `&ProcessContext` can exist, so a sleeping call under it does not
  type-check. Releasing the guard gives the borrow back.
- **Sleeping locks only borrow shared:** `KernelMutex::lock(&self, process: &ProcessContext)`
  uses the token for the call only, so a mutex holder may still sleep, take
  another mutex, or take a spinlock (which then freezes the token as above).
- **In an ISR** there is no `ProcessContext` at all, so nothing that sleeps
  is reachable. ISR-safe code takes `&IrqsOff`; spinlocks are taken there
  with `lock_with_irqs_off(&self, irqs: &mut IrqsOff)` (and the C++ rule
  that a plain `SpinLock` shared with ISR context uses only `try_lock`,
  `spinlock.h:52-60`, becomes: `SpinLock` offers only `try_lock_with_irqs_off`).
- Tokens are never stored: `!Send` plus a borrow from the export's
  `ExportFrame` (unsafe-policy.md section 6) bounds them to one call.

What the tokens cannot express (a lock that is held when an export is
entered, lock ordering) is stated in the facade's `// LOCK CONTEXT:` line
(section 5) and checked at run time in `kernel-dev` (sections 5 and 7).

## 3. Lock wrappers

All in `runtime/Locks.rs`, each a `repr(C)` raw lock word plus the data it
protects in an `UnsafeCell`:

| Rust | C++ | Guard yields | Notes |
|---|---|---|---|
| `SpinLock<T>` | `SpinLock` | `&mut T` | process context only, plus `try_lock_with_irqs_off` |
| `IrqSpinLock<T>` | `IrqSpinLock` | `&mut T` and `&mut IrqsOff` | saves RFLAGS in the guard, restores on drop |
| `KernelMutex<T>` | `KMutex` | `&mut T` | sleeps; `&ProcessContext` |
| `KernelReadWriteLock<T>` | `KRwLock` | `&T` / `&mut T` | sleeps; `&ProcessContext` |

- **Raw storage mirrors C++ exactly.** `RawSpinLock` is
  `{ next: UnsafeCell<u32>, serving: UnsafeCell<u32> }`; `RawKernelMutex`
  and `RawKernelReadWriteLock` are opaque `UnsafeCell<[u64; Words]>` blocks.
  Rust never reads or writes the fields: only the shims do, by passing the
  address to the C++ inline function (`SpinLockAcquire(reinterpret_cast<SpinLock*>(raw))`).
  Size and alignment are asserted on both sides (Rust `const` assertions,
  `static_assert` in `rust_runtime.cpp` against cbindgen constants).
- **All-zero is unlocked** for every one of them (`KMutexInit` and
  `KRwLockInit` only zero, `kmutex.cpp:48`, `krwlock.cpp:112`), so every
  wrapper has a `const fn new(value: T)` and Rust statics stay in `.bss`
  with no init call. (C++'s lazy `EnsureLock()` for `g_ext2Lock`,
  `ext2_vfs.cpp:573`, is racy and disappears in the port.)
- **Guards are RAII, `!Send`, and not `Clone`.** Drop releases through the
  matching shim. `IrqSpinLock`'s guard keeps the saved flags and must be
  dropped on the CPU that took it, which `!Send` plus IF=0 guarantee.
- **LockWatch and `g_lockDiag`:** the shims call the same inline C++
  functions, so recording is identical. `g_lockDiag[cpu].file` is printed
  with `%s`, so the IRQ lock shim takes a NUL-terminated `&'static` file
  name: `irq_spin_lock!(lock)` expands to
  `lock.lock_at(LockSite::here())` with `LockSite::here()` built from
  `concat!(file!(), "\0")` and `line!()`. The plain `lock()` method records
  the caller's `#[track_caller]` line and a fixed `"rust"` file.
- **`Sync`:** `unsafe impl<T: Send> Sync for SpinLock<T>` (and the others),
  one registry entry per wrapper, in `runtime/Locks.rs`.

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
- **Under a C++ spinlock** the export creates no `ProcessContext`, so the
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
- **Run-time check (`kernel-dev` only):** exports with a LOCK CONTEXT of
  "caller holds X" call `brook_runtime_lock_watch_assert_held(&X)` when
  LockWatch is enabled (`lock watch` in the shell), so a facade that forgets
  the lock fails loudly in QEMU instead of racing on hardware.

## 6. Per-CPU data

- **C++ per-CPU state stays in C++** (the `Cpu` block at `%gs`, cpu.h:118).
  Rust reads the CPU index through `brook_runtime_current_cpu_index(&IrqsOff)`.
  The index is only meaningful while the code cannot migrate, so the shim's
  safe wrapper takes `&IrqsOff`.
- **Rust per-CPU data** is `PerCpu<T>` (`runtime/PerCpu.rs`): an array of
  `MaximumCpuCount` (64, matching `g_lockDiag`) slots.
  - `get(&self, irqs: &IrqsOff) -> &T` and `get_mut(&self, irqs: &mut IrqsOff) -> &mut T`
    give this CPU's slot. With IRQs off nothing else on this CPU can run and
    no other CPU touches this slot; NMI and #DF never reach Rust
    (unsafe-policy.md section 11), which is what makes `get_mut` sound.
  - Another CPU's slot is reachable only for `T` made of atomics
    (`get_remote(&self, cpu: CpuIndex) -> &T` with `T: PerCpuShared`, a
    sealed marker implemented for atomic-only types).
- **Not before `CpuSetKernelGsBase`:** `brook_runtime_current_cpu_index`
  returns `None` until gs:176 is valid (smp.h:58), and m0-ffi-hello already
  keeps Rust out of that window.

## 7. Fallible allocation

- **No infallible allocation in kernel category code.** On stable Rust
  `Box::new`, `vec!`, `Vec::push` (on growth), `String::from`, `format!`,
  `to_vec` and `collect` abort on failure, which is a kernel panic. The
  m0-policy check denies them in kernel category modules outside `#[cfg(test)]`.
- **Helpers in `runtime/Allocation.rs`** (one central unsafe site for
  `try_box`, because `Box::try_new` is not stable):
  `try_box(value) -> Result<Box<T>, AllocationFailed>`,
  `try_vec_with_capacity(count) -> Result<Vec<T>, AllocationFailed>`,
  `try_push(&mut Vec<T>, value)` (reserve one, then push), `try_extend_from_slice`,
  `try_string_from(&str)`. Each returns `AllocationFailed`, which ports map
  to the C++ failure value (`nullptr`, `-ENOMEM`, `false`).
- **Never allocate while an IRQ lock is held or in an ISR.** Types cannot
  express "no token exists", so this is checked at run time in `kernel-dev`:
  `GlobalAlloc::alloc` calls `brook_runtime_allocation_context_valid()`,
  which fails if IF=0 or `g_lockDiag[cpu].held` is set, and panics with the
  caller's location. Release builds skip the check (cost on every
  allocation). The ext2 pattern (allocate outside, re-check inside,
  section 10) is the standard answer.
- **Allocation under a plain SpinLock** is legal (the heap lock is an
  `IrqSpinLock`, so there is no inversion) but discouraged: it lengthens the
  section. Prefer allocating before taking the lock.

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
    if let Some(found) = OpenInodes.lock(process).find_and_hold(mount, inode) {
        return Ok(found);
    }
    // Allocate outside the IRQ lock: kernel-dev panics if this runs under it.
    let candidate = try_box(OpenInode::new(mount, inode))?;
    let mut table = OpenInodes.lock(process);
    // Another reader may have published the same inode meanwhile; keep one.
    if let Some(found) = table.find_and_hold(mount, inode) {
        drop(table);          // release before freeing, as the C++ does
        drop(candidate);
        return Ok(found);
    }
    Ok(table.insert(candidate))
}

pub fn read_file(file: &OpenInodeReference, destination: &mut [u8],
                 process: &mut ProcessContext) -> Result<ByteCount, Ext2Error> {
    let _reading = FileSystemLock.read(process);   // may sleep: shared borrow only
    let held = OpenInodes.lock(process);           // freezes `process` until dropped
    // copy_to_user(..., process) here would not compile: `process` is mutably borrowed.
    ...
}
```

What the types caught: sleeping (a user copy, a `KernelMutex`) inside the
`OpenInodes` section; using the guard after release; taking `OpenInodes`
from an ISR without `IrqsOff`. What `kernel-dev` catches: `try_box` moved
inside the section. What review still owns: lock order between
`FileSystemLock` and `OpenInodes` (documented in the module header, as in
the C++ comment).

## 11. Decisions for the coordinator (DECISIONS entry)

1. C++ locks remain the implementation until M8; Rust wraps them via
   `brook_runtime_*` shims so LockWatch and `g_lockDiag` keep working.
2. Locks stay with their C++ data until the whole module is cut over; facade
   exports run under the caller's lock and never take it themselves.
3. `ProcessContext` and `IrqsOff` tokens: sleeping requires
   `&ProcessContext`, spinlocks borrow it mutably, so sleeping under a
   spinlock does not compile.
4. Allocation is fallible-only in kernel category code (`runtime/Allocation.rs`);
   allocation under an IRQ lock or in an ISR is a `kernel-dev` run-time panic.
5. Per-CPU Rust data is `PerCpu<T>`, own slot only under `IrqsOff`, remote
   slots only for atomic-only types.
6. C++ objects are `ForeignHandle<Tag>` / counted references, never state.
