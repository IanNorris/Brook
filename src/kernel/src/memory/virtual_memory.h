#pragma once
#include "kernel_alias_probe.h"

#include <stdint.h>
#include "address.h"
#include "mem_tag.h"
#include "pmm_accounting.h"
#include "../task_capacity.h"

namespace brook {
//
// Address space layout:
//   0x0000_0000_0000_0000..0x0000_0000_3FFF_FFFF  NULL GUARD — always unmapped (1GB)
//   0x0000_0000_4000_0000..0x0000_7FFF_FFFF_FFFF  User space (future, starts at 1GB)
//   0x0000_0000_0000_0000..0x0000_00FF_FFFF_FFFF  Bootloader identity map (transition)
//   0xFFFF_C000_0000_0000..0xFFFF_C07F_FFFF_FFFF  VMALLOC region (PML4[384])
//   0xFFFF_C080_0000_0000..0xFFFF_C0FF_0000_0000  Kernel heap (PML4[385])
//   0xFFFF_FFFF_8000_0000..0xFFFF_FFFF_FFFF_FFFF  Kernel image (PML4[511])
//
// Null guard: VmmMapPage refuses any mapping below VIRTUAL_NULL_GUARD.

static constexpr uint64_t VIRTUAL_NULL_GUARD = 64 * 1024; // 64KB

// User mappings end one page below the canonical limit, as on Linux. Code in
// that page could end exactly at 2^47; the saved return address is then not
// canonical, and SYSRET or IRETQ (also after an interrupt) faults in the kernel.
static constexpr uint64_t VIRTUAL_USER_END = 0x0000800000000000ULL - 4096;

// Page flag bits (match x86-64 PTE format).
static constexpr uint64_t VMM_PRESENT      = (1ULL << 0);
static constexpr uint64_t VMM_WRITABLE     = (1ULL << 1);
static constexpr uint64_t VMM_USER         = (1ULL << 2);
static constexpr uint64_t VMM_WRITE_THRU   = (1ULL << 3);  // PWT — write-through caching
static constexpr uint64_t VMM_CACHE_DISABLE = (1ULL << 4); // PCD — disable caching (uncacheable)
// Bit7 is PAT on a 4KiB leaf, PS on ancestors. Never copy it across levels.
static constexpr uint64_t VMM_ACCESSED = (1ULL << 5);
static constexpr uint64_t VMM_DIRTY = (1ULL << 6);
static constexpr uint64_t VMM_LEAF_PAT = (1ULL << 7);
static constexpr uint64_t VMM_LEAF_CACHE_MASK = VMM_WRITE_THRU | VMM_CACHE_DISABLE | VMM_LEAF_PAT;
static constexpr uint64_t VMM_NO_EXEC      = (1ULL << 63); // requires EFER.NXE
static constexpr uint64_t VMM_FORCE_MAP    = (1ULL << 62); // bypass null guard (SMP trampoline)

// PTE available-bit encoding for ownership tracking.
static constexpr uint64_t PTE_TAG_SHIFT  = 9;
static constexpr uint64_t PTE_TAG_MASK   = (0x7ULL   << PTE_TAG_SHIFT);
static constexpr uint64_t PTE_COW_BIT    = (1ULL << 52); // COW: page was writable, now RO-shared
// Bit 8 is software-only while PRESENT=0. User leaves never use GLOBAL. A
// hidden leaf retains its frame reference/map count but grants no CPU access.
static constexpr uint64_t PTE_HIDDEN_BIT = (1ULL << 8);
inline bool VmmLeafBacked(uint64_t leaf) { return (leaf & (VMM_PRESENT | PTE_HIDDEN_BIT)) != 0; }
static constexpr uint64_t PTE_PID_SHIFT  = 53;
static constexpr uint64_t PTE_PID_MASK   = (0x3FFULL << PTE_PID_SHIFT); // 10-bit inline owner tag; all ones selects an exact sidecar entry
static constexpr uint64_t PTE_PID_CAPACITY = (PTE_PID_MASK >> PTE_PID_SHIFT) + 1;
static constexpr uint64_t PTE_OWNER_ESCAPE = PTE_PID_CAPACITY - 1;
// The last inline value escapes to exact, table-scoped owner metadata.

// Base of the VMALLOC virtual address region.
static constexpr uint64_t VMALLOC_BASE  = 0xFFFFC00000000000ULL;
static constexpr uint64_t VMALLOC_SIZE  = 32ULL * 1024 * 1024 * 1024; // 32GB

// Direct physical map: all physical RAM mapped here by the bootloader (2MB pages).
#if defined(BROOK_HOST_TEST) && !defined(BROOK_STANDALONE_TEST)
// Hosted VMM tests use aligned host allocations as physical frames.
static constexpr uint64_t DIRECT_MAP_BASE = 0;
#else
static constexpr uint64_t DIRECT_MAP_BASE = 0xFFFF800000000000ULL;
#endif

// Convert between physical and direct-map virtual addresses.
inline VirtualAddress  PhysToVirt(PhysicalAddress phys) { return VirtualAddress(DIRECT_MAP_BASE + phys.raw()); }
inline PhysicalAddress VirtToPhys(VirtualAddress virt)  { return PhysicalAddress(virt.raw() - DIRECT_MAP_BASE); }

// Module-space region: within the kernel's ±2GB window for R_X86_64_32S relocations.
static constexpr uint64_t MODULE_BASE  = 0xFFFFFFFF90000000ULL;
static constexpr uint64_t MODULE_SIZE  = 256ULL * 1024 * 1024; // 256 MB

// Record of a single VmmAllocPages call — for diagnostics and ownership tracking.
struct VmmAllocation
{
    uint64_t virtBase;    // virtual base address (0 = unused slot)
    uint64_t pageCount;
    MemTag   tag;
    uint16_t pid;
};

// End of the direct physical map (0 before VmmInit). Lock-free; fault paths
// use it to bound page-table walks through a possibly bad root.
uint64_t VmmDirectMapEnd();

// Initialise the VMM. Must be called after PmmInit().
struct BootProtocol;
bool VmmInit(const BootProtocol* boot);
// Call immediately after VmmInit, before heap/TTY/AP startup. Failures retain
// original mappings. First implementation accepts Intel PAT/MTRR only.
void VmmInitFramebufferMemory(const BootProtocol* boot);
#if defined(BROOK_NV_GSP) && defined(BROOK_NV_DISPLAY)
bool VmmNvBar1WriteCombining(uint64_t bar1);
void VmmPrepareNvStaticBar1(const BootProtocol* boot);
bool VmmNvStaticBar1Ready(uint64_t bar1);
bool VmmNvStaticBar1Prepared(uint64_t bar1);
bool VmmNvBar1DisplayAlias(uint64_t bar1, uint64_t offset, uint64_t bytes);
#endif
bool VmmFramebufferWriteCombining();
bool VmmFramebufferCacheFlags(uint64_t physical,uint64_t bytes,uint64_t& flags);
// Shared HHDM alias for framebuffers within the 16GiB direct map, otherwise 0.
uint64_t VmmFramebufferMapping(uint64_t physical, uint64_t bytes);
#ifdef BROOK_HOST_TEST
void VmmHostSetKernelRoot(PageTable root,uint64_t directMapEnd=0);
#ifndef BROOK_STANDALONE_TEST
// Invalidation observer receives a VA for INVLPG, or zero for a root reload.
void VmmHostConfigureDetachTlb(uint64_t cr3,uint64_t cr4,
                               void (*invalidate)(uint64_t,void*),void* context);
#endif
bool VmmHostUsesKernelPtLock(PageTable root,VirtualAddress address);
#ifndef BROOK_STANDALONE_TEST
bool VmmHostOwnerSlotPresent(PageTable root,VirtualAddress address);
void VmmHostInjectMoveAccessBits(uint64_t bits);
#endif
#endif

// ---------------------------------------------------------------------------
// Page table operations — all take an explicit PageTable parameter.
// Pass KernelPageTable for kernel-space operations.
// ---------------------------------------------------------------------------

// Map a single 4KB page.
// Returns false on null-guard violation or page table allocation failure.
bool VmmMapPage(PageTable pt, VirtualAddress virtAddr, PhysicalAddress physAddr,
                uint64_t flags,
                MemTag tag = MemTag::KernelData, uint16_t pid = KernelPid);

// Publish only into an absent 4KB leaf, under the page-table lock. On Mapped,
// the caller transfers its existing frame reference to the PTE. On every other
// outcome it retains that reference. Occupied leaves/ancestors are unchanged,
// including large leaves. Allocation failure may leave empty intermediate tables
// owned by pt, but does not promote existing ancestor permissions.
// Borrowed device frames remain borrowed; no physical refcount is acquired.
enum class VmmMapResult { Mapped, Occupied, OutOfMemory, InvalidAddress };
struct VmmOwnedLeaf { uint64_t raw; uint16_t owner; };
VmmMapResult VmmTryMapPage(PageTable pt, VirtualAddress virtAddr,
                           PhysicalAddress physAddr, uint64_t flags,
                           MemTag tag = MemTag::KernelData, uint16_t pid = KernelPid,
                           bool accessible = true);

// Atomically detach a present 4KB leaf and return its complete PTE. Its frame
// reference (if managed by the caller) transfers to the caller WITHOUT unref.
// Keep it until remote TLB acknowledgement, then retire it according to the
// mapping's ownership: ordinary managed frames are unref'd, borrowed device or
// memfd frames are not. Zero means no present 4KB leaf (large leaves untouched).
uint64_t VmmDetachPage(PageTable pt, VirtualAddress virtAddr);
// Conditional detach for rollback; a replacement frame is left untouched.
uint64_t VmmDetachPageIfMatches(PageTable pt, VirtualAddress virtAddr, PhysicalAddress expected);
// Capture owner and raw PTE together under the page-table lock. The raw-only
// wrappers above are for callers that never restore the detached mapping.
VmmOwnedLeaf VmmDetachOwnedPage(PageTable pt, VirtualAddress virtAddr);
VmmOwnedLeaf VmmDetachOwnedPageIfMatches(PageTable pt, VirtualAddress virtAddr, PhysicalAddress expected);
PhysicalAddress VmmLeafPhysical(uint64_t leaf);
// Atomic raw/owner snapshot, including hidden leaves. Does not pin the frame.
VmmOwnedLeaf VmmReadOwnedLeaf(PageTable pt, VirtualAddress address);
uint64_t VmmReadLeaf(PageTable pt, VirtualAddress address); // locked value snapshot, including hidden leaves
// Diagnostic only: two kernel-root aliases of one aligned physical page.
// Does not inspect MTRRs, other address spaces/aliases or access device bytes.
bool VmmInspectKernelAliases(uint64_t physical,KernelAliasMapping& identity,KernelAliasMapping& direct);
// Locked diagnostic page-table walk for a kernel virtual address.
bool VmmInspectKernelAddress(uint64_t address,KernelAliasMapping& mapping);
#if defined(BROOK_GENERIC_INSTALL)
// Compare through the active supervisor alias, under the kernel page-table
// lock. The caller supplies the expected physical frame of the boot image.
bool VmmCompareBootKernelPage(uint64_t address, uint64_t physical,
                              const uint8_t* expected, size_t bytes, bool& equal);
#endif
// Kernel page-table critical section for device MMIO through the direct map.
// Enter acquires the kernel page-table lock with interrupts disabled and
// returns the saved RFLAGS; Exit releases the lock and restores that state.
// While held, no kernel mapping can change, so a direct-map alias audited
// inside the section stays valid until Exit. A caller may Exit and re-Enter
// (for example to sleep), but must re-audit every alias before touching the
// device again. Callers must not nest or call other Vmm locking functions.
// The call site is recorded for lock diagnostics, as IrqSpinLockAcquire does.
uint64_t VmmKernelPtCriticalEnter(const char* file=__builtin_FILE(),uint32_t line=__builtin_LINE());
void VmmKernelPtCriticalExit(uint64_t irq);
// Run f() inside one critical section and return its result.
template<class F> bool VmmWithKernelPtCritical(F f,const char* file=__builtin_FILE(),uint32_t line=__builtin_LINE()) {
    const uint64_t irq=VmmKernelPtCriticalEnter(file,line);
    const bool ok=f();
    VmmKernelPtCriticalExit(irq);return ok;
}
// Requires the critical section. Walks the kernel root for the identity and
// direct-map aliases of an aligned physical page, and the active root for its
// direct-map alias. False unless the active root is the kernel root and every
// walk succeeds; walks after the first failure leave their outputs unchanged.
bool VmmKernelPtAuditPage(uint64_t page,KernelAliasMapping& identity,KernelAliasMapping& direct,KernelAliasMapping& current);
// Clear only Accessed on an expected present user 4 KiB, non-COW leaf. No
// ownership/reference change. Caller stabilizes its mapping under AS.mutation
// and must acknowledge a TLB invalidation before relying on a new cold sample.
// False includes already-cold, absent/hidden, huge and mismatched leaves.
bool VmmClearAccessedIfMatches(PageTable,VirtualAddress,PhysicalAddress expected);
// Visit only allocated user page tables intersecting [begin,end), never each
// virtual page of an empty reservation. Huge user leaves are unsupported and
// cause false before any mutation. Detach preflights capacity under the same
// PT lock as the removal, then calls retire once per leaf before clearing it.
// retire must only store tokens/inspect locked metadata: no allocation/I/O or
// reentry into VMM/AS locks. References are released by caller after shootdown.
// Owner is captured under the same lock as the raw leaf. Consumers that may
// restore a detached mapping must retain both, rather than decode raw later.
using VmmRetireLeaf = void (*)(VirtualAddress, VmmOwnedLeaf leaf, void* context);
struct VmmRangeStats {
    uint64_t backedPages = 0, hiddenPages = 0, cowPages = 0, writablePages = 0;
    uint64_t multiplyMappedPages = 0, unknownMapCountPages = 0;
    uint64_t exclusiveManagedPages = 0; // scoring estimate, not a pin or reclamation promise
    // 16 fractional bits; division uses user mapcount, not cache/staging refs.
    uint64_t proportionalUnits = 0;
    uint64_t tableEntriesVisited = 0, lockBatches = 0;
};
// Rolling read-only snapshot, skips absent subtrees and caps table visits per
// IRQ-lock hold. Caller retains the AS and stabilizes its range topology.
// Unmanaged device leaves must pass accountRam=false; borrowed memfd is RAM.
// Huge leaves are unsupported and fail with zero output.
// Single bounded table-traversal batch for pressure workers. Caller retains the
// AS and stabilizes topology for this call only. Resume by numeric next address,
// never by retaining a mapping-node/PTE pointer across unlocked batches.
bool VmmMeasureRangeStep(PageTable pt, uint64_t begin, uint64_t end,
                         bool accountRam, VmmRangeStats* stats, uint64_t* next);
bool VmmMeasureRange(PageTable pt, uint64_t begin, uint64_t end,
                     bool accountRam, VmmRangeStats* stats);
bool VmmRequireScrubRange(PageTable pt, uint64_t begin, uint64_t end);
bool VmmCountRangeLeaves(PageTable pt, uint64_t begin, uint64_t end, uint64_t* count);
// Bounded snapshot of populated addresses; caller stabilizes AS topology.
// Capacity failure never writes beyond the supplied array or changes leaves.
bool VmmCollectRangeAddresses(PageTable pt, uint64_t begin, uint64_t end,
                              uint64_t* addresses, uint64_t capacity, uint64_t* count);
// Retire callbacks capture reference ownership under the page-table lock.
// Callers release retired references only after required remote shootdown.
bool VmmDetachRange(PageTable pt, uint64_t begin, uint64_t end, uint64_t capacity,
                    VmmRetireLeaf retire, void* context, uint64_t* count);
using VmmPrivateLeafQuery = bool (*)(VirtualAddress, uint64_t leaf, void* context);
// Preserve backing and ownership through PROT_NONE. Writable private shared
// frames keep/get CoW; borrowed/shared-object leaves must return false in query.
bool VmmProtectRange(PageTable pt, uint64_t begin, uint64_t end, uint32_t protection,
                     VmmPrivateLeafQuery query, void* context, uint64_t* touched=nullptr);
// Prepare intermediate tables without changing leaves. Empty tables left by
// failure remain AS-owned. Used before a destructive fixed replacement commit.
// Preallocate any leaf-owner metadata needed by later publication.
bool VmmPrepareRange(PageTable pt, uint64_t begin, uint64_t end, uint16_t owner=KernelPid);
// Reserve future extended-owner storage for one user L1 page table. The caller
// pins the address space. Failure leaves existing leaves intact; empty
// intermediate tables may remain owned by the address space until teardown.
// This does not change the PTE or grant access.
bool VmmPrepareOwnerSidecar(PageTable pt,VirtualAddress address);
bool VmmPrepareMove(PageTable pt, uint64_t begin, uint64_t end, uint64_t destination);
bool VmmCanMoveRange(PageTable pt, uint64_t begin, uint64_t end, uint64_t destination, bool occupiedDestination);
bool VmmMoveRange(PageTable pt, uint64_t begin, uint64_t end, uint64_t destination);

// Unmap a single 4KB page. Issues INVLPG. No-op if not mapped.
void VmmUnmapPage(PageTable pt, VirtualAddress virtAddr);

// Translate virtual → physical by walking the given page table.
// Returns a null PhysicalAddress if unmapped.
// The physical address `va` maps to through a leaf entry at level `shift` (12, 21 or 30): the
// leaf's frame (bits 51..shift; a large leaf's PAT bit 12 is not address) plus va's offset.
inline uint64_t VmmLeafPhys(uint64_t entry, unsigned shift, uint64_t va)
{
    const uint64_t span = (1ULL << shift) - 1;
    return (entry & 0x000FFFFFFFFFF000ULL & ~span) | (va & span);
}
// Resolves 4 KiB, 2 MiB and 1 GiB leaves; 0 when unmapped.
PhysicalAddress VmmVirtToPhys(PageTable pt, VirtualAddress virtAddr);

// Return a pointer to the leaf PTE for a virtual address.
// Returns nullptr if the page table walk fails at any level.
uint64_t* VmmGetPte(PageTable pt, VirtualAddress virtAddr);

// Extract the MemTag encoded in a mapped page's PTE available bits.
MemTag VmmGetPageTag(PageTable pt, VirtualAddress virtAddr);

// Extract the PID encoded in a mapped page's PTE available bits. Takes the
// page-table lock; never call from a callback already holding that lock.
uint16_t VmmGetPagePid(PageTable pt, VirtualAddress virtAddr);

// ---------------------------------------------------------------------------
// Copy-on-write resolution (SMP-safe)
// ---------------------------------------------------------------------------
//
// COW has two halves that race on the same user PTE + physical refcount:
// the write-fault handler (resolves a COW page) and fork (shares a page COW).
// Both, plus munmap/mprotect, are serialized under the single user page-table
// lock (g_userPtLock) so the refcount check + PTE update is atomic. See
// BRO-155.

enum class VmmCowResult {
    NotCow,        // PTE absent or not a COW page — caller handles otherwise.
    Resolved,      // PTE made writable (copied if shared); caller must TLB-flush.
    OutOfMemory,   // shared page needed a copy but no page was free.
    InvalidOwner,  // PID cannot be represented in the PTE owner field.
};

// Resolve a write fault on a COW page for `pid`'s address space. Performs the
// refcount check, page copy (if shared) or in-place upgrade (if sole owner),
// and PTE update atomically under g_userPtLock. Does NOT issue the cross-CPU
// TLB shootdown — the caller must do that AFTER this returns, because the
// shootdown busy-waits for remote IPI ACKs and g_userPtLock is held with
// interrupts disabled (holding it across the wait would deadlock).
struct VmmCowResolution {
    VmmCowResult result;
    // Owns the displaced PTE's old reference. Only nonzero for a copied page;
    // the caller MUST unref after its remote TLB shootdown, never before.
    PhysicalAddress retired;
};
VmmCowResolution VmmCowResolveWrite(PageTable pt, VirtualAddress faultAddr, uint16_t pid);

// Commit fork's COW-share of a single leaf page atomically against the COW
// write-fault handler: downgrade the parent PTE to read-only+COW, install the
// child's read-only+COW PTE, and bump the physical page refcount — all under
// g_userPtLock. The child intermediate tables must already exist (build them
// with VmmMapPage BEFORE calling this; VmmMapPage also takes g_userPtLock and
// must not be called while it is held).
void VmmForkCommitCowShare(uint64_t* parentLeaf, uint64_t* childLeaf,
                           uint64_t childPte, PhysicalAddress srcPhys);

// ---------------------------------------------------------------------------
// VMALLOC / module allocators (always kernel page table)
// ---------------------------------------------------------------------------

// Single PMM drain worker only: snapshot detached virtual ranges before its
// all-CPU barrier, then publish them reusable after that barrier. Neither call
// performs a barrier or waits while holding an IRQ lock.
bool VmmBeginReclaim();
void VmmCompleteReclaim();
struct VmmArenaStatistics {
    uint64_t reservedPages, retiredPages, peakPages;
    uint64_t totalReservedPages, totalReclaimedPages, failedReservations;
};
VmmArenaStatistics VmmArenaReadStatistics();

// Allocate contiguous virtual pages from the VMALLOC region.
// Returns the virtual base address, or 0 on failure.
VirtualAddress VmmAllocPages(uint64_t pageCount,
                             uint64_t flags = VMM_WRITABLE,
                             MemTag tag     = MemTag::KernelData,
                             uint16_t pid   = KernelPid);

VirtualAddress VmmAllocPagesAccounted(uint64_t pageCount, uint64_t flags,
                                      MemTag tag, uint16_t pid, PmmOwner owner);

// Free pages previously allocated with VmmAllocPages.
void VmmFreePages(VirtualAddress virtAddr, uint64_t pageCount);

// Allocate a kernel stack with guard pages at both ends.
// Returns the base of the usable stack region (guard pages are unmapped).
// The virtual layout is: [guard page] [usable pages] [guard page].
// Pass the returned address and pageCount to VmmFreeKernelStack to free.
VirtualAddress VmmAllocKernelStack(uint64_t pageCount,
                                   MemTag tag     = MemTag::KernelData,
                                   uint16_t pid   = KernelPid);

// Free a kernel stack allocated with VmmAllocKernelStack.
// virtAddr is the usable base (as returned by VmmAllocKernelStack).
void VmmFreeKernelStack(VirtualAddress virtAddr, uint64_t pageCount);

// Allocate pages in the kernel module region (within ±2GB of kernel image).
VirtualAddress VmmAllocModulePages(uint64_t pageCount,
                                   uint64_t flags = VMM_WRITABLE,
                                   MemTag tag     = MemTag::Device,
                                   uint16_t pid   = KernelPid);

// Look up the allocation record for a VMALLOC address.
const VmmAllocation* VmmGetAllocation(VirtualAddress virtAddr);

// Free all virtual allocations owned by a PID, then call PmmKillPid.
void VmmKillPid(uint16_t pid);

// Count active VMALLOC allocations, optionally filtered by PID.
uint32_t VmmCountAllocations(uint16_t filterPid = 0xFFFF);

// ---------------------------------------------------------------------------
// Per-process page tables
// ---------------------------------------------------------------------------

// Create a new user-mode page table with shared kernel upper-half.
PageTable VmmCreateUserPageTable();

// Free a per-process PML4 and all intermediate page-table pages in the
// user-half (PML4[0..255]), dropping managed leaf references and map counts.
// AS teardown preserves borrowed Device leaves: detach them without dropping
// the kernel graphics owner's frame reference. Other callers keep legacy mode.
// Optional ownership query runs once per populated leaf, in ascending VA order.
// It must not allocate or perform I/O. The caller has exclusive teardown access
// and must complete remote TLB acknowledgement before releasing any leaf refs.
using VmmBorrowedLeafQuery = bool (*)(VirtualAddress, uint64_t leaf, void* context);
void VmmDestroyUserPageTable(PageTable pt, bool preserveBorrowedDevices = false,
                             VmmBorrowedLeafQuery query = nullptr, void* context = nullptr);

// Get the kernel's page table.
PageTable VmmKernelCR3();

// Mark a contiguous range of kernel virtual addresses (mapped via 4KB
// pages by the bootloader / VMM) as read-only by clearing VMM_WRITABLE
// in each PTE and invalidating the TLB. virtAddr/size must be page-
// aligned. Returns false if any page in the range is not present or
// is mapped via a 2MB hugepage (caller should split first). Intended
// for hardening static dispatch tables after one-shot init.
bool VmmKernelMarkReadOnly(VirtualAddress virtAddr, uint64_t size);

// Switch the active page table.  Writes CR3 and flushes the TLB.
void VmmSwitchPageTable(PageTable pt);

} // namespace brook
