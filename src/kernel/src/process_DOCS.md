# Process Management Documentation

## Overview

The process subsystem manages process lifecycle (create, fork, exec, destroy),
file descriptors, signal handling, and thread creation. It is the largest
single-file component after syscall.cpp.

## Files

| File | Lines | Purpose |
|------|-------|---------|
| `process.h` | ~600 | Process struct, FdEntry, signal types, API declarations |
| `process.cpp` | ~2055 | Process lifecycle implementation |

---

## Key Data Structures

### Process (process.h)

The central kernel data structure. ~2.5KB per instance (heap-allocated).
Uses `PROCESS_MAGIC` sentinel for use-after-free detection.

**Identity:**
- `pid` (uint16_t): Unique process ID, 1-255
- `parentPid`, `pgid`, `sid`: Process group, session
- `tgid`: Thread group ID (= leader's PID)
- `threadLeader`: Pointer to thread group leader

**Scheduling:**
- `state` (ProcessState): Ready, Running, Blocked, Stopped, Terminated
- `schedNext/Prev`: Circular doubly-linked ready queue
- `runningOnCpu`: CPU index (-1 = not running)
- `cpuAffinity`: Pinned CPU (-1 = unset, required because no TLB shootdown)
- `wakeupTick`: Timer-based wakeup
- `syncNext`, `pendingWakeup`: Mutex/sync wait queue linkage
- `syncGrantWakeup`: KMutex/KRwLock/KSemaphore grant latch, kept apart from `pendingWakeup` (sync/DOCS.md, Wake latches)

**Memory:**
- `pageTable` (PageTable): Per-process PML4
- `programBreak`: Current brk() position
- `addressSpace->mmapFloor`: Lowest address for unhinted mmap; placement takes the lowest fitting hole at or above it, so released ranges and their page tables are reused. Holes whose unmap TLB shootdown is still pending (`addressSpace->pendingFlushes`) are skipped by non-fixed placement.
- `addressSpace->mmapNext`: High-water end of non-fixed mmap placement, for diagnostics and growth counters; not the next address
- `kernelStackBase/Top`: Per-process kernel stack (256KB with guard pages)
- `addressSpace->ranges`: Shared, dynamically allocated range records with permissions, retained backings and explicit leaf ownership

**File Descriptors:**
- `fds` (FdEntry*): Heap-allocated array of MAX_FDS (256) entries
- Shared across CLONE_FILES threads (all threads point to leader's table)
- fork() allocates a new independent copy

**Signal State:**
- `sigMask`, `sigPending`, `sigSavedMask`: Bitmasks
- `sigAltstackSp/Size/Flags`: Alternate signal stack
- `inSignalHandler`, `sigReturnPending`: Delivery state

**Threading:**
- `isThread`: True for non-leader threads
- `clearChildTid`: CLONE_CHILD_CLEARTID address
- `isForkChild`: Fork child trampoline state
- `forkReturn{Rip,Rsp,Rflags,Rbx,Rbp,R12-R15,Rdi,Rsi,Rdx,R8-R10}`: Full saved register set

### FdEntry

| Field | Type | Description |
|-------|------|-------------|
| `type` | FdType | None, Vnode, Pipe, Socket, DevNull, MemFd, UnixSocket, etc. |
| `flags` | uint8_t | Immutable per description: pipe direction, TTY-pipe marker |
| `fdFlags` | uint8_t | FD_CLOEXEC (bit 0), per descriptor |
| `closing` / `pinCount` | uint8_t / uint32_t | Deferred-close and fget/fput pin state |
| `handle` | void* | Backend-specific handle (one reference per slot) |
| `file` | OpenFile* | Shared open file description: offset, O_* status flags, posLock (`open_file.h`); dup/fork/SCM_RIGHTS aliases share it |
| `dirPath[64]` | char | Bounded diagnostic label; relative directory lookup uses the retained vnode |

### Address Space Layout (User)

| Range | Purpose |
|-------|---------|
| `0x400000` (USER_LOAD_BASE) | ELF binary load address |
| `0x10000000..0x700000000000` | mmap region |
| `0x7F0000000000` (INTERP_LOAD_BASE) | Dynamic linker |
| `0x7FFFFFFFE000` (USER_STACK_TOP) | Stack top (grows down, 8MB) |

---

## Functions

### Process Lifecycle

| Function | Contract |
|----------|----------|
| `ProcessCreate(elfData, elfSize, argc, argv, envc, envp, stdFds)` | Creates a new process from an ELF binary. Allocates pid, kernel stack, page table, loads ELF + interpreter, sets up user stack with Linux ABI (argc/argv/envp/auxv), initializes TLS, wires fd 0/1/2. Returns Process* or null. |
| `KernelThreadCreate(name, fn, arg, priority)` | Creates a ring-0 kernel thread. Uses kernel page table, no user stack. fn/arg stored on kernel stack for trampoline. |
| `ProcessFork(parent, userRip, userRsp, userRflags)` | Copy-on-write fork. All user pages are shared via PmmRefPage; writable pages are marked RO+COW in both parent and child (local CR3 reload flushes stale TLB on affinity-pinned CPU). First write triggers COW page fault (handled in idt.cpp). Duplicates fd table with proper refcounting for pipes, vnodes, sockets, memfds, eventfds, epollfd, timerfds, unix sockets. |
| `ProcessCreateThread(parent, userRip, userRsp, userRflags, tlsBase)` | CLONE_VM\|CLONE_FILES thread. Shares page table, fd table, tgid. Gets own kernel stack and PID (TID). |
| `CreateRemoteThread(target, entry, stackSize, argBytes, argLen)` | Injects a new thread into target's address space. Allocates stack in target's mmap region, copies arg data. Used for crash dump writers. |
| `ProcessExec(proc, elfData, elfSize, argc, argv, envc, envp, outStackPtr)` | Replaces address space. Frees old page table, loads new ELF, resets mmap/brk, closes FD_CLOEXEC fds, resets signal handlers (SIG_IGN preserved). |
| `ProcessDestroy(proc)` | Full teardown: force-unlock ext2 mutexes, close all fds (leader only), unregister from compositor/WM, destroy page table, free pages, free kernel stack, clear signal handlers. |

### File Descriptor Operations

| Function | Contract |
|----------|----------|
| `FdAlloc(proc, type, handle) → int` | Find first free slot, return fd index. Acquires ProcessFdLock(proc). Returns -EMFILE if full. |
| `FdFree(proc, fd)` | Zero-fill the slot. Acquires ProcessFdLock(proc). |
| `FdGet(proc, fd) → FdEntry*` | Bounds-check + None-check, return pointer or null. Acquires ProcessFdLock(proc) for the type check. |
| `ProcessCloseAllFds(proc)` | Close all fds (process exit). Delegates to CloseProcessFd. |
| `ProcessCloseCloexecFds(proc)` | Close FD_CLOEXEC fds (execve). |

### Signal Delivery

| Function | Contract |
|----------|----------|
| `ProcessSendSignal(proc, signum) → int` | SIGKILL: immediate terminate. SIGSTOP: immediate stop. SIGCONT: resume + deliver. SIGTSTP/TTIN/TTOU: stop if default action. Otherwise: set pending bit, wake blocked process. Drops ignored signals. |
| `ProcessSendSignalToGroup(pgid, signum) → int` | Send to all processes with matching pgid. |
| `SyscallCheckSignals(frame, syscallResult) → int64_t` | Called from asm syscall return path. Handles rt_sigreturn (restore frame from ucontext). Delivers pending signals by building SignalFrame on user stack and redirecting SyscallFrame to handler. Supports SA_RESTART for read(). |

---

## Known Issues

| Bug | Severity | Description |
|-----|----------|-------------|
| **~~BRO-081~~** | medium | ~~Error paths in ProcessCreate/Fork leak kernel stack and fd table~~ — **FIXED** |
| **~~BRO-082~~** | high | ~~SyscallCheckSignals reads/writes user memory without validation~~ — **FIXED** |

### Additional Observations

1. **~~Duplicate declaration~~** — **FIXED**: Removed duplicate `FdGet` declaration in process.h.

2. **~~Deterministic AT_RANDOM and stack canary~~** — **FIXED**: `RandomU64()` uses RDRAND (with TSC fallback) for both AT_RANDOM auxv values and per-process stack canaries. Each process gets unique, unpredictable values.

3. **~~Self-copy in ProcessCreateThread~~** — **FIXED**: Removed no-op `g_sigHandlers` copy (thread->tgid == parent->tgid).

4. **~~No lock on fd table~~**: **FIXED**: Added `SpinLock fdLock` to Process struct. `FdAlloc`, `FdFree`, and `FdGet` now acquire `ProcessFdLock(proc)` (the leader lock for a shared table) to prevent races between CLONE_FILES threads sharing one fd table. `ProcessCloseAllFds` and `ProcessCloseCloexecFds` also hold the lock during iteration (releasing around individual close calls to avoid deadlock).

5. **~~ProcessSendSignal SIGKILL race~~** — **IMPROVED**: Now uses `__atomic_store` with RELEASE ordering for the Terminated state transition. SIGSTOP uses `SchedulerStop()` for proper ready queue removal. A small race window remains for processes Running on other CPUs (acceptable for hobby OS; production fix would need IPI).

6. **Task IDs**: 4096 usable system-wide IDs shared by process leaders, threads and kernel tasks. ID 0 is reserved for idle contexts. The signal-action table uses the same capacity.

7. **ProcessFork uses Copy-on-Write**: Writable pages are shared between parent and child as RO+COW. First write triggers a page fault that copies the page on demand. TLB shootdown is now fully integrated (affinity pinning removed).

8. **~~TLS setup is duplicated~~** — **FIXED**: Factored into shared `SetupTLS(proc, stackVirtBase, guardPages)` helper.

9. **Fork fd refcounting is comprehensive**: All FdType variants are handled in the fork fd copy loop:
   - Pipe: bump readers/writers
   - Vnode: bump refCount
   - Socket: SockRef
   - MemFd/EventFd/EpollFd/TimerFd/UnixSocket: HandleRef
   - DevDsp: DspHandleRef (refcount added to DspState)
   - DevTty: deep-copy TtyDevicePair + bump pipe reader/writer counts
   - DevKlog: deep-copy cursor (independent read positions)
   - DevFramebuf/DevKeyboard/DevNull/DevUrandom/SyntheticMem: no shared state, safe as-is

10. **CloseProcessFd handles all types**: Close path properly decrements refcounts / frees handles for all FdType variants including DevTty (pipe refcount decrement + kfree pair) and DevDsp (refcounted free).

---

## Init Sequence

1. `SchedulerAllocPid()` — get unique PID
2. `AllocFdTable()` — heap-allocate fd array
3. `VmmAllocKernelStack()` — kernel stack with guard pages
4. `VmmCreateUserPageTable()` — PML4 with shared kernel half
5. `ElfLoad()` — load binary into user page table
6. `LoadInterpreter()` — load ld-linux if PT_INTERP
7. Stack allocation (user-space pages, guard page at bottom)
8. `SetupUserStack()` — Linux ABI: argc/argv/envp/auxv
9. TLS setup (variant II, self-pointer, stack canary)
10. `SchedulerAddProcess()` — enqueue for scheduling

## Teardown Sequence (ProcessDestroy)

1. `Ext2ForceUnlockForPid()` — release held ext2 mutexes
2. `ProcessCloseAllFds()` — close all file descriptors (leader only)
3. `kfree(proc->fds)` — free fd table (leader only)
4. `CompositorUnregisterProcess()` — remove from compositor
5. `WmDestroyWindowForProcess()` — destroy WM windows
6. `ProcessClearLazyMappings()` — release memfd/file VMA references
7. Retire the task's address-space reference.
8. After the final reference and TLB quiescence, `VmmDestroyUserPageTable()` releases pages and their exact-owner sidecars. A numeric PID can already have been reused, so teardown follows the retained address-space identity.
9. `VmmFreeKernelStack()` — free kernel stack
10. `SchedulerRemoveProcess()` — remove from scheduler
11. Clear `g_sigHandlers[tgid]` — prevent stale handler pointers
12. `FreeProcessStruct()` — zero magic + kfree
