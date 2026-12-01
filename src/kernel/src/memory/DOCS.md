# Memory Subsystem Documentation

## Overview

The Brook kernel memory subsystem provides three layers:

1. **Physical Memory Manager (PMM)** — bitmap allocator for 4KB page frames
2. **Virtual Memory Manager (VMM)** — x86-64 page table management, virtual address space allocators
3. **Kernel Heap** — boundary-tag allocator for dynamic kernel allocations

Dependencies: PMM → VMM → Heap (each layer depends on the previous).

---

## Files

| File | Lines | Purpose |
|------|-------|---------|
| `address.h` | 76 | Strongly-typed `PhysicalAddress`, `VirtualAddress`, `PageTable` wrappers |
| `physical_memory.h` | 101 | PMM public API declarations |
| `physical_memory.cpp` | 602 | PMM implementation |
| `virtual_memory.h` | 158 | VMM public API, address space layout constants, PTE flag definitions |
| `virtual_memory.cpp` | 724 | VMM implementation |
| `heap.h` | 64 | Kernel heap public API declarations |
| `heap.cpp` | 506 | Kernel heap implementation |

---

## address.h — Strongly-Typed Address Wrappers

### Purpose
Prevents silently mixing physical and virtual addresses by wrapping both in
distinct types. This is one of the most common OS-dev footguns.

### Types

| Type | Fields | Description |
|------|--------|-------------|
| `PhysicalAddress` | `uint64_t value` | Physical memory address |
| `VirtualAddress` | `uint64_t value` | Virtual memory address |
| `PageTable` | `PhysicalAddress pml4` | Wraps the physical address of a PML4 |

### Design Notes
- Constructors are `constexpr explicit` — no implicit conversions.
- `operator bool()` is explicit — prevents accidental use in arithmetic.
- `raw()` extracts the underlying integer for hardware register writes.
- `KernelPageTable` is a sentinel (null pml4) resolved by VMM functions to the boot CR3.
- Arithmetic operators allow offset calculations without breaking type safety.

### Quality Assessment
✅ Well-designed, clean, no issues found.

---

## Physical Memory Manager (PMM)

### Purpose
Manages physical page frame allocation using a bitmap. Supports per-page
ownership tracking for process resource accounting and COW.

### Constants

| Constant | Value | Description |
|----------|-------|-------------|
| `PAGE_SIZE` | 4096 | x86-64 page size |
| `kPhysicalSpan` | 128 GiB | Physical address ceiling, including holes |
| `MAX_PHYS_PAGES` | 33,554,432 | 128GB / 4KB |
| `BITMAP_WORDS` | 524,288 | 4MB bitmap in BSS |
| `PMM_NULL_PAGE` | 0xFFFFFFFF | Linked list sentinel |
| `PMM_MAX_PIDS` | 1024 | Max simultaneous PIDs |

### Data Structures

**Bitmap** (`g_bitmap[BITMAP_WORDS]`): Bit = 0 means free, 1 means used.
In BSS (zeroed), then explicitly set to all-ones in `PmmInit()` before
selectively freeing usable regions from the boot memory map.

**PageDescriptor** (20 bytes per page):
- `next`/`prev`: doubly-linked list indices within a PID's page list
- `pid`: owning PID
- `tag`: `MemTag` value (KernelData, Heap, PageTable, UserData, etc.)
- `refCount`: 32-bit frame reference count (0=untracked, 1=exclusive, 2+=shared)
- `mapCount`: 32-bit count of present user PTEs, maintained atomically

**PidList** (per PID): head/tail indices + page count.

### Functions

| Function | Signature | Contract |
|----------|-----------|----------|
| `PmmInit` | `(const BootProtocol*)` | Must be called first. Builds bitmap from memory map. Marks low 1MB, kernel image, framebuffer, and boot data as used. |
| `PmmEnableTracking` | `()` | Call after HeapInit(). Allocates PageDescriptor array via VmmAllocPages. Backfills all used pages to KernelPid. |
| `PmmAllocPage` | `(MemTag, uint16_t pid) → PhysicalAddress` | Single page allocation. Uses search hint for O(1) average case. Returns null on OOM. |
| `PmmAllocPages` | `(count, MemTag, pid) → PhysicalAddress` | Contiguous allocation. Linear scan for free run. Returns null if no run found. |
| `PmmFreePage` | `(PhysicalAddress)` | Free one page. No-op on null/unaligned/OOB/already-free. Respects refcount: shared pages are just decremented. |
| ~~`PmmSetOwner`~~ | — | Removed (was dead code). |
| `PmmGetTag` | `(PhysicalAddress) → MemTag` | Read-only tag query. No lock held (acceptable for single-word reads). |
| `PmmGetPid` | `(PhysicalAddress) → uint16_t` | Read-only PID query. Same note. |
| `PmmRefPage` | `(PhysicalAddress)` | Increment COW refcount. Legacy pages (refCount=0) jump to 2. Overflow fails loudly; references never silently saturate. |
| `PmmUnrefPage` | `(PhysicalAddress)` | Decrement refcount. If last ref (0 or 1), actually frees the page. |
| `PmmGetRefCount` | `(PhysicalAddress) → uint32_t` | Read current refcount. |
| `PmmKillPid` | `(uint16_t pid)` | Free all pages owned by PID. No-op for KernelPid. Handles COW: shared pages are decremented, exclusive pages freed. |
| `PmmFreeByTag` | `(uint16_t pid, MemTag tag)` | Free pages matching specific tag. Inline list surgery (doesn't use ListRemove helper). |
| `PmmEnumeratePid` | `(pid, callback, ctx)` | Walk PID's page list, call callback for each. |
| `PmmDumpPidStats` | `()` | Print per-PID page counts to serial. |
| `PmmGetFreePageCount` | `() → uint64_t` | Return free page count. |
| `PmmGetTotalPageCount` | `() → uint64_t` | Return total tracked page count. |

### Locking
All mutating operations hold `g_pmmLock` (SpinLock, interrupt-disabling).
Read-only queries (`PmmGetTag`, `PmmGetPid`, `PmmGetRefCount`) do NOT hold
the lock. This is generally safe for single-field reads but not for atomic
multi-field consistency.

### Known Issues
- **~~BRO-080~~**: `PmmSetOwner()` — removed (was dead code).
- `PmmFreeByTag` does inline list surgery instead of using `ListRemove`, duplicating
  logic. Should use the helper for consistency.
- `PmmGetTag`/`PmmGetPid` don't hold the lock. Safe for reads but could return stale
  data under concurrent modification. Acceptable for current use (diagnostics).
- `refCount` is `uint8_t` — max 255 sharers. Sufficient for current workload but
  would overflow if a page is shared across 256+ processes.

### Design Decision (BRO-179): TLB-barrier frame-free quarantine

**Status:** the durable fix for the stale-TLB sub-case of SIG1. Replaces the
earlier rate-based (FIFO-depth) quarantine stopgap, which could be outrun at high
free throughput (see history below).

**The bug (SIG1 / BRO-179, BRO-176 family).** Under heavy `fork`+`pthread`+
`exit_group` churn (the `schedstress` reproducer), a physical frame was freed
and immediately re-issued to a *different domain* (e.g. a user data page recycled
into a kernel page table) while a stale **TLB** entry for its previous life still
existed on a remote CPU. Captured red-handed as a deterministic **reserved-bit
#PF in `VmmGetPte`**: a freshly-allocated, zeroed page-table frame already
contained a "present" garbage PTE — user data written through the stale TLB entry
after the frame was zeroed. The same root also surfaces as userspace reads of
kernel-heap free-poison `0xDFDFDFDF` (the original SIG1 symptom). This is
**freed-while-mapped cross-domain frame reuse** via a stale remote-CPU TLB entry
(the PTE itself is already cleared at the point of free — the reverse-map
diagnostic found no live PTE; only a cached translation survives).

**The invariant.** A freed frame is not returned to the allocatable pool until
**every online CPU has performed a full, unconditional TLB flush (CR3 reload)
after the free**. `CR4.PGE` is off, so any `mov cr3` evicts all non-global
entries. Once every CPU has flushed since a frame was unmapped, no CPU can hold a
stale translation for it, so it is safe to reissue to any domain.

**The mechanism (passive TLB-epoch barrier + throttled batch drain).**
`PmmFreePage` / `PmmUnrefPage` / `PmmKillPid` / `PmmFreeByTag` no longer return a
frame to the allocatable pool immediately. A retired frame is pushed onto a
**descriptor-linked quarantine list** (`RetireFrameLocked`, under `g_pmmLock`,
threaded through each `PageDescriptor.next` — zero extra storage, O(1), no fixed
capacity); it stays bitmap-`USED` so the allocator skips it. A single dedicated
kernel thread (`PmmDrainThread`, started by `PmmStartDrainThread()` after the
scheduler is up — it MUST be enqueued via `SchedulerAddProcess`, the omission of
which silently disabled the barrier for a long time) does the release:

1. It sleeps a short interval (~4ms), then splices out the **entire** accumulated
   list in O(1) under `g_pmmLock` and drops the lock.
2. It calls `TlbFlushAllCpusBarrier()` (apic.cpp) — the passive epoch barrier
   (below) — once for the whole batch.
3. After the barrier returns, every frame in the batch was freed *before* the
   barrier, so every CPU has flushed since each frame's free. The drainer
   re-acquires `g_pmmLock` and releases the whole list back to the pool.

Frames freed *during* the barrier accumulate on a fresh list and ride the **next**
drain — correct, because the barrier that frees a frame must have started after
that frame's free.

**The barrier — passive TLB epoch (apic.cpp).** The first implementation used an
all-CPU IPI: the drainer held `g_tlbRequest.lock`, IPI'd every CPU and spun for
ACKs. That **deadlocked** once the drainer actually ran: a target CPU spinning
`IF=0` on that same lock to start its *own* shootdown can never service the
barrier IPI, so it never ACKs (a true circular deadlock if it also holds
`g_vmmLock`/`g_pmmLock`). Normal per-AS shootdowns avoid this because they target
only CPUs whose `CR3 == targetCr3` (in user mode, `IF=1`), never CPUs spinning
in-kernel on the lock. The all-CPU barrier broke that assumption. The replacement
is lock-free and passive:

- A global `g_tlbEpoch` is bumped by the drainer when it wants to release a batch.
- Every CPU, at its LAPIC timer tick (`IF=1` safe point), runs
  `TlbEpochFlushLocal()`: if behind, it does a full `mov cr3` reload (a serializing
  full flush — see the invariant; verified `CR4.PGE` is **off**, asserted at the
  first barrier so it fails loud if PGE is ever enabled) and publishes the epoch it
  flushed with a release store.
- The drainer flushes itself, then spins holding **no lock** until every online
  CPU has published `>= target`, then returns. Generous timeout → **panic** (fail
  loud; never release an un-flushed frame). Deadlock-free by construction: the
  drainer holds no lock while waiting, so no CPU can be blocked on it; every CPU
  reaches its timer tick within a bounded time of leaving any `IF=0` section.

**Why throttle + one barrier per batch.** Each epoch bump forces *every* CPU to
reload CR3 (full TLB flush) at its next tick. Bumping per small batch makes all
CPUs flush almost continuously — TLBs never warm, and at 64 CPUs throughput
collapses (the LAPIC tick rate itself craters). Accumulating ~4ms of frees and
releasing them behind **one** barrier amortizes the system-wide flush over many
frees. A freed frame waits at most ~4ms + one barrier before reuse.

**No bypass.** A retired frame is *only* ever released by the drainer, *after* a
barrier — there is no early-release path. A liveness guard panics if the
quarantine list grows past half of RAM (the drainer is wedged) rather than
silently exhausting memory or bypassing the barrier — a privesc-class invariant
fails loud. (`MaxKernelPTs` in the bootloader was also raised so the kernel's
larger BSS — the reflog/bitmap — is fully mapped; it now fails loud if exceeded.)

**Real-HW note.** A CPU in deep idle without ARAT can stop its LAPIC timer and
never advance its epoch → the drainer would time out. On KVM the periodic LAPIC
timer fires through `hlt`, so the timer backstop suffices; a fire-and-forget nudge
IPI on epoch bump (to wake such CPUs promptly) is a documented follow-up for bare
metal.

**Tradeoffs / limitations (accepted):**
- Holds freed frames out of circulation transiently (buffer + overflow) until the
  next drain — negligible vs installed RAM; the drainer keeps the held set small.
- The barrier evicts already-**cached** stale translations. It does not, by
  itself, save a frame freed while a still-**valid** PTE points at it (a CPU could
  re-walk and re-cache after the flush). That would be a separate refcount-/
  PTE-teardown bug; the reflog + reverse-map diagnostics would surface it. The
  proven BRO-179 root cause is the *stale-TLB* case (PTE already cleared, only a
  remote cached entry survives), which this closes — see Root Cause below.
- Toggle: `g_quarantineOn` (default true). Set false to restore immediate-reuse
  for A/B testing.

**Root cause (proven 2026-06, BRO-179).** Forensic capture (per-alloc/free
callstacks in the PMM reflog + a lock-free fault-time frame-history dump) named
it: `VmmFreePages` (virtual_memory.cpp) frees a **kernel** page from the *shared*
`KernelPageTable` but only issues a **local** `invlpg`, never a cross-CPU
shootdown. Other CPUs keep a stale kernel-VA→frame translation; when the frame is
recycled to a user process, a stale kernel mapping on another CPU writes through
it and corrupts the new owner (observed: a user process loads a `-16` pointer and
#PFs; or `0xDFDFDFDF` heap poison appears in a live `Process` struct). The
per-frame `mapCount` leak detector was structurally blind to this because it only
counts **user** PTEs, not kernel mappings; refcounts were always clean (not a
UAF). About eight other VMM paths use the same local-only `invlpg`
(virtual_memory.cpp lines ~193, 297, 320, 354, 373, 428, 447, 505), so it is a
*class* bug — which is why the fix gates frame **reuse** (covering all of them at
once) rather than adding a shootdown to one call site.

**History.** A first stopgap was a *rate-based* FIFO quarantine (release after
`DEPTH` further frees); it held at 8 CPUs but was **outrun at 64 CPUs** because
the grace period is a function of free *rate*, not a proven TLB epoch. It was
replaced by this all-CPU barrier drain. The barrier's *first* form still had a
**safety-valve bypass** (release-early when the buffer filled), which let ~1-in-6
64-CPU `schedstress` runs still corrupt a frame; the overflow list above closes
that last hole so no frame is ever reused without a barrier.

---

## Virtual Memory Manager (VMM)

### Purpose
Manages x86-64 4-level page tables, provides VMALLOC and module-space bump
allocators, and handles per-process user page table lifecycle.

### Address Space Layout

| Range | PML4 Index | Purpose |
|-------|-----------|---------|
| `0x0000_0000_0000_0000..0x0000_0000_0000_FFFF` | 0 | NULL guard (64KB, unmapped) |
| `0x0000_0000_4000_0000..0x0000_7FFF_FFFF_FFFF` | 0-255 | User space |
| `0xFFFF_8000_0000_0000..0xFFFF_80FF_FFFF_FFFF` | 256 | Direct physical map (16GB, 2MB pages) |
| `0xFFFF_C000_0000_0000..+32GB` | 384 | VMALLOC region |
| `0xFFFF_C080_0000_0000..+508GB` | 385 | Kernel heap |
| `0xFFFF_FFFF_9000_0000..+256MB` | 511 | Module space |
| `0xFFFF_FFFF_8000_0000..0xFFFF_FFFF_FFFF_FFFF` | 511 | Kernel image |

### PTE Encoding
Bits [51:12] = physical address. Bits [11:0] = hardware flags. Custom fields:
- Bits [11:9] = MemTag (3 bits, 8 values)
- Bit 52 = COW bit (page was writable, now read-only shared)
- Bits [62:53] = PID (10 bits, max 1024)
- Bit 63 = NX (no-execute)
- Bit 62 = VMM_FORCE_MAP (internal flag, stripped before PTE write)

### Functions

| Function | Signature | Contract |
|----------|-----------|----------|
| `VmmInit` | `(boot)` | Builds and verifies the direct map at PML4[256], then publishes high RAM to the PMM. |
| `VmmMapPage` | `(PageTable, VirtualAddress, PhysicalAddress, flags, MemTag, pid) → bool` | Map single 4KB page. Rejects < VIRTUAL_NULL_GUARD (unless VMM_FORCE_MAP). Creates intermediate page tables as needed. Returns false on failure. |
| `VmmUnmapPage` | `(PageTable, VirtualAddress)` | Clear PTE, issue INVLPG. No-op if not present. |
| `VmmVirtToPhys` | `(PageTable, VirtualAddress) → PhysicalAddress` | Walk page table, return physical address (including page offset). Null if unmapped. |
| `VmmGetPte` | `(PageTable, VirtualAddress) → uint64_t*` | Return pointer to leaf PTE. Null if not present. |
| `VmmAllocPages` | `(pageCount, flags, MemTag, pid) → VirtualAddress` | Bump-allocate from VMALLOC region. Maps backing physical pages. Full rollback on failure. Registers in allocation table. |
| `VmmAllocKernelStack` | `(pageCount, MemTag, pid) → VirtualAddress` | Like VmmAllocPages but with guard pages. Returns base of usable region. Layout: [guard][usable*N][guard]. |
| `VmmFreeKernelStack` | `(VirtualAddress, pageCount)` | Delegates to VmmFreePages. Guard page VA is leaked (acceptable for long-lived stacks). |
| `VmmAllocModulePages` | `(pageCount, flags, MemTag, pid) → VirtualAddress` | Bump-allocate from MODULE region. Same pattern as VmmAllocPages. |
| `VmmFreePages` | `(VirtualAddress, pageCount)` | Free physical pages and clear PTEs. Clears allocation registry. |
| `VmmKillPid` | `(uint16_t pid)` | Free all VMALLOC allocations for PID, then call PmmKillPid. |
| `VmmCreateUserPageTable` | `() → PageTable` | Allocate PML4, zero user half, copy kernel upper half (PML4[256..511]). |
| `VmmDestroyUserPageTable` | `(PageTable)` | Recursively free all page table pages in user half. Uses PmmUnrefPage for leaf data pages (handles COW). |
| `VmmKernelMarkReadOnly` | `(VirtualAddress, size) → bool` | Clear VMM_WRITABLE on a range of kernel pages. Used to harden dispatch tables after init. |
| `VmmSwitchPageTable` | `(PageTable)` | Write CR3, flush TLB. |

The loader guarantees an identity mapping through 4 GiB for bootstrap
allocations. The kernel builds the direct map through the highest
tracked address or early framebuffer, rounded to 2 MiB. It uses 1 GiB
leaves where the CPU supports them and keeps the low 4 GiB and the
framebuffer's cache-transition block split into 2 MiB leaves. It checks
the installed map before admitting high free pages. The 128 GiB
physical span and PMM bitmap cap remain aligned with the loader.

Unconstrained RAM allocators prefer high memory. The bounded PMM path
guarantees the complete run ends within the device's address range.
xHCI without AC64, the ASMedia quirk, the shared xHCI reserve, AHCI
without S64A, and HDA use a 4 GiB limit. The NVIDIA GSP system-memory
allocations retain their 39-bit bounds and the flush page stays below
4 GiB. The Glass CE's 16 GiB aperture is GPU-local VRAM. It does not
limit the system-memory direct map.


### Locking
- `g_kernelPtLock`: Protects kernel page table walks with `create=true`.
- `g_userPtLock`: Protects ALL user page table walks. Single global lock — correct
  but sub-optimal for SMP. Per-tgid locking noted as future optimization.
- `g_vmmLock`: Protects VMALLOC/module bump allocators and allocation registry.

### Known Issues / Observations
- **Bump allocators never reclaim**: VMALLOC and module-space are bump-only. Freed
  pages release physical memory but the virtual range is never reused. With a 32GB
  VMALLOC region this is practically fine, but module space (256MB) could exhaust
  under heavy module load/unload cycles.
- **Allocation registry is 1024 static slots**: No warning when full — the allocation
  just isn't tracked. `FindFreeSlot` returns null and the allocation succeeds but
  is invisible to `VmmGetAllocation`/`VmmKillPid` VMALLOC scan.
- **2MB page splitting** in `WalkToPtr`: Correctly implemented with full TLB flush of
  the 2MB range. Good defensive code.
- **VmmVirtToPhys** includes page offset in result (`| (virtAddr & 0xFFF)`) — correct
  for byte-level translation, documented implicitly.
- **`ZeroPageIdentity`** is only safe during early init before identity map is modified.
  No runtime check enforces this — relies on caller discipline.

---

## Kernel Heap

### Purpose
Dynamic kernel memory allocation (`kmalloc`/`kfree`/`krealloc`). Boundary-tag
allocator with first-fit search, auto-expansion, poison fill, and integrity checking.

### Constants

| Constant | Value | Description |
|----------|-------|-------------|
| `HEADER_MAGIC` | `0xB10CBEEF` | Block header sentinel |
| `FOOTER_MAGIC` | `0xB10CBEE2` | Block footer sentinel |
| `ALIGN` | 64 | All allocations 64-byte aligned |
| `INITIAL_PAGES` | 256 | 1MB initial heap |
| `EXPAND_PAGES` | 256 | 1MB expansion increments |
| `HEAP_VIRT_BASE` | `0xFFFFC08000000000` | PML4[385] |
| `HEAP_VIRT_MAX` | `0xFFFFC0FF00000000` | 508GB max |
| `POISON_ALLOC` | `0xCD` | Fresh allocation fill |
| `POISON_FREE4` | `0xDFDFDFDF` | Freed memory fill (32-bit pattern) |

### Block Layout
```
[BlockHeader: 64B]  magic, size, free, padding
[User data]         64-byte aligned
[BlockFooter: 64B]  size, magic, padding
```
Total overhead per block: 128 bytes (HEADER_SIZE + FOOTER_SIZE).
Minimum block size: 192 bytes (OVERHEAD + ALIGN).

### Functions

| Function | Signature | Contract |
|----------|-----------|----------|
| `HeapInit` | `()` | Must call after VmmInit(). Maps 1MB at HEAP_VIRT_BASE. Creates one large free block. |
| `kmalloc` | `(uint64_t size) → void*` | First-fit, 64B-aligned. Returns null on 0 or failure. Auto-expands on exhaustion (one retry). Optional runtime poison-fill and free-poison spot check (default off). |
| `kfree` | `(void* ptr)` | Validates header magic. No-op on null or already-free. Coalesces with adjacent free blocks in both directions. Poison-fills on free when enabled. |
| `krealloc` | `(void* ptr, uint64_t newSize) → void*` | In-place if block is large enough. Otherwise alloc+copy+free. Null ptr → kmalloc. Zero size → kfree+null. |
| `HeapFreeBytes` | `() → uint64_t` | **⚠️ BUG (BRO-076): returns inflated values due to g_freeBytes tracking drift.** |
| `HeapCheckIntegrity` | `() → bool` | Walk all blocks, verify magic/size consistency. Holds `g_heapLock` during walk. |
| `HeapSetPoison` | `(bool enable)` | Runtime alloc/free poison, default off. Enabling reseeds free blocks under the heap lock; live data is preserved. Shell/debug command: `heap poison on\|off`. |
| `HeapGetStats` | `(HeapStats* out)` | Snapshot heap state. Takes lock internally. Thread-safe. |
| `HeapDumpStats` | `()` | Print stats to serial. |

### Locking
`g_heapLock` (SpinLock) protects all heap metadata. Held during the entire
kmalloc search and kfree coalesce. Never held across a sleep (spinlock =
interrupt-disabling).

### Known Issues
- **BRO-076**: `g_freeBytes` tracking is broken — inflates monotonically with
  splits. The alloc path double-counts the remainder block's contribution without
  removing the original block's contribution. Diagnostic-only impact.
- **BRO-079**: `HeapCheckIntegrity` doesn't hold `g_heapLock` — can see torn state.
- **ExpandHeap walks entire heap** to find the last block: O(n_blocks). Could be
  optimized by maintaining a tail pointer. Not a correctness issue.
- **krealloc doesn't try in-place expansion** by coalescing with the next free block.
  Always falls back to alloc+copy+free if the current block is too small. This is
  correct but wasteful for hot realloc patterns.
- **First-fit search** can fragment the heap under adversarial allocation patterns.
  Acceptable for a kernel heap with relatively few allocation sizes.
- **BlockHeader/BlockFooter are 64 bytes each** (mostly padding). This wastes memory
  but simplifies alignment — every block boundary is 64-byte aligned without extra
  logic. The 128B overhead means small allocations (1–64 bytes) have 67–100% overhead.

---

## Cross-Cutting Observations

1. **Init ordering is critical**: PmmInit → VmmInit → HeapInit → PmmEnableTracking.
   This is documented in each header but not enforced programmatically.
2. **Memory leak path on process exit**: `VmmKillPid` frees VMALLOC allocations (kernel
   stacks, etc.), then `PmmKillPid` frees the PID's tracked physical pages. User page
   tables are freed via `VmmDestroyUserPageTable` in process.cpp. This three-step
   teardown is correct but fragile — if a page is allocated by the kernel on behalf of
   a user process but tagged KernelPid, it won't be freed when the process exits.
3. **No ASLR**: User space addresses, kernel VMALLOC, and module loading are all
   deterministic (bump allocators from fixed bases). Not a concern for a hobby OS but
   worth noting.
4. **Direct map cap**: 16GB direct physical map. If QEMU is given >16GB RAM, pages above
   the direct map will fault when the kernel tries to write them via `PhysToVirt()`.
   A comment in VmmInit notes this must be >= QEMU -m size.


## Heap diagnostic checkpoint (2026-10-16)

Some observations above describe older implementations: allocation now subtracts
an original free block before adding its split remainder, and integrity checks
hold the heap IRQ lock. Runtime poison is disabled by default.

Use `heap timing on`, `heap timing reset`, `heap timing status`, and
`heap timing off` through the shell or VM debug channel. Enable preserves prior
counts; reset clears counts while preserving enabled state. Reports include
allocation/free/reallocation counts, examined allocation headers, expansion
attempts, IRQ-disabled lock wait cycles and lock hold cycles. Timestamps use raw
serialized TSC units. Aggregate totals cover all CPUs and are not wall-clock
percentages. Off preserves counters; normal off-path allocation avoids timestamp
reads. Formatting copies a snapshot under the lock and formats after unlocking.
Avoid screenshot/debug tools that pause all CPUs while collecting these timings.

Standalone memory tests run on real QEMU CPU/page tables using
`BROOK_STANDALONE_TEST`; `BROOK_HOST_TEST` alone selects userspace stubs. The
standalone flag retains scheduler/quarantine stubs while restoring CR3, direct
map, invalidation and IRQ instructions. The real heap test covers IF-disabled
preservation, timing state, expansion and oversized request rejection.

Boundary-tag sizes remain uint32. Requests above `0xffffff40` payload bytes are
rejected before mapping. Coalescing skips sums that cannot be represented, and
page-rounded expansions can be represented as two blocks. Partial expansion
failure detaches installed leaves and releases their frames without publishing a
new heap extent; empty intermediate page tables remain reusable kernel state.


The current allocator divides each of 32 floor-log2 groups into 16 free-block
bins, with a group bitmap and one sub-bin bitmap per group. A request tries its
own bin's head, then the lowest guaranteed fitting larger bin. If none exists,
it scans the remainder of its partially covered bin before expanding or failing.
It does not visit allocated blocks or skip a usable fit when no larger bin exists.
Removing a block precedes any size change; split remainders and final coalesced
blocks are inserted once. Expansion locates the physical tail through its footer.
Links occupy previously unused header padding and stay outside poisoned payload.
This removes the old first-fit/live-block and expansion-tail scans described above;
The partial-bin fallback can still examine several free blocks.

`HeapCheckIntegrity` validates physical tags, alignment and free-byte accounting,
then validates classes, bitmap, backlinks and exact free-block membership using a
temporary header-padding visitation mark while holding the heap lock. It is a
slow diagnostic, not part of ordinary allocation timing.
