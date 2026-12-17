#if defined(BROOK_NV_GSP) && defined(BROOK_NV_DISPLAY)
#include "../nv_bar1_pool.h"
#include "platform/hardware_ids.h"
#include "../pci.h"
#endif
#include "direct_map_limit.h"
#include "virtual_memory.h"
#if !defined(BROOK_HOST_TEST)
#include "../fault_guard.h"
#endif
#include "physical_memory.h"
#include "pte_owner_sidecars.h"
#include "pte_owner_timing.h"
#include "tsc_clock.h"
#include "serial.h"
#include "spinlock.h"
#include "vmalloc_arena.h"
#include "early_framebuffer_mapping.h"
#include "boot_protocol/boot_protocol.h"
#include "cpu.h"
#include "acpi.h"
#include "string.h"

namespace brook {
// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

static constexpr uint64_t PAGE_SIZE  = 4096;
// Physical address occupies bits [51:12] in a PTE.
// Bits [11:0] are flags, bits [62:53] are used for PID, bit 52 is COW, bit 63 is NX.
static constexpr uint64_t PHYS_MASK = 0x000FFFFFFFFFF000ULL;

// ---------------------------------------------------------------------------
// VMALLOC bump allocator state
// ---------------------------------------------------------------------------

static VmallocArena<VMALLOC_SIZE / PAGE_SIZE> g_vmallocArena;

// SMP lock protecting VMALLOC/module bump allocators and allocation registry.
// IrqSpinLock: prevents preemption deadlock when timer interrupt
// fires while a CPU holds the lock.
static IrqSpinLock g_vmmLock;

// Separate lock for kernel page table walks (create=true) to prevent
// concurrent GetOrAllocEntry races on shared intermediate levels.
static IrqSpinLock g_kernelPtLock;

// SMP lock protecting USER page table walks/modifications. Threads in the
// same thread group share a page table; concurrent mmap's that fall in the
// same 2 MB region can race on leaf PT page allocation, causing one
// thread's PTE write to be silently lost. A single global lock here is
// sub-optimal for SMP scaling but is correct; per-tgid locking is a
// future optimisation. (BRO-003 root cause.)
static IrqSpinLock g_userPtLock;
// Exact owners are keyed by L1 frame and slot. The kernel's shared upper
// tables use a separate directory so the two page-table lock domains cannot
// race. Kernel tables persist, while a user L1's sidecar retires with its frame.
static PteOwnerSidecars::MixedIndex g_userMixedIndex;
// Why: radix is the default since T27 measured 46 vs 3.6 updates/s at Withers once sidecars accumulate.
// `pte hash legacy` (authenticated) still selects the old hash at runtime.
static PteOwnerSidecars g_userOwnerSidecars(g_userMixedIndex,true);
static PteOwnerSidecars g_kernelOwnerSidecars;
static_assert(PteOwnerSidecars::Escape==PTE_OWNER_ESCAPE);
#include "pte_owner_timing.inc"

bool VmmPteHash(PteHashCommand command,PteHashSnapshot& out) {
    static uint64_t generation=0;
    const auto irq=IrqSpinLockAcquire(&g_userPtLock);
    bool ok=command==PteHashCommand::Status || command==PteHashCommand::Occupancy;
    if((command==PteHashCommand::Legacy || command==PteHashCommand::Mixed) &&
       g_ptTiming.phase==PteTimingPhase::Idle){
        // Both indexes remain populated. Never walk or reorder them on a switch.
        const bool mixed=command==PteHashCommand::Mixed;
        if(mixed==g_userOwnerSidecars.Mixed())ok=true;
        else if(generation!=~uint64_t(0) && g_userOwnerSidecars.SetMixed(mixed)){
            ++generation;
            ok=true;
        }
    }
    out={generation,g_ptTiming.generation,g_ptTiming.phase,g_userOwnerSidecars.Mixed(),
         g_userOwnerSidecars.UserOccupancy()};
    IrqSpinLockRelease(&g_userPtLock,irq);
    return ok;
}

// The kernel's PML4 physical address, captured at init time.
static PhysicalAddress g_kernelCR3{};
static uint64_t g_directMapEnd;
// User PML4s share their upper half with the kernel. An explicit kernel CR3
// and a shared upper-half leaf must use the same lock as KernelPageTable.
// Use the PML4 index rather than a canonical-address comparison: the walker
// indexes bit 47 even for noncanonical values.
static IrqSpinLock& PageTableLock(PageTable pt,VirtualAddress address) {
    return !pt || pt.pml4==g_kernelCR3 || ((address.raw()>>47)&1)
        ? g_kernelPtLock : g_userPtLock;
}
#ifdef BROOK_HOST_TEST
void VmmHostSetKernelRoot(PageTable root,uint64_t directMapEnd) {
    g_kernelCR3=root.pml4;
    g_directMapEnd=directMapEnd;
}
bool VmmHostUsesKernelPtLock(PageTable root,VirtualAddress address) {return &PageTableLock(root,address)==&g_kernelPtLock;}
#endif

// Module-space bump allocator
static uint64_t g_moduleNext = MODULE_BASE;

// ---------------------------------------------------------------------------
// Allocation registration table — 1024 static slots.
// Tracks every VmmAllocPages call for diagnostics and ownership queries.
// ---------------------------------------------------------------------------

static constexpr uint32_t VMM_MAX_ALLOCS = 1024;
static VmmAllocation g_vmmAllocs[VMM_MAX_ALLOCS] = {};

static VmmAllocation* FindAllocSlot(uint64_t virtBase)
{
    // Exact match on virtBase.
    for (uint32_t i = 0; i < VMM_MAX_ALLOCS; i++)
        if (g_vmmAllocs[i].virtBase == virtBase) return &g_vmmAllocs[i];
    return nullptr;
}

static VmmAllocation* FindFreeSlot()
{
    for (uint32_t i = 0; i < VMM_MAX_ALLOCS; i++)
        if (g_vmmAllocs[i].virtBase == 0) return &g_vmmAllocs[i];
    return nullptr;
}

// ---------------------------------------------------------------------------
// Internal helpers
// ---------------------------------------------------------------------------

static inline uint64_t ReadCR3()
{
    uint64_t cr3;
#if defined(BROOK_HOST_TEST) && !defined(BROOK_STANDALONE_TEST)
    cr3 = 0;
#else
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
#endif
    return cr3;
}

static inline void Invlpg(VirtualAddress virtAddr)
{
#if defined(BROOK_HOST_TEST) && !defined(BROOK_STANDALONE_TEST)
    (void)virtAddr;
#else
    __asm__ volatile("invlpg (%0)" : : "r"(virtAddr.raw()) : "memory");
#endif
}

static inline void ZeroPage(PhysicalAddress physAddr)
{
    volatile uint64_t* p = reinterpret_cast<volatile uint64_t*>(PhysToVirt(physAddr).raw());
    for (int i = 0; i < 512; i++) p[i] = 0;
}

// Zero a page via identity mapping. Only safe during early init before the
// identity map is modified by ELF loading.
static inline void ZeroPageIdentity(uint64_t physAddr)
{
    uint64_t* p = reinterpret_cast<uint64_t*>(physAddr);
    for (int i = 0; i < 512; i++) p[i] = 0;
}

static inline uint64_t Pml4Index(uint64_t v) { return (v >> 39) & 0x1FF; }
static inline uint64_t PdptIndex(uint64_t v) { return (v >> 30) & 0x1FF; }
static inline uint64_t PdIndex(uint64_t v)   { return (v >> 21) & 0x1FF; }
static inline uint64_t PtIndex(uint64_t v)   { return (v >> 12) & 0x1FF; }

// Allocate a page table page — tagged PageTable so it shows up clearly in PMM dumps.
static PhysicalAddress AllocTablePage()
{
    return PmmAllocPage(MemTag::PageTable, KernelPid);
}

static uint64_t* GetOrAllocEntry(uint64_t* parent, uint64_t idx, uint64_t extraFlags = 0)
{
    if (!(parent[idx] & VMM_PRESENT))
    {
        PhysicalAddress childPhys = AllocTablePage();
        if (!childPhys) return nullptr;
        ZeroPage(childPhys);

        // Verify the page was actually zeroed (diagnostic for stale data bug).
        volatile uint64_t* check = reinterpret_cast<volatile uint64_t*>(PhysToVirt(childPhys).raw());
        for (int i = 0; i < 512; i++)
        {
            if (check[i] != 0)
            {
                SerialPrintf("VMM: BUG: ZeroPage failed! page=0x%lx [%d]=0x%lx\n",
                             childPhys.raw(), i, static_cast<uint64_t>(check[i]));
                // Re-zero with volatile writes
                for (int j = 0; j < 512; j++) check[j] = 0;
                break;
            }
        }

        parent[idx] = childPhys.raw() | VMM_PRESENT | VMM_WRITABLE | (extraFlags & VMM_USER);
    }
    else if ((extraFlags & VMM_USER) && !(parent[idx] & VMM_USER))
    {
        parent[idx] |= VMM_USER;
    }
    uint64_t childPhys = parent[idx] & PHYS_MASK;
    return reinterpret_cast<uint64_t*>(PhysToVirt(PhysicalAddress(childPhys)).raw());
}

// Resolve PageTable: KernelPageTable (null pml4) → kernel CR3.
static inline PhysicalAddress ResolvePml4(PageTable pt)
{
    return pt ? pt.pml4 : g_kernelCR3;
}

static uint64_t* WalkToPtr(PageTable pageTable, VirtualAddress virtAddr,
                            bool create, uint64_t flags = 0, bool* occupiedLarge = nullptr)
{
    uint64_t* pml4 = reinterpret_cast<uint64_t*>(PhysToVirt(ResolvePml4(pageTable)).raw());
    uint64_t va = virtAddr.raw();

    uint64_t* pdpt = create
        ? GetOrAllocEntry(pml4, Pml4Index(va), flags)
        : (pml4[Pml4Index(va)] & VMM_PRESENT)
            ? reinterpret_cast<uint64_t*>(PhysToVirt(PhysicalAddress(pml4[Pml4Index(va)] & PHYS_MASK)).raw())
            : nullptr;
    if (!pdpt) return nullptr;
    // A present 1GB leaf is data, never a pointer to a page directory. This
    // walker does not split 1GB leaves; try-install reports the occupied range.
    if ((pdpt[PdptIndex(va)] & (VMM_PRESENT | (1ULL << 7))) ==
        (VMM_PRESENT | (1ULL << 7))) {
        if (occupiedLarge) *occupiedLarge = true;
        return nullptr;
    }

    uint64_t* pd = create
        ? GetOrAllocEntry(pdpt, PdptIndex(va), flags)
        : (pdpt[PdptIndex(va)] & VMM_PRESENT)
            ? reinterpret_cast<uint64_t*>(PhysToVirt(PhysicalAddress(pdpt[PdptIndex(va)] & PHYS_MASK)).raw())
            : nullptr;
    if (!pd) return nullptr;

    // If PD entry has PS bit set, it's a 2MB page. Split it into 4KB pages
    // so we can map individual pages within this range.
    if (pd[PdIndex(va)] & (1ULL << 7))
    {
        if (occupiedLarge) { *occupiedLarge = true; return nullptr; }
        if (!create) return nullptr;

        uint64_t oldEntry = pd[PdIndex(va)];
        uint64_t hugeBase = oldEntry & PHYS_MASK;
        uint64_t oldFlags = oldEntry & ~PHYS_MASK & ~(1ULL << 7);

        PhysicalAddress ptPhys = AllocTablePage();
        if (!ptPhys) return nullptr;
        ZeroPage(ptPhys);

        uint64_t* pt = reinterpret_cast<uint64_t*>(PhysToVirt(ptPhys).raw());
        for (uint64_t i = 0; i < 512; ++i)
            pt[i] = (hugeBase + i * 4096) | (oldFlags & ~(1ULL << 7)) | VMM_PRESENT;

        pd[PdIndex(va)] = ptPhys.raw() | VMM_PRESENT | VMM_WRITABLE
                           | (oldFlags & VMM_USER)
                           | (flags & VMM_USER);

        // Flush all TLB entries in this 2MB range
        uint64_t base2M = (va >> 21) << 21;
        for (uint64_t i = 0; i < 512; ++i)
            Invlpg(VirtualAddress(base2M + i * 4096));

        return &pt[PtIndex(va)];
    }

    uint64_t* pt = create
        ? GetOrAllocEntry(pd, PdIndex(va), flags)
        : (pd[PdIndex(va)] & VMM_PRESENT)
            ? reinterpret_cast<uint64_t*>(PhysToVirt(PhysicalAddress(pd[PdIndex(va)] & PHYS_MASK)).raw())
            : nullptr;
    if (!pt) return nullptr;

    return &pt[PtIndex(va)];
}

// Called while the appropriate page-table lock is held. Keeping the leaf
// pointer in this interface lets an extended owner be associated with its L1
// frame and slot; raw-only callers must not reconstruct extended owners.
static uint64_t OwnerTable(const uint64_t* entry) {
    return VirtToPhys(VirtualAddress(reinterpret_cast<uint64_t>(entry)&~uint64_t(4095))).raw();
}
static unsigned OwnerSlot(const uint64_t* entry) {return unsigned((reinterpret_cast<uint64_t>(entry)&4095)/8);}
static PteOwnerSidecars& OwnerDirectory(const IrqSpinLock& lock) {
    return &lock==&g_userPtLock?g_userOwnerSidecars:g_kernelOwnerSidecars;
}
#if defined(BROOK_HOST_TEST) && !defined(BROOK_STANDALONE_TEST)
bool VmmHostOwnerSlotPresent(PageTable pt,VirtualAddress address) {
    auto& lock=PageTableLock(pt,address);
    const auto irq=IrqSpinLockAcquire(&lock);
    const auto* entry=WalkToPtr(pt,address,false);
    uint16_t owner=0;
    const bool present=entry && OwnerDirectory(lock).Read(OwnerTable(entry),OwnerSlot(entry),owner);
    IrqSpinLockRelease(&lock,irq);return present;
}
#endif
static VmmOwnedLeaf CaptureOwnedLeaf(const uint64_t* entry,uint64_t raw,
                                    PteOwnerSidecars& sidecars=g_userOwnerSidecars,bool observe=false) {
    auto owner=static_cast<uint16_t>((raw&PTE_PID_MASK)>>PTE_PID_SHIFT);
    if(VmmLeafBacked(raw) && owner==PteOwnerSidecars::Escape) {
        // Test the directory first. The kernel lock does not guard g_ptInterval.
        const bool timed=observe && &sidecars==&g_userOwnerSidecars && g_ptInterval.acquired && !g_ptInterval.partial;
        const auto table=OwnerTable(entry);
        const auto slot=OwnerSlot(entry);
        if(!(__builtin_expect(timed,0)?PteRead(sidecars,table,slot,owner):sidecars.Read(table,slot,owner)))__builtin_trap();
    }
    return {raw,owner};
}
// Caller holds the corresponding page-table lock. Empty sidecars survive
// failed publication and are retired with their leaf table.
static bool PrepareOwnerSidecarLocked(uint64_t* entry,PteOwnerSidecars& sidecars=g_userOwnerSidecars) {
    const auto table=OwnerTable(entry);
    if(sidecars.Find(table))return true;
    const auto physical=PmmAllocPage(MemTag::PageTable,KernelPid);if(!physical)return false;
    auto* page=reinterpret_cast<PteOwnerSidecars::Page*>(PhysToVirt(physical).raw());
    const bool installed=sidecars.Install(table,page);
    if(!installed)PmmFreePage(physical);
    return installed;
}
static void ClearExtendedOwner(uint64_t* entry,VmmOwnedLeaf owned,
                               PteOwnerSidecars& sidecars=g_userOwnerSidecars) {
    if(owned.owner<PteOwnerSidecars::Escape)return;
    const auto table=OwnerTable(entry);
    sidecars.Clear(table,OwnerSlot(entry));
    if(&sidecars==&g_kernelOwnerSidecars) {
        if(auto* page=sidecars.RemoveEmpty(table))
            PmmFreePage(VirtToPhys(VirtualAddress(reinterpret_cast<uint64_t>(page))));
    }
}
static uint16_t PublishOwner(uint64_t* entry,uint16_t owner,PteOwnerSidecars& sidecars) {
    if(owner<PteOwnerSidecars::Escape)return owner;
    if(!sidecars.Set(OwnerTable(entry),OwnerSlot(entry),owner))__builtin_trap();
    return PteOwnerSidecars::Escape;
}
static void PromoteUserAncestors(PageTable pt,VirtualAddress va) {
    auto* entries=reinterpret_cast<uint64_t*>(PhysToVirt(ResolvePml4(pt)).raw());
    const uint64_t indices[]={Pml4Index(va.raw()),PdptIndex(va.raw()),PdIndex(va.raw())};
    for(const auto index:indices) {
        entries[index]|=VMM_USER;
        entries=reinterpret_cast<uint64_t*>(PhysToVirt(VmmLeafPhysical(entries[index])).raw());
    }
}
static uint64_t WithInlineOwner(uint64_t raw,uint16_t owner) {
    if(owner>=PTE_PID_CAPACITY)__builtin_trap();
    return (raw&~PTE_PID_MASK)|(uint64_t(owner)<<PTE_PID_SHIFT);
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

static bool CpuHas1GiBPages()
{
    uint32_t a=0x80000000u,b,c,d;
    __asm__ volatile("cpuid":"+a"(a),"=b"(b),"=c"(c),"=d"(d));
    if(a<0x80000001u)return false;
    a=0x80000001u;
    __asm__ volatile("cpuid":"+a"(a),"=b"(b),"=c"(c),"=d"(d));
    return (d & (1u<<26))!=0;
}

bool VmmInit(const BootProtocol* boot)
{
    const uint64_t cr3=ReadCR3() & PHYS_MASK;
    g_kernelCR3=PhysicalAddress(cr3);
    auto* pml4=reinterpret_cast<uint64_t*>(cr3);  // loader identity mapping

    const auto& fb=boot->framebuffer;
    EarlyFramebufferRange framebuffer{};
    const bool haveFramebuffer=EarlyFramebufferBounds(fb.physicalBase,fb.width,fb.height,fb.stride,framebuffer);
    uint64_t top=PmmGetTotalPageCount()*PAGE_SIZE;
    if(haveFramebuffer && framebuffer.end>top)top=framebuffer.end;
    const uint64_t end=DirectMapEnd(top);
    const bool huge=CpuHas1GiBPages();
    constexpr uint64_t flags=VMM_PRESENT|VMM_WRITABLE|0x80ull;

    const auto pdptPhys=PmmAllocPagesBelow(1,kBootIdentityBytes,MemTag::PageTable,KernelPid);
    if(!pdptPhys)return false;
    ZeroPageIdentity(pdptPhys.raw());
    auto* pdpt=reinterpret_cast<uint64_t*>(pdptPhys.raw());
    uint32_t hugePages=0,largePages=0;
    for(uint64_t base=0;base<end;base+=kDirectMapHugeBytes){
        const auto slot=base/kDirectMapHugeBytes;
        if(DirectMapHugePage(base,end,huge,framebuffer.begin,framebuffer.end)){
            pdpt[slot]=base|flags;
            ++hugePages;
            continue;
        }
        const auto pdPhys=PmmAllocPagesBelow(1,kBootIdentityBytes,MemTag::PageTable,KernelPid);
        if(!pdPhys)return false;
        ZeroPageIdentity(pdPhys.raw());
        auto* pd=reinterpret_cast<uint64_t*>(pdPhys.raw());
        for(uint64_t j=0;j<512 && base+j*kDirectMapLargeBytes<end;++j){
            pd[j]=(base+j*kDirectMapLargeBytes)|flags;
            ++largePages;
        }
        pdpt[slot]=pdPhys.raw()|VMM_PRESENT|VMM_WRITABLE;
    }
    pml4[256]=pdptPhys.raw()|VMM_PRESENT|VMM_WRITABLE;
    __asm__ volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");

    // Test the real walk through both leaf sizes before exposing high frames.
    const uint64_t check[]={kBootIdentityBytes-PAGE_SIZE,end-PAGE_SIZE};
    for(auto phys:check)
        if(VmmVirtToPhys(KernelPageTable,VirtualAddress(DIRECT_MAP_BASE+phys)).raw()!=phys)return false;
    g_directMapEnd=end;
    if(!PmmPublishDirectMap(boot,end))return false;
    SerialPrintf("VMM: direct physical map end=%lx pages_1g=%u pages_2m=%u\n",end,hugePages,largePages);
    return true;
}

static bool g_framebufferWc=false;
static EarlyFramebufferRange g_framebufferWcRange;
bool VmmFramebufferWriteCombining() { return __atomic_load_n(&g_framebufferWc,__ATOMIC_ACQUIRE); }
bool VmmFramebufferCacheFlags(uint64_t physical,uint64_t bytes,uint64_t& flags) {
    return FramebufferAliasCacheFlags(g_framebufferWcRange,VmmFramebufferWriteCombining(),physical,bytes,flags);
}
uint64_t VmmFramebufferMapping(uint64_t physical,uint64_t bytes) {
    return bytes && physical<g_directMapEnd && bytes<=g_directMapEnd-physical ? DIRECT_MAP_BASE+physical : 0;
}

static bool PrepareEarlyMmioWc(const BootProtocol* boot, EarlyFramebufferRange range, bool allowFramebuffer)
{
    // The GOP framebuffer is an MMIO aperture, never live allocator/kernel RAM.
    // A missing UEFI descriptor for a PCI hole is allowed; described RAM is not.
    for(uint32_t i=0;i<boot->memoryMapCount;++i) {
        const auto& d=boot->memoryMap[i];
        if(d.pageCount>(~uint64_t{0}-d.physicalStart)/4096) {
            SerialPuts("MMIO WC: unchanged (invalid memory map)\n");return false;
        }
        const uint64_t end=d.physicalStart+d.pageCount*4096;
        if(d.physicalStart>=range.end || end<=range.begin) continue;
        if(d.type!=MemoryType::Mmio && d.type!=MemoryType::Reserved && (!allowFramebuffer || d.type!=MemoryType::Framebuffer)) {
            SerialPuts("MMIO WC: unchanged (framebuffer overlaps described RAM)\n");return false;
        }
    }
    if(range.end>g_directMapEnd || !CpuWriteCombiningReady() || !CpuPrepareFramebufferWc(range.begin,range.end)) {
        SerialPuts("MMIO WC: unchanged (Intel PAT/MTRR WC unavailable)\n");return false;
    }
    struct Memory {
        uint64_t flags=0,cr0=0,cr4=0;
        uint64_t* table(uint64_t p) { return reinterpret_cast<uint64_t*>(PhysToVirt(PhysicalAddress(p)).raw()); }
        uint64_t allocate() { return AllocTablePage().raw(); }
        void release(uint64_t p) { PmmFreePage(PhysicalAddress(p)); }
        void flushTlb() {
            if(cr4&(1ull<<7)) __asm__ volatile("mov %0,%%cr4"::"r"(cr4&~(1ull<<7)):"memory");
            uint64_t cr3;__asm__ volatile("mov %%cr3,%0; mov %0,%%cr3":"=r"(cr3)::"memory");
            if(cr4&(1ull<<7)) __asm__ volatile("mov %0,%%cr4"::"r"(cr4):"memory");
        }
        void beginTransition() {
            __asm__ volatile("pushfq; pop %0; cli":"=r"(flags)::"memory");
            __asm__ volatile("mov %%cr0,%0":"=r"(cr0));
            __asm__ volatile("mov %%cr4,%0":"=r"(cr4));
            const uint64_t disabled=(cr0|(1ull<<30))&~(1ull<<29);
            __asm__ volatile("mov %0,%%cr0; wbinvd"::"r"(disabled):"memory");
            flushTlb();
        }
        void endTransition() {
            __asm__ volatile("wbinvd":::"memory");flushTlb();
            __asm__ volatile("mov %0,%%cr0"::"r"(cr0):"memory");
            if(flags&(1ull<<9)) __asm__ volatile("sti":::"memory");
        }
    } memory;
    static EarlyFramebufferPlan plan;
    auto* root=memory.table(g_kernelCR3.raw());
    if(!MapEarlyFramebufferWc(memory,root,range,plan)) {
        SerialPrintf("MMIO WC: unchanged (%s)\n",plan.failure);return false;
    }
    SerialPrintf("%s: effective=WC phys=0x%lx..0x%lx split-tables=%u aliases=identity+HHDM\n",
                 allowFramebuffer ? "FBMEM" : "NV BAR1", range.begin, range.end, plan.count);
    return true;
}

#if defined(BROOK_NV_GSP) && defined(BROOK_NV_DISPLAY)
static uint64_t g_nvBar1WcBase;
static unsigned g_nvStaticBar1Wc;

static void PrepareNvBar1Wc(const BootProtocol* boot, EarlyFramebufferRange fb)
{
    // Qualify the actual BARs without sizing writes. Leave other GPUs and
    // headless boots alone. This runs before SMP or user page tables exist.
    if (!nvbar1::DisplayFits(boot->framebuffer.stride, boot->framebuffer.height, 0,
                             nvbar1::kWcEnd, nvbar1::kApertureBytes)) return;
    PciDevice gpu{};
    if (!PciFindDevice(platform::NvidiaVendor, platform::Tu104Device, gpu) || gpu.classCode != 3 ||
        !(PciConfigRead16(gpu.bus, gpu.dev, gpu.fn, 4) & 2) ||
        (gpu.bar[1] & 15) != 12 || (gpu.bar[3] & 7) != 4) return;
    const uint64_t bar1 = uint64_t(gpu.bar[2]) << 32 | (gpu.bar[1] & ~15u);
    const uint64_t bar3 = uint64_t(gpu.bar[4]) << 32 | (gpu.bar[3] & ~15u);
    if (!bar1 || bar1 & (nvbar1::kApertureBytes - 1) || bar3 <= bar1 ||
        bar3 - bar1 != nvbar1::kApertureBytes || fb.begin != bar1 ||
        fb.end > bar1 + nvbar1::kPoolBegin) return;
    if (PrepareEarlyMmioWc(boot, {bar1 + nvbar1::kPoolBegin, bar1 + nvbar1::kWcEnd}, false))
        g_nvBar1WcBase = bar1;
}

bool VmmNvBar1WriteCombining(uint64_t bar1)
{
    return bar1 && bar1 == g_nvBar1WcBase && VmmFramebufferWriteCombining();
}
void VmmPrepareNvStaticBar1(const BootProtocol* boot)
{
    if (!VmmNvBar1WriteCombining(g_nvBar1WcBase) ||
        !nvbar1::StaticDisplayFits(boot->framebuffer.stride, boot->framebuffer.height,
                                   0, nvbar1::kWcEnd, nvbar1::kApertureBytes)) return;
    // The BSP is still the only online CPU. Leave the existing WC range
    // and the already live GOP framebuffer alone.
    for (unsigned i = 0; i < 2; ++i) {
        const auto w = nvbar1::kStaticWindows[i];
        const auto end = w.end < nvbar1::kPoolBegin ? w.end : nvbar1::kPoolBegin;
        if (PrepareEarlyMmioWc(boot, {g_nvBar1WcBase + w.begin, g_nvBar1WcBase + end}, false))
            g_nvStaticBar1Wc |= 1u << i;
    }
}

bool VmmNvStaticBar1Ready(uint64_t bar1)
{
    return VmmNvBar1WriteCombining(bar1) && g_nvStaticBar1Wc == 3;
}

bool VmmNvStaticBar1Prepared(uint64_t bar1)
{
    return VmmNvBar1WriteCombining(bar1) && g_nvStaticBar1Wc;
}

bool VmmNvBar1DisplayAlias(uint64_t bar1, uint64_t offset, uint64_t bytes)
{
    if (!VmmNvBar1WriteCombining(bar1)) return true;
    if (nvbar1::OverlapsWc(offset, bytes)) return false;
    if (VmmNvStaticBar1Ready(bar1)) return nvbar1::StaticDisplayAlias(offset, bytes);
    for (unsigned i = 0; i < 2; ++i) {
        if ((g_nvStaticBar1Wc & (1u << i)) && nvbar1::kStaticWindows[i].Overlaps(offset, bytes))
            return false;
    }
    return true;
}

#endif

void VmmInitFramebufferMemory(const BootProtocol* boot)
{
    if (!boot) return;
    const auto& fb = boot->framebuffer;
    EarlyFramebufferRange range;
    if (!EarlyFramebufferBounds(fb.physicalBase,fb.width,fb.height,fb.stride,range)) {
        SerialPuts("FBMEM: unchanged (unsupported framebuffer bounds)\n");
        return;
    }
    if (!PrepareEarlyMmioWc(boot, range, true)) return;
    g_framebufferWcRange = range;
    __atomic_store_n(&g_framebufferWc, true, __ATOMIC_RELEASE);
#if defined(BROOK_NV_GSP) && defined(BROOK_NV_DISPLAY)
    PrepareNvBar1Wc(boot, range);
#endif
}

bool VmmMapPage(PageTable pt, VirtualAddress virtAddr, PhysicalAddress physAddr,
                uint64_t flags, MemTag tag, uint16_t pid)
{
    if(pid>=MappingOwnerCapacity)return false;
    if (!(flags & VMM_FORCE_MAP) && virtAddr.raw() < VIRTUAL_NULL_GUARD)
    {
        SerialPrintf("VMM: rejected mapping at 0x%p (below null guard)\n",
                     reinterpret_cast<void*>(virtAddr.raw()));
        return false;
    }
    // Strip the force flag before writing the PTE
    flags &= ~VMM_FORCE_MAP;

    // Protect page table walks from concurrent modification. Both kernel
    // and user paths can race when create=true allocates intermediate
    // levels (PML4 → PDPT → PD → PT pages).
    IrqSpinLock& ptLock = PageTableLock(pt,virtAddr);
    uint64_t ptFlags = IrqSpinLockAcquire(&ptLock);

    auto& sidecars=OwnerDirectory(ptLock);
    uint64_t* pte = WalkToPtr(pt, virtAddr, /*create=*/true, flags&~VMM_USER);
    if (!pte || (pid>=PteOwnerSidecars::Escape && !PrepareOwnerSidecarLocked(pte,sidecars)))
    {
        IrqSpinLockRelease(&ptLock, ptFlags);
        return false;
    }

    // BRO-176 map accounting: if we are REPLACING a present USER PTE, drop the
    // old frame's mapcount first (this VA no longer maps it).
    const auto old=CaptureOwnedLeaf(pte,*pte,sidecars);
    if(VmmLeafBacked(old.raw)) {
        if(old.raw&VMM_USER)PmmMapDec(VmmLeafPhysical(old.raw));
        if(pid<PteOwnerSidecars::Escape)ClearExtendedOwner(pte,old,sidecars);
    }

    *pte = WithInlineOwner((physAddr.raw() & PHYS_MASK)
         | VMM_PRESENT
         | (flags & ~(VMM_PRESENT | PTE_TAG_MASK | PTE_COW_BIT | PTE_PID_MASK | VMM_NO_EXEC | PTE_HIDDEN_BIT))
         | (((uint64_t)(uint8_t)tag & 0x7) << PTE_TAG_SHIFT)
         | (flags & VMM_NO_EXEC),PublishOwner(pte,pid,sidecars));
    Invlpg(virtAddr);

    // A new present USER PTE now maps this frame — count it.
    if (flags & VMM_USER) {
        PmmMapInc(physAddr);
        PromoteUserAncestors(pt,virtAddr);
    }

    IrqSpinLockRelease(&ptLock, ptFlags);
    return true;
}

VmmMapResult VmmTryMapPage(PageTable pt, VirtualAddress virtAddr,
                           PhysicalAddress physAddr, uint64_t flags,
                           MemTag tag, uint16_t pid, bool accessible)
{
    if(pid>=MappingOwnerCapacity)return VmmMapResult::InvalidAddress;
    if ((flags & (PTE_COW_BIT | VMM_WRITABLE)) == (PTE_COW_BIT | VMM_WRITABLE))
        return VmmMapResult::InvalidAddress;
    if (!(flags & VMM_FORCE_MAP) && virtAddr.raw() < VIRTUAL_NULL_GUARD)
        return VmmMapResult::InvalidAddress;
    flags &= ~VMM_FORCE_MAP;
    IrqSpinLock& lock = PageTableLock(pt,virtAddr);
    uint64_t saved = IrqSpinLockAcquire(&lock);
    bool large = false;
    // An occupied result must not even promote ancestor USER permissions.
    // Probe without creation before preparing any missing intermediate tables.
    uint64_t* pte = WalkToPtr(pt, virtAddr, false, 0, &large);
    if (large || (pte && VmmLeafBacked(*pte))) {
        IrqSpinLockRelease(&lock, saved);
        return VmmMapResult::Occupied;
    }
    // Build missing tables without promoting existing ancestor permissions.
    // On allocation failure, empty tables may remain owned by this page table.
    if (!pte) pte = WalkToPtr(pt, virtAddr, true, 0);
    VmmMapResult result;
    auto& sidecars=OwnerDirectory(lock);
    if (!pte || (pid>=PteOwnerSidecars::Escape && !PrepareOwnerSidecarLocked(pte,sidecars)))
        result = VmmMapResult::OutOfMemory;
    else {
        const auto inlineOwner=PublishOwner(pte,pid,sidecars);
        *pte = WithInlineOwner((physAddr.raw() & PHYS_MASK) | (accessible ? VMM_PRESENT : PTE_HIDDEN_BIT)
             | (flags & ~(VMM_PRESENT | PTE_TAG_MASK | PTE_PID_MASK | VMM_NO_EXEC | PTE_HIDDEN_BIT))
             | (((uint64_t)(uint8_t)tag & 0x7) << PTE_TAG_SHIFT)
             | (flags & VMM_NO_EXEC),inlineOwner);
        if (flags & VMM_USER) {
            PmmMapInc(physAddr);
            // All three intermediate tables now exist. Promote only after a
            // successful leaf install, never on Occupied or allocation failure.
            PromoteUserAncestors(pt,virtAddr);
        }
        Invlpg(virtAddr);
        result = VmmMapResult::Mapped;
    }
    IrqSpinLockRelease(&lock, saved);
    return result;
}

PhysicalAddress VmmLeafPhysical(uint64_t leaf) { return PhysicalAddress(leaf & PHYS_MASK); }
// Keep the ordinary hot path free of the clock, probe and reducer calls.
template<bool Observe>
static VmmOwnedLeaf ReadOwnedLeafCore(PageTable pt,VirtualAddress address,IrqSpinLock& lock,PteStart timing) {
    uint64_t irq = IrqSpinLockAcquire(&lock);
    if constexpr(Observe)PteEnter(timing,false);
    bool large = false;
    auto* entry = WalkToPtr(pt,address,false,0,&large);
    auto leaf = !large && entry ? CaptureOwnedLeaf(entry,*entry,OwnerDirectory(lock),Observe) : VmmOwnedLeaf{};
    if constexpr(Observe)PteLeave(timing,false);
    IrqSpinLockRelease(&lock,irq); return leaf;
}
VmmOwnedLeaf VmmReadOwnedLeaf(PageTable pt, VirtualAddress address) {
    IrqSpinLock& lock = PageTableLock(pt,address);
    const auto timing=&lock==&g_userPtLock?PteBegin(false):PteStart{};
    if(__builtin_expect(timing.ticket!=0,0))return ReadOwnedLeafCore<true>(pt,address,lock,timing);
    return ReadOwnedLeafCore<false>(pt,address,lock,{});
}
uint64_t VmmReadLeaf(PageTable pt, VirtualAddress address) {return VmmReadOwnedLeaf(pt,address).raw;}

struct AuditedAliasTables {
    bool readEntry(uint64_t page,uint16_t index,uint64_t& value) {
        BootResourceClassification c{};
        constexpr uint32_t allowed=(1u<<uint32_t(MemoryType::Free))|(1u<<uint32_t(MemoryType::BootData));
        if(index>=512 || page>=g_directMapEnd || !AcpiClassifyBootRange(page,4096,c) || c.unreported || !c.types || (c.types&~allowed))return false;
        const auto* entries=reinterpret_cast<const uint64_t*>(PhysToVirt(PhysicalAddress(page)).raw());
        value=__atomic_load_n(entries+index,__ATOMIC_ACQUIRE);return true;
    }
};
bool VmmInspectKernelAliases(uint64_t physical,KernelAliasMapping& identity,KernelAliasMapping& direct) {
    identity={};direct={};
    if(!physical || (physical&4095) || physical>=g_directMapEnd)return false;
    AuditedAliasTables tables;
    const uint64_t irq=IrqSpinLockAcquire(&g_kernelPtLock);
    const bool ok=InspectKernelAlias(tables,g_kernelCR3.raw(),physical,identity) &&
        InspectKernelAlias(tables,g_kernelCR3.raw(),DIRECT_MAP_BASE+physical,direct);
    IrqSpinLockRelease(&g_kernelPtLock,irq);
    if(!ok){identity={};direct={};}return ok;
}
bool VmmInspectKernelAddress(uint64_t address,KernelAliasMapping& mapping) {
    mapping={};AuditedAliasTables tables;
    const uint64_t irq=IrqSpinLockAcquire(&g_kernelPtLock);
    const bool ok=InspectKernelAlias(tables,g_kernelCR3.raw(),address,mapping);
    IrqSpinLockRelease(&g_kernelPtLock,irq);if(!ok)mapping={};return ok;
}
#if defined(BROOK_GENERIC_INSTALL)
bool VmmCompareBootKernelPage(uint64_t address, uint64_t physical,
                              const uint8_t* expected, size_t bytes, bool& equal)
{
    equal = false;
    if (address < 0xffffffff80000000ull || !physical || !bytes || bytes > 4096 ||
        (address & 4095) || (physical & 4095) || !expected || physical >= g_directMapEnd)
        return false;
    BootResourceClassification backing{};
    const uint32_t expectedType = 1u << uint32_t(MemoryType::BootData);
    if (!AcpiClassifyBootRange(physical, 4096, backing) || backing.unreported || backing.types != expectedType)
        return false;

    AuditedAliasTables tables;
    const uint64_t irq = IrqSpinLockAcquire(&g_kernelPtLock);
    KernelAliasMapping kernel{}, activeMapping{};
    const uint64_t root = g_kernelCR3.raw(), active = ReadCR3() & PHYS_MASK;
    const auto matches = [&](const KernelAliasMapping& alias) {
        return alias.present && alias.pageShift == 12 && !alias.user && alias.physical == physical;
    };
    bool mapped = InspectKernelAlias(tables, root, address, kernel) && matches(kernel);
    if (mapped && active != root)
        mapped = InspectKernelAlias(tables, active, address, activeMapping) && matches(activeMapping);
    if (mapped) equal = memcmp(reinterpret_cast<const uint8_t*>(address), expected, bytes) == 0;
    IrqSpinLockRelease(&g_kernelPtLock, irq);
    return mapped;
}
#endif

// Kernel page-table critical section for driver MMIO through the direct map.
// See virtual_memory.h. Same lock, IRQ state and walk as the callers previously
// performed inline; the caller's file/line is recorded for lock diagnostics.
uint64_t VmmKernelPtCriticalEnter(const char* file,uint32_t line) {
    return IrqSpinLockAcquireImpl(&g_kernelPtLock,file,line);
}
void VmmKernelPtCriticalExit(uint64_t irq) {IrqSpinLockRelease(&g_kernelPtLock,irq);}
bool VmmKernelPtAuditPage(uint64_t page,KernelAliasMapping& identity,KernelAliasMapping& direct,KernelAliasMapping& current) {
    AuditedAliasTables tables;
    const uint64_t root=g_kernelCR3.raw(),active=ReadCR3()&PHYS_MASK;
    return active==root && InspectKernelAlias(tables,root,page,identity) &&
        InspectKernelAlias(tables,root,DIRECT_MAP_BASE+page,direct) &&
        InspectKernelAlias(tables,active,DIRECT_MAP_BASE+page,current);
}

bool VmmClearAccessedIfMatches(PageTable pt,VirtualAddress address,PhysicalAddress expected) {
    if(!pt || pt.pml4==g_kernelCR3 || address.raw()>=0x0000800000000000ULL || (address.raw()&4095) || !expected)return false;
    uint64_t irq=IrqSpinLockAcquire(&g_userPtLock);
    bool large=false;auto* entry=WalkToPtr(pt,address,false,0,&large);bool changed=false;
    if(entry && !large) {
        uint64_t old=__atomic_load_n(entry,__ATOMIC_RELAXED);
        while((old&(VMM_PRESENT|VMM_USER|VMM_ACCESSED))==(VMM_PRESENT|VMM_USER|VMM_ACCESSED) &&
              !(old&PTE_COW_BIT) && VmmLeafPhysical(old)==expected) {
            (void)CaptureOwnedLeaf(entry,old);
            const uint64_t aged=old&~VMM_ACCESSED;
            if(__atomic_compare_exchange_n(entry,&old,aged,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)) {
                changed=true;break;
            }
        }
    }
    IrqSpinLockRelease(&g_userPtLock,irq);return changed;
}

#if defined(BROOK_HOST_TEST) && !defined(BROOK_STANDALONE_TEST)
static thread_local uint64_t g_detachCr3=0,g_detachCr4=0;
static thread_local void (*g_detachInvalidate)(uint64_t,void*)=nullptr;
static thread_local void* g_detachInvalidateContext=nullptr;
void VmmHostConfigureDetachTlb(uint64_t cr3,uint64_t cr4,
                               void (*invalidate)(uint64_t,void*),void* context)
{
    g_detachCr3=cr3;g_detachCr4=cr4;
    g_detachInvalidate=invalidate;g_detachInvalidateContext=context;
}
#endif

// Only an active, non-PCID root without global translations can use a
// single CR3 reload for the whole retirement. Retain the per-leaf path
// for small ranges and all other CPU configurations.
static uint64_t DetachReloadCr3(PageTable pt,uint64_t leaves) {
    constexpr uint64_t ReloadThreshold=32;
    constexpr uint64_t PgeOrPcide=(1ULL<<7)|(1ULL<<17);
    if(leaves<ReloadThreshold)return 0;
    uint64_t cr3,cr4;
#if defined(BROOK_HOST_TEST) && !defined(BROOK_STANDALONE_TEST)
    cr3=g_detachCr3;cr4=g_detachCr4;
#else
    cr3=ReadCR3();
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
#endif
    return (cr3&PHYS_MASK)==pt.pml4.raw() && !(cr4&PgeOrPcide) ? cr3 : 0;
}

static void DetachInvalidatePage(VirtualAddress address) {
#if defined(BROOK_HOST_TEST) && !defined(BROOK_STANDALONE_TEST)
    if(g_detachInvalidate)g_detachInvalidate(address.raw(),g_detachInvalidateContext);
#endif
    Invlpg(address);
}
static void DetachInvalidateRoot(uint64_t cr3) {
#if defined(BROOK_HOST_TEST) && !defined(BROOK_STANDALONE_TEST)
    (void)cr3;
    if(g_detachInvalidate)g_detachInvalidate(0,g_detachInvalidateContext);
#else
    __asm__ volatile("mov %0, %%cr3" :: "r"(cr3) : "memory");
#endif
}

struct DetachLeaves {
    VmmRetireLeaf retire;
    uint64_t reloadCr3;
};
using LeafUpdate = uint64_t (*)(VirtualAddress,VmmOwnedLeaf,void*);
static bool WalkLeafRange(uint64_t* table, unsigned level, uint64_t base,
                           uint64_t begin, uint64_t end, const DetachLeaves* detach,
                           void* context, uint64_t& count,
                           LeafUpdate update = nullptr,bool atomicUpdate=false,bool updateOwnsStore=false)
{
    const unsigned shift = 12 + 9 * (level - 1);
    const uint64_t size = uint64_t{1} << shift;
    uint64_t first = begin > base ? (begin-base) >> shift : 0;
    uint64_t last = (end-1-base) >> shift;
    if (last > 511) last = 511;
    for (uint64_t i = first; i <= last; ++i) {
        uint64_t leaf = __atomic_load_n(&table[i],__ATOMIC_RELAXED);
        if (level == 1 ? !VmmLeafBacked(leaf) : !(leaf & VMM_PRESENT)) continue;
        uint64_t address = base + i*size;
        if (level > 1) {
            if (leaf & (1ULL << 7)) return false;
            auto* child = reinterpret_cast<uint64_t*>(PhysToVirt(VmmLeafPhysical(leaf)).raw());
            const uint64_t low = begin > address ? begin : address;
            const uint64_t high = end < address+size ? end : address+size;
            if (!WalkLeafRange(child,level-1,address,low,high,detach,context,count,update,atomicUpdate,updateOwnsStore)) return false;
        } else {
            ++count;
            const auto captured=CaptureOwnedLeaf(&table[i],leaf,g_userOwnerSidecars,true);
            if (detach) {
                detach->retire(VirtualAddress(address),captured,context);
                if (leaf & VMM_USER) PmmMapDec(VmmLeafPhysical(leaf));
                ClearExtendedOwner(&table[i],captured);
                table[i] = 0;
                if(!detach->reloadCr3)DetachInvalidatePage(VirtualAddress(address));
            } else if (update) {
                if (atomicUpdate) {
                    // Hardware may set A/D while the software page-table lock is held.
                    // Recompute from the latest word rather than losing those updates.
                    uint64_t expected=leaf;
                    for (;;) {
                        if (((expected^leaf)&~(VMM_ACCESSED|VMM_DIRTY))!=0) __builtin_trap();
                        const auto current=CaptureOwnedLeaf(&table[i],expected,g_userOwnerSidecars,true);
                        const uint64_t updated=update(VirtualAddress(address),current,context);
                        if (updated==expected) break;
                        if (__atomic_compare_exchange_n(&table[i],&expected,updated,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)) {
                            Invlpg(VirtualAddress(address));break;
                        }
                    }
                } else {
                    const uint64_t updated=update(VirtualAddress(address),captured,context);
                    if (updated!=leaf && !updateOwnsStore) { table[i]=updated;Invlpg(VirtualAddress(address)); }
                }
            }
        }
    }
    return true;
}
static bool ValidLeafRange(PageTable pt, uint64_t begin, uint64_t end) {
    return pt && pt.pml4!=g_kernelCR3 && begin < end && end <= 0x0000800000000000ULL && !(begin & 4095) && !(end & 4095);
}
bool VmmPrepareRange(PageTable pt, uint64_t begin, uint64_t end,uint16_t owner) {
    if(owner>=MappingOwnerCapacity || !ValidLeafRange(pt,begin,end))return false;
    uint64_t irq = IrqSpinLockAcquire(&g_userPtLock);
    bool result = true;
    for (uint64_t address = begin; address < end;) {
        bool large = false;
        auto* leaf=WalkToPtr(pt,VirtualAddress(address),false,0,&large);
        if(!large && !leaf)leaf=WalkToPtr(pt,VirtualAddress(address),true,0);
        if(large || !leaf || (owner>=PteOwnerSidecars::Escape && !PrepareOwnerSidecarLocked(leaf))) {
            result=false;
            break;
        }
        address = (address | uint64_t{0x1fffff}) + 1;
    }
    IrqSpinLockRelease(&g_userPtLock,irq); return result;
}
bool VmmPrepareOwnerSidecar(PageTable pt,VirtualAddress address) {
    if (!ValidLeafRange(pt,address.raw(),address.raw()+4096) || (address.raw()&4095)) return false;
    const auto irq=IrqSpinLockAcquire(&g_userPtLock);
    bool large=false;
    auto* leaf=WalkToPtr(pt,address,false,0,&large);
    if(!large && !leaf)leaf=WalkToPtr(pt,address,true,0,&large);
    const bool ok=!large && leaf && PrepareOwnerSidecarLocked(leaf);
    IrqSpinLockRelease(&g_userPtLock,irq);return ok;
}
struct MoveLeaves { PageTable table;uint64_t source,destination;bool prepare,occupied,move,failed; };
#if defined(BROOK_HOST_TEST) && !defined(BROOK_STANDALONE_TEST)
static thread_local uint64_t g_hostMoveAccessBits;
void VmmHostInjectMoveAccessBits(uint64_t bits) {g_hostMoveAccessBits=bits&(VMM_ACCESSED|VMM_DIRTY);}
#endif
static uint64_t MoveLeaf(VirtualAddress address,VmmOwnedLeaf owned,void* opaque) {
    auto leaf=owned.raw;
    auto& context=*static_cast<MoveLeaves*>(opaque);
    if (context.failed) return leaf;
    const VirtualAddress destination(context.destination+address.raw()-context.source);
    bool large=false;auto* target=WalkToPtr(context.table,destination,false,0,&large);
    if (!large && !target && context.prepare) target=WalkToPtr(context.table,destination,true,0);
    if (large || !target || (!context.occupied && VmmLeafBacked(*target))) { context.failed=true;return leaf; }
    if(owned.owner>=PteOwnerSidecars::Escape) {
        if(context.prepare) {
            if(!PrepareOwnerSidecarLocked(target)){context.failed=true;return leaf;}
        } else if(!g_userOwnerSidecars.Find(OwnerTable(target))) {context.failed=true;return leaf;}
    }
    if (!context.move) return leaf;
    auto* source=WalkToPtr(context.table,address,false);
    if(!source)__builtin_trap();
#if defined(BROOK_HOST_TEST) && !defined(BROOK_STANDALONE_TEST)
    if(g_hostMoveAccessBits) {
        __atomic_fetch_or(source,g_hostMoveAccessBits,__ATOMIC_RELAXED);g_hostMoveAccessBits=0;
    }
#endif
    // Take the actual PTE once, including A/D updates made since the walk.
    // Remote stale translations remain subject to the transaction shootdown.
    const auto taken=__atomic_exchange_n(source,uint64_t{0},__ATOMIC_ACQ_REL);
    if(((taken^leaf)&~(VMM_ACCESSED|VMM_DIRTY))!=0)__builtin_trap();
    leaf=taken;owned.raw=taken;
    const auto inlineOwner=PublishOwner(target,owned.owner,g_userOwnerSidecars);
    ClearExtendedOwner(source,owned);
    *target=WithInlineOwner(leaf,inlineOwner);
    if (leaf & VMM_USER) {
        auto* table=reinterpret_cast<uint64_t*>(PhysToVirt(context.table.pml4).raw());
        const uint64_t indices[]={Pml4Index(destination.raw()),PdptIndex(destination.raw()),PdIndex(destination.raw())};
        for (uint64_t index:indices) { table[index]|=VMM_USER;table=reinterpret_cast<uint64_t*>(PhysToVirt(VmmLeafPhysical(table[index])).raw()); }
    }
    Invlpg(address);Invlpg(destination);return 0; // transfer the PTE-owned reference, no ref/map-count change
}
static bool MoveLeafRange(PageTable pt,uint64_t begin,uint64_t end,uint64_t destination,
                           bool prepare,bool occupied,bool move) {
    if (!ValidLeafRange(pt,begin,end) || !ValidLeafRange(pt,destination,destination+(end-begin)) ||
        (destination<end && begin<destination+(end-begin))) return false;
    uint64_t irq=IrqSpinLockAcquire(&g_userPtLock);
    auto* table=reinterpret_cast<uint64_t*>(PhysToVirt(pt.pml4).raw());
    uint64_t count=0;
    MoveLeaves context{pt,begin,destination,prepare,occupied,false,false};
    bool result=WalkLeafRange(table,4,0,begin,end,nullptr,nullptr,count,nullptr);
    if (result && !occupied) {
        count=0;
        result=WalkLeafRange(table,4,0,destination,destination+(end-begin),nullptr,nullptr,count,nullptr) && !count;
    }
    if (result) {
        count=0;
        result=WalkLeafRange(table,4,0,begin,end,nullptr,&context,count,MoveLeaf) && !context.failed;
    }
    if (result && move) {
        context.move=true;count=0;
        if (!WalkLeafRange(table,4,0,begin,end,nullptr,&context,count,MoveLeaf,false,true) || context.failed) __builtin_trap();
    }
    IrqSpinLockRelease(&g_userPtLock,irq);return result;
}
bool VmmPrepareMove(PageTable pt,uint64_t begin,uint64_t end,uint64_t destination) {
    return MoveLeafRange(pt,begin,end,destination,true,true,false);
}
bool VmmCanMoveRange(PageTable pt,uint64_t begin,uint64_t end,uint64_t destination,bool occupiedDestination) {
    return MoveLeafRange(pt,begin,end,destination,false,occupiedDestination,false);
}
bool VmmMoveRange(PageTable pt,uint64_t begin,uint64_t end,uint64_t destination) {
    return MoveLeafRange(pt,begin,end,destination,false,false,true);
}
struct MeasureWalk {
    uint64_t cursor, budget;
    bool accountRam;
    VmmRangeStats* stats;
};
static bool MeasureTable(uint64_t* table, unsigned level, uint64_t base,
                          uint64_t begin, uint64_t end, MeasureWalk& walk)
{
    const uint64_t span = uint64_t{1} << (12 + (level-1)*9);
    const uint64_t first = (begin-base)/span;
    const uint64_t last = (end-1-base)/span;
    for (uint64_t i=first;i<=last;++i) {
        if (!walk.budget) return true;
        --walk.budget; ++walk.stats->tableEntriesVisited;
        const uint64_t address = base + i*span;
        const uint64_t low = begin > address ? begin : address;
        const uint64_t high = end < address+span ? end : address+span;
        const uint64_t entry = table[i];
        if (!VmmLeafBacked(entry)) { walk.cursor=high;continue; }
        if (level>1) {
            if (!(entry & VMM_PRESENT) || (entry & (1ULL<<7))) return false;
            auto* child = reinterpret_cast<uint64_t*>(PhysToVirt(VmmLeafPhysical(entry)).raw());
            if (!MeasureTable(child,level-1,address,low,high,walk)) return false;
        } else {
            if (entry & VMM_USER) {
                auto& stats = *walk.stats;
                ++stats.backedPages;
                if (!(entry & VMM_PRESENT)) ++stats.hiddenPages;
                if (entry & PTE_COW_BIT) ++stats.cowPages;
                if (entry & VMM_WRITABLE) ++stats.writablePages;
                if (walk.accountRam) {
                    const uint32_t mappings=PmmGetMapCount(VmmLeafPhysical(entry));
                    if (!mappings) ++stats.unknownMapCountPages;
                    else {
                        if (mappings>1) ++stats.multiplyMappedPages;
                        if (mappings==1 && !(entry&PTE_COW_BIT) &&
                            PmmGetRefCount(VmmLeafPhysical(entry))==1)
                            ++stats.exclusiveManagedPages;
                        stats.proportionalUnits += (4096ULL<<16)/mappings;
                    }
                }
            }
            walk.cursor=high;
        }
    }
    return true;
}
bool VmmMeasureRangeStep(PageTable pt, uint64_t begin, uint64_t end,
                         bool accountRam, VmmRangeStats* stats, uint64_t* next)
{
    if (!stats || !next) return false;
    *stats={};*next=begin;
    if (!ValidLeafRange(pt,begin,end)) return false;
    VmmRangeStats measured{};
    MeasureWalk walk{begin,4096,accountRam,&measured};
    const uint64_t irq=IrqSpinLockAcquire(&g_userPtLock);
    auto* table=reinterpret_cast<uint64_t*>(PhysToVirt(pt.pml4).raw());
    const bool valid=MeasureTable(table,4,0,begin,end,walk);
    IrqSpinLockRelease(&g_userPtLock,irq);
    if (!valid || walk.cursor<=begin) return false;
    measured.lockBatches=1;*stats=measured;*next=walk.cursor;
    return true;
}
bool VmmMeasureRange(PageTable pt, uint64_t begin, uint64_t end,
                     bool accountRam, VmmRangeStats* stats)
{
    if (!stats) return false;
    *stats={};
    if (!ValidLeafRange(pt,begin,end)) return false;
    VmmRangeStats measured{};
    uint64_t cursor=begin;
    while(cursor<end) {
        // Bound real traversal work, rather than iterating every 2MiB of a
        // potentially multi-TiB untouched reservation.
        MeasureWalk walk{cursor,4096,accountRam,&measured};
        const uint64_t irq=IrqSpinLockAcquire(&g_userPtLock);
        auto* table=reinterpret_cast<uint64_t*>(PhysToVirt(pt.pml4).raw());
        const bool valid=MeasureTable(table,4,0,cursor,end,walk);
        IrqSpinLockRelease(&g_userPtLock,irq);
        if (!valid || walk.cursor<=cursor) return false;
        ++measured.lockBatches;cursor=walk.cursor;
    }
    *stats=measured;
    return true;
}

static uint64_t RequireLeafScrub(VirtualAddress,VmmOwnedLeaf leaf,void*) {
    if (leaf.raw) PmmRequireScrub(VmmLeafPhysical(leaf.raw));
    return leaf.raw;
}
bool VmmRequireScrubRange(PageTable pt,uint64_t begin,uint64_t end) {
    if (!ValidLeafRange(pt,begin,end)) return false;
    const auto irq=IrqSpinLockAcquire(&g_userPtLock);
    auto* table=reinterpret_cast<uint64_t*>(PhysToVirt(pt.pml4).raw());
    uint64_t count=0;
    const bool result=WalkLeafRange(table,4,0,begin,end,nullptr,nullptr,count,RequireLeafScrub);
    IrqSpinLockRelease(&g_userPtLock,irq);
    return result;
}
bool VmmCountRangeLeaves(PageTable pt, uint64_t begin, uint64_t end, uint64_t* count)
{
    if (!count || !ValidLeafRange(pt,begin,end)) return false;
    *count = 0;
    const auto timing=PteBegin(true);
    uint64_t irq = IrqSpinLockAcquire(&g_userPtLock);
    if(timing.ticket)PteEnter(timing,true);
    auto* table = reinterpret_cast<uint64_t*>(PhysToVirt(pt.pml4).raw());
    bool result = WalkLeafRange(table,4,0,begin,end,nullptr,nullptr,*count);
    if(timing.ticket)PteLeave(timing,true);
    IrqSpinLockRelease(&g_userPtLock,irq);
    return result;
}
struct CollectAddresses { uint64_t* addresses; uint64_t count; };
static uint64_t CollectAddress(VirtualAddress address, VmmOwnedLeaf leaf, void* opaque) {
    auto& collected = *static_cast<CollectAddresses*>(opaque);
    collected.addresses[collected.count++] = address.raw();
    return leaf.raw;
}
bool VmmCollectRangeAddresses(PageTable pt, uint64_t begin, uint64_t end,
                              uint64_t* addresses, uint64_t capacity, uint64_t* count) {
    if (!count || (capacity && !addresses) || !ValidLeafRange(pt,begin,end)) return false;
    *count = 0;
    const auto timing=PteBegin(true);
    uint64_t irq = IrqSpinLockAcquire(&g_userPtLock);
    if(timing.ticket)PteEnter(timing,true);
    auto* table = reinterpret_cast<uint64_t*>(PhysToVirt(pt.pml4).raw());
    uint64_t required = 0;
    bool result = WalkLeafRange(table,4,0,begin,end,nullptr,nullptr,required,nullptr) && required <= capacity;
    if (result && required) {
        CollectAddresses collected{addresses,0};
        result = WalkLeafRange(table,4,0,begin,end,nullptr,&collected,*count,CollectAddress);
    }
    if(timing.ticket)PteLeave(timing,true);
    IrqSpinLockRelease(&g_userPtLock,irq);
    return result;
}
bool VmmDetachRange(PageTable pt, uint64_t begin, uint64_t end, uint64_t capacity,
                    VmmRetireLeaf retire, void* context, uint64_t* count)
{
    if (!retire || !count || !ValidLeafRange(pt,begin,end)) return false;
    *count = 0;
    const auto timing=PteBegin(true);
    uint64_t irq = IrqSpinLockAcquire(&g_userPtLock);
    if(timing.ticket)PteEnter(timing,true);
    auto* table = reinterpret_cast<uint64_t*>(PhysToVirt(pt.pml4).raw());
    uint64_t required = 0;
    bool result = WalkLeafRange(table,4,0,begin,end,nullptr,nullptr,required,nullptr) && required <= capacity;
    if (result && required) {
        const DetachLeaves detach{retire,DetachReloadCr3(pt,required)};
        if (!WalkLeafRange(table,4,0,begin,end,&detach,context,*count,nullptr)) {
            SerialPuts("VMM: range walk changed under page-table lock\n");
            __builtin_trap();
        }
        // The local CPU cannot switch roots while g_userPtLock disables
        // interrupts. Flush before unlocking. The caller still owns all
        // retired references and the existing remote shootdown obligation.
        if(detach.reloadCr3)DetachInvalidateRoot(detach.reloadCr3);
    }
    if(timing.ticket)PteLeave(timing,true);
    IrqSpinLockRelease(&g_userPtLock,irq);
    return result;
}
struct ProtectLeaves { uint32_t protection; VmmPrivateLeafQuery query; void* context; };
static uint64_t ProtectLeaf(VirtualAddress address, VmmOwnedLeaf owned, void* opaque) {
    const auto leaf=owned.raw;
    auto& update = *static_cast<ProtectLeaves*>(opaque);
    if (!update.protection) return (leaf & ~VMM_PRESENT) | PTE_HIDDEN_BIT;
    uint64_t result = (leaf & ~(PTE_HIDDEN_BIT | VMM_WRITABLE | VMM_NO_EXEC | PTE_COW_BIT)) | VMM_PRESENT;
    if (!(update.protection & 4)) result |= VMM_NO_EXEC;
    if (update.protection & 2) {
        bool privatePage = update.query && update.query(address,leaf,update.context);
        if (privatePage && ((leaf & PTE_COW_BIT) || PmmGetRefCount(VmmLeafPhysical(leaf)) > 1))
            result |= PTE_COW_BIT;
        else result = (result & ~PTE_COW_BIT) | VMM_WRITABLE;
    }
    return result;
}
bool VmmProtectRange(PageTable pt, uint64_t begin, uint64_t end, uint32_t protection,
                     VmmPrivateLeafQuery query, void* context, uint64_t* touched) {
    if (touched) *touched=0;
    if ((protection & ~7u) || !ValidLeafRange(pt,begin,end)) return false;
    const auto timing=PteBegin(true);
    uint64_t irq = IrqSpinLockAcquire(&g_userPtLock);
    if(timing.ticket)PteEnter(timing,true);
    auto* table = reinterpret_cast<uint64_t*>(PhysToVirt(pt.pml4).raw());
    uint64_t count = 0; ProtectLeaves update{protection,query,context};
    bool result = WalkLeafRange(table,4,0,begin,end,nullptr,nullptr,count,nullptr);
    if (result) {
        count = 0;
        if (!WalkLeafRange(table,4,0,begin,end,nullptr,&update,count,ProtectLeaf,true)) __builtin_trap();
        if (touched) *touched=count;
    }
    if(timing.ticket)PteLeave(timing,true);
    IrqSpinLockRelease(&g_userPtLock,irq); return result;
}

VmmOwnedLeaf VmmDetachOwnedPage(PageTable pt, VirtualAddress virtAddr)
{
    IrqSpinLock& lock = PageTableLock(pt,virtAddr);
    uint64_t saved = IrqSpinLockAcquire(&lock);
    uint64_t* pte = WalkToPtr(pt, virtAddr, false);
    auto& sidecars=OwnerDirectory(lock);
    const auto captured=pte && VmmLeafBacked(*pte)?CaptureOwnedLeaf(pte,*pte,sidecars):VmmOwnedLeaf{};
    const auto old=captured.raw;
    if (old) {
        if (old & VMM_USER) PmmMapDec(VmmLeafPhysical(old));
        ClearExtendedOwner(pte,captured,sidecars);
        *pte = 0;
        Invlpg(virtAddr);
    }
    IrqSpinLockRelease(&lock, saved);
    return captured;
}

VmmOwnedLeaf VmmDetachOwnedPageIfMatches(PageTable pt, VirtualAddress virtAddr, PhysicalAddress expected)
{
    IrqSpinLock& lock = PageTableLock(pt,virtAddr);
    uint64_t saved = IrqSpinLockAcquire(&lock);
    uint64_t* pte = WalkToPtr(pt, virtAddr, false);
    auto& sidecars=OwnerDirectory(lock);
    const auto captured=pte && VmmLeafBacked(*pte) && VmmLeafPhysical(*pte)==expected?CaptureOwnedLeaf(pte,*pte,sidecars):VmmOwnedLeaf{};
    const auto old=captured.raw;
    if (old) {
        if (old & VMM_USER) PmmMapDec(expected);
        ClearExtendedOwner(pte,captured,sidecars);
        *pte = 0;
        Invlpg(virtAddr);
    }
    IrqSpinLockRelease(&lock, saved);
    return captured;
}

uint64_t VmmDetachPage(PageTable pt, VirtualAddress virtAddr) { return VmmDetachOwnedPage(pt,virtAddr).raw; }
uint64_t VmmDetachPageIfMatches(PageTable pt, VirtualAddress virtAddr, PhysicalAddress expected) {
    return VmmDetachOwnedPageIfMatches(pt,virtAddr,expected).raw;
}

void VmmUnmapPage(PageTable pt, VirtualAddress virtAddr)
{
    (void)VmmDetachPage(pt, virtAddr);
}

// g_vmmLock covers reservation, construction, teardown and retirement. Physical
// failures use the same delayed VA retirement path as ordinary frees.
static VirtualAddress AllocVmalloc(uint64_t pageCount, uint64_t flags, MemTag tag,
                                   uint16_t pid, bool guards, PmmOwner owner)
{
    uint64_t saved = IrqSpinLockAcquire(&g_vmmLock);
    uint64_t usablePage = 0;
    if (!g_vmallocArena.Reserve(pageCount, guards, usablePage)) {
        IrqSpinLockRelease(&g_vmmLock, saved);
        return VirtualAddress{};
    }
    const uint64_t base = VMALLOC_BASE + usablePage * PAGE_SIZE;
    uint64_t mapped = 0;
    for (; mapped < pageCount; ++mapped) {
        const PhysicalAddress phys = PmmAllocPageAccounted(tag, pid, owner);
        if (!phys) break;
        if (!VmmMapPage(KernelPageTable, VirtualAddress(base + mapped * PAGE_SIZE),
                        phys, flags, tag, pid)) {
            PmmFreePage(phys);
            break;
        }
    }
    if (mapped != pageCount) {
        for (uint64_t i = 0; i < mapped; ++i) {
            const uint64_t leaf = VmmDetachPage(KernelPageTable, VirtualAddress(base + i * PAGE_SIZE));
            if (leaf) PmmFreePage(VmmLeafPhysical(leaf));
        }
        if (!g_vmallocArena.Retire(usablePage, pageCount)) __builtin_trap();
        IrqSpinLockRelease(&g_vmmLock, saved);
        return VirtualAddress{};
    }
    if (VmmAllocation* slot = FindFreeSlot()) {
        slot->virtBase = base; slot->pageCount = pageCount;
        slot->tag = tag; slot->pid = pid;
    }
    IrqSpinLockRelease(&g_vmmLock, saved);
    return VirtualAddress(base);
}

VirtualAddress VmmAllocPages(uint64_t pageCount, uint64_t flags, MemTag tag, uint16_t pid)
{
    return AllocVmalloc(pageCount, flags, tag, pid, false, PmmOwner::Automatic);
}

VirtualAddress VmmAllocPagesAccounted(uint64_t pageCount, uint64_t flags,
                                     MemTag tag, uint16_t pid, PmmOwner owner)
{
    return AllocVmalloc(pageCount, flags, tag, pid, false, owner);
}

VirtualAddress VmmAllocKernelStack(uint64_t pageCount, MemTag tag, uint16_t pid)
{
    return AllocVmalloc(pageCount, VMM_WRITABLE, tag, pid, true, PmmOwner::KernelStacks);
}

void VmmFreeKernelStack(VirtualAddress virtAddr, uint64_t pageCount)
{
    // The arena recognizes the complete guarded reservation from the usable
    // range. The existing caller remains responsible for being off this stack.
    VmmFreePages(virtAddr, pageCount);
}

bool VmmBeginReclaim()
{
    const uint64_t saved = IrqSpinLockAcquire(&g_vmmLock);
    const bool result = g_vmallocArena.BeginReclaim();
    IrqSpinLockRelease(&g_vmmLock, saved);
    return result;
}

VmmArenaStatistics VmmArenaReadStatistics()
{
    const uint64_t saved = IrqSpinLockAcquire(&g_vmmLock);
    const auto stats = g_vmallocArena.Stats();
    IrqSpinLockRelease(&g_vmmLock, saved);
    return {stats.reserved, stats.retired, stats.peak, stats.totalReserved,
            stats.totalReclaimed, stats.failed};
}

void VmmCompleteReclaim()
{
    const uint64_t saved = IrqSpinLockAcquire(&g_vmmLock);
    if (!g_vmallocArena.CompleteReclaim()) __builtin_trap();
    IrqSpinLockRelease(&g_vmmLock, saved);
}

VirtualAddress VmmAllocModulePages(uint64_t pageCount, uint64_t flags, MemTag tag, uint16_t pid)
{
    if (pageCount == 0) return VirtualAddress{};

    uint64_t vmmFlags = IrqSpinLockAcquire(&g_vmmLock);

    if (g_moduleNext + pageCount * PAGE_SIZE > MODULE_BASE + MODULE_SIZE)
    {
        IrqSpinLockRelease(&g_vmmLock, vmmFlags);
        return VirtualAddress{};
    }

    uint64_t virtBase = g_moduleNext;
    g_moduleNext += pageCount * PAGE_SIZE;

    for (uint64_t i = 0; i < pageCount; i++)
    {
        PhysicalAddress phys = PmmAllocPage(tag, pid);
        if (!phys)
        {
            for (uint64_t j = 0; j < i; j++)
            {
                VirtualAddress v(virtBase + j * PAGE_SIZE);
                const auto leaf=VmmDetachPage(KernelPageTable,v);
                if (leaf) PmmFreePage(VmmLeafPhysical(leaf));
            }
            g_moduleNext = virtBase;
            IrqSpinLockRelease(&g_vmmLock, vmmFlags);
            return VirtualAddress{};
        }

        if (!VmmMapPage(KernelPageTable, VirtualAddress(virtBase + i * PAGE_SIZE), phys, flags, tag, pid))
        {
            PmmFreePage(phys);
            for (uint64_t j = 0; j < i; j++)
            {
                VirtualAddress v(virtBase + j * PAGE_SIZE);
                const auto leaf=VmmDetachPage(KernelPageTable,v);
                if (leaf) PmmFreePage(VmmLeafPhysical(leaf));
            }
            g_moduleNext = virtBase;
            IrqSpinLockRelease(&g_vmmLock, vmmFlags);
            return VirtualAddress{};
        }
    }

    VmmAllocation* slot = FindFreeSlot();
    if (slot)
    {
        slot->virtBase  = virtBase;
        slot->pageCount = pageCount;
        slot->tag       = tag;
        slot->pid       = pid;
    }

    IrqSpinLockRelease(&g_vmmLock, vmmFlags);
    return VirtualAddress(virtBase);
}

void VmmFreePages(VirtualAddress virtAddr, uint64_t pageCount)
{
    const uint64_t address = virtAddr.raw();
    if (!pageCount || (address & (PAGE_SIZE - 1))) return;
    const bool vmalloc = address >= VMALLOC_BASE && address < VMALLOC_BASE + VMALLOC_SIZE;
    const bool module = address >= MODULE_BASE && address < MODULE_BASE + MODULE_SIZE;
    if (!vmalloc && !module) return;
    const uint64_t limit = vmalloc ? VMALLOC_BASE + VMALLOC_SIZE : MODULE_BASE + MODULE_SIZE;
    if (pageCount > (limit - address) / PAGE_SIZE) return;
    const uint64_t saved = IrqSpinLockAcquire(&g_vmmLock);
    const uint64_t page = vmalloc ? (address - VMALLOC_BASE) / PAGE_SIZE : 0;
    VmallocArena<VMALLOC_SIZE / PAGE_SIZE>::Range reservation{};
    if (vmalloc && !g_vmallocArena.Describe(page, pageCount, reservation)) {
        IrqSpinLockRelease(&g_vmmLock, saved);
        return;
    }
    for (uint64_t i = 0; i < pageCount; ++i) {
        // Clear the PTE under its lock BEFORE queuing the frame for the PMM
        // barrier. A barrier cannot protect a still-present mapping.
        const uint64_t leaf = VmmDetachPage(KernelPageTable, virtAddr + i * PAGE_SIZE);
        if (leaf) PmmFreePage(VmmLeafPhysical(leaf));
    }
    if (vmalloc && !g_vmallocArena.Retire(page, pageCount)) __builtin_trap();
    if (VmmAllocation* alloc = FindAllocSlot(address)) alloc->virtBase = 0;
    IrqSpinLockRelease(&g_vmmLock, saved);
}

// 2 MiB / 1 GiB leaves (the kernel direct map) resolve too: WalkToPtr stops at them, and
// returning 0 there made a driver program a DMA ring base of 0 (27 Nov, i219 RX ring).
static PhysicalAddress LargeLeafToPhys(PageTable pt, uint64_t va)
{
    const uint64_t* pml4 = reinterpret_cast<uint64_t*>(PhysToVirt(ResolvePml4(pt)).raw());
    const uint64_t e4 = pml4[Pml4Index(va)];
    if (!(e4 & VMM_PRESENT)) return PhysicalAddress{};
    const uint64_t* pdpt = reinterpret_cast<uint64_t*>(PhysToVirt(PhysicalAddress(e4 & PHYS_MASK)).raw());
    const uint64_t e3 = pdpt[PdptIndex(va)];
    if (!(e3 & VMM_PRESENT)) return PhysicalAddress{};
    if (e3 & (1ULL << 7)) return PhysicalAddress(VmmLeafPhys(e3, 30, va));
    const uint64_t* pd = reinterpret_cast<uint64_t*>(PhysToVirt(PhysicalAddress(e3 & PHYS_MASK)).raw());
    const uint64_t e2 = pd[PdIndex(va)];
    if ((e2 & (VMM_PRESENT | (1ULL << 7))) != (VMM_PRESENT | (1ULL << 7))) return PhysicalAddress{};
    return PhysicalAddress(VmmLeafPhys(e2, 21, va));
}

PhysicalAddress VmmVirtToPhys(PageTable pt, VirtualAddress virtAddr)
{
    uint64_t* pte = WalkToPtr(pt, virtAddr, false);
    if (!pte) return LargeLeafToPhys(pt, virtAddr.raw());
    if (!(*pte & VMM_PRESENT)) return PhysicalAddress{};
    return PhysicalAddress((*pte & PHYS_MASK) | (virtAddr.raw() & (PAGE_SIZE - 1)));
}

uint64_t* VmmGetPte(PageTable pt, VirtualAddress virtAddr)
{
    uint64_t* pte = WalkToPtr(pt, virtAddr, false);
    if (!pte || !(*pte & VMM_PRESENT)) return nullptr;
    return pte;
}

const VmmAllocation* VmmGetAllocation(VirtualAddress virtAddr)
{
    for (uint32_t i = 0; i < VMM_MAX_ALLOCS; i++)
    {
        const VmmAllocation& a = g_vmmAllocs[i];
        if (a.virtBase == 0) continue;
        if (virtAddr.raw() >= a.virtBase && virtAddr.raw() < a.virtBase + a.pageCount * PAGE_SIZE)
            return &a;
    }
    return nullptr;
}

MemTag VmmGetPageTag(PageTable pt, VirtualAddress virtAddr)
{
    uint64_t* pte = WalkToPtr(pt, virtAddr, false);
    if (!pte || !(*pte & VMM_PRESENT)) return MemTag::Free;
    return static_cast<MemTag>((*pte & PTE_TAG_MASK) >> PTE_TAG_SHIFT);
}

uint16_t VmmGetPagePid(PageTable pt, VirtualAddress virtAddr)
{
    const auto leaf=VmmReadOwnedLeaf(pt,virtAddr);
    return leaf.raw & VMM_PRESENT ? leaf.owner : KernelPid;
}

// BRO-176 diag: dump a physical page's ref/unref history ring (physical_memory.cpp).
extern "C" int PmmDumpFreeLog(uint64_t phys);

VmmCowResolution VmmCowResolveWrite(PageTable pt, VirtualAddress faultAddr, uint16_t pid)
{
    if(pid>=MappingOwnerCapacity) return {VmmCowResult::InvalidOwner,{}};
    if (!pt || pt.pml4==g_kernelCR3 || faultAddr.raw()>=0x0000800000000000ULL)
        return {VmmCowResult::NotCow,{}};
    PhysicalAddress retired;
    VirtualAddress pageAddr(faultAddr.raw() & ~(PAGE_SIZE - 1));

    // Hold g_userPtLock across the whole refcount-check + PTE update so this is
    // atomic against concurrent COW faults on the same page, against fork's
    // COW-share (VmmForkCommitCowShare), and against munmap/mprotect — all of
    // which take this lock. Under it, the only refcount INCREASE (fork) cannot
    // run, so a plain PmmGetRefCount read is a sound basis for the copy vs.
    // in-place decision; a concurrent DECREASE (process exit) only ever makes
    // in-place safer. The TLB shootdown is intentionally deferred to the caller
    // (see header): it busy-waits for remote IPI ACKs and we hold this lock
    // with interrupts disabled.
    uint64_t ptFlags = IrqSpinLockAcquire(&g_userPtLock);

    uint64_t* pte = WalkToPtr(pt, pageAddr, /*create=*/false);
    if (!pte || !(*pte & VMM_PRESENT) || !(*pte & PTE_COW_BIT))
    {
        IrqSpinLockRelease(&g_userPtLock, ptFlags);
        return {VmmCowResult::NotCow, {}};
    }

    PhysicalAddress oldPhys(*pte & PHYS_MASK);
    const auto oldOwned=CaptureOwnedLeaf(pte,*pte);

    // BRO-176 red-handed detector: this PTE is Present + COW (checked above), so
    // oldPhys MUST still be referenced (refcount >= 1) — a COW-mapped frame is by
    // definition alive. If the refcount is 0 here, the frame was FREED while still
    // COW-mapped in this AS: the cross-process COW undercount. Catch it at the
    // instant of use, with the phys known, and dump its ref/unref trail naming the
    // unmatched op — rather than thousands of forks later when a child reads the
    // recycled page's poison (SIG1) or a reused page-table page faults reserved-bit
    // (the kernel #PF in VmmGetPte). One PmmGetRefCount call: low perturbation.
    uint32_t oldRc = PmmGetRefCount(oldPhys);
    if (oldRc == 0)
    {
        SerialPrintf("BRO176-COWUAF: COW source phys=0x%lx refcount=0 while "
                     "PTE present+COW va=0x%lx pid=%u — freed-while-mapped!\n",
                     oldPhys.raw(), pageAddr.raw(), (unsigned)pid);
        PmmDumpFreeLog(oldPhys.raw());
        // Fall through to the copy path (treat as shared) so we copy out of the
        // (poisoned) page and at least don't make a freed frame writable in place.
    }

    if (oldRc > 1 || oldRc == 0)
    {
        if(pid>=PteOwnerSidecars::Escape && !PrepareOwnerSidecarLocked(pte)) {
            IrqSpinLockRelease(&g_userPtLock,ptFlags);return {VmmCowResult::OutOfMemory,{}};
        }
        // Shared page: copy to a fresh page and drop our ref on the shared one.
        PhysicalAddress newPhys = PmmAllocPage(MemTag::User,pid);
        if (!newPhys)
        {
            IrqSpinLockRelease(&g_userPtLock, ptFlags);
            return {VmmCowResult::OutOfMemory, {}};
        }

        // BRO-179: pin the source frame across the copy. We hold g_userPtLock,
        // which serializes against concurrent COW faults, fork's COW-share, and
        // munmap/mprotect — but NOT against the teardown unref path
        // (FreeTableLevel->PmmUnrefPage in ProcessDestroy), which takes only
        // g_pmmLock. Without an explicit pin, a concurrent unref could drop
        // oldPhys to 0, free it, and let it be recycled (e.g. to the kernel heap,
        // which writes 0xDFDFDFDF kfree-poison) WHILE the memcpy below reads it —
        // the cross-domain frame reuse that made a user process read heap poison
        // (SIG1). PmmRefPageIfAlive bumps the refcount only if the frame is still
        // live, atomically under g_pmmLock, closing the TOCTOU between the
        // PTE-present check above and the copy.
        bool pinned = (oldRc != 0) && PmmRefPageIfAlive(oldPhys);

        auto* dst = reinterpret_cast<uint64_t*>(PhysToVirt(newPhys).raw());
        if (pinned)
        {
            // Source is pinned-alive: safe to copy its contents.
            auto* src = reinterpret_cast<const uint64_t*>(PhysToVirt(oldPhys).raw());
            for (uint64_t b = 0; b < PAGE_SIZE / sizeof(uint64_t); b++)
                dst[b] = src[b];
            PmmUnrefPage(oldPhys);  // drop the pin
        }
        else
        {
            // Source is already free (oldRc==0, or freed between the PTE check
            // and the pin): its bytes are untrustworthy — it may have been
            // recycled and poisoned. Do NOT propagate poison into the child;
            // give it a zeroed page. This is the freed-while-COW-mapped bug; the
            // oldRc==0 detector above logs it.
            ZeroPage(newPhys);
        }

        uint64_t newPte = (newPhys.raw() & PHYS_MASK)
                        | ((*pte) & ~(PHYS_MASK | PTE_COW_BIT))
                        | VMM_WRITABLE;
        ClearExtendedOwner(pte,oldOwned);
        newPte=WithInlineOwner(newPte,PublishOwner(pte,pid,g_userOwnerSidecars));
        *pte = newPte;

        // BRO-176 map accounting: this PTE was repointed from the shared frame
        // (oldPhys) to a fresh private frame (newPhys). Drop the mapcount on the
        // old frame and bump it on the new one, in lockstep with the ref change.
        // A COW PTE is always a USER mapping, so oldPhys is a user frame.
        if (oldPhys)
            PmmMapDec(oldPhys);
        PmmMapInc(newPhys);

        // Drop THIS owner's original reference on the shared source (the COW PTE
        // we just repointed). Separate from the copy pin above. (When oldRc==0
        // there is no reference of ours to drop.)
        if (oldRc != 0)
            retired = oldPhys; // Transfer the PTE reference through shootdown.
    }
    else
    {
        // Sole owner: just make the existing page writable and clear COW.
        *pte = ((*pte) & ~PTE_COW_BIT) | VMM_WRITABLE;
    }

    IrqSpinLockRelease(&g_userPtLock, ptFlags);
    return {VmmCowResult::Resolved, retired};
}

void VmmForkCommitCowShare(uint64_t* parentLeaf, uint64_t* childLeaf,
                           uint64_t childPte, PhysicalAddress srcPhys)
{
    uint64_t ptFlags = IrqSpinLockAcquire(&g_userPtLock);
    // Downgrade parent to read-only+COW, install child's read-only+COW PTE, and
    // bump the shared refcount as one atomic step vs. the COW write-fault
    // handler, closing the window where the handler could see refcount==1 and
    // upgrade in place while fork is mid-share.
    *parentLeaf = (*parentLeaf & ~VMM_WRITABLE) | PTE_COW_BIT;
    *childLeaf  = childPte;
    PmmRefPage(srcPhys);
    IrqSpinLockRelease(&g_userPtLock, ptFlags);
}

void VmmKillPid(uint16_t pid)
{
    if (pid == KernelPid) return;

    // Walk the registration table and free all allocations for this PID.
    for (uint32_t i = 0; i < VMM_MAX_ALLOCS; i++)
    {
        VmmAllocation& a = g_vmmAllocs[i];
        if (a.virtBase != 0 && a.pid == pid)
        {
            VmmFreePages(VirtualAddress(a.virtBase), a.pageCount);
            // VmmFreePages clears virtBase; loop continues from fresh state.
        }
    }

    // Free any physical pages that were tracked at the PMM level.
    PmmKillPid(pid);
}

uint32_t VmmCountAllocations(uint16_t filterPid)
{
    uint32_t count = 0;
    for (uint32_t i = 0; i < VMM_MAX_ALLOCS; i++)
    {
        if (g_vmmAllocs[i].virtBase == 0) continue;
        if (filterPid == 0xFFFF || g_vmmAllocs[i].pid == filterPid)
            count++;
    }
    return count;
}

// ---------------------------------------------------------------------------
// Per-process page tables
// ---------------------------------------------------------------------------

uint64_t VmmDirectMapEnd() { return __atomic_load_n(&g_directMapEnd, __ATOMIC_RELAXED); }

PageTable VmmKernelCR3()
{
    return PageTable(g_kernelCR3);
}

bool VmmKernelMarkReadOnly(VirtualAddress virtAddr, uint64_t size)
{
    uint64_t va = virtAddr.raw();
    if ((va & (PAGE_SIZE - 1)) || (size & (PAGE_SIZE - 1)) || size == 0)
    {
        SerialPrintf("VMM: VmmKernelMarkReadOnly: unaligned va=0x%lx size=0x%lx\n",
                     va, size);
        return false;
    }

    uint64_t ptFlags = IrqSpinLockAcquire(&g_kernelPtLock);
    bool ok = true;
    for (uint64_t off = 0; off < size; off += PAGE_SIZE)
    {
        VirtualAddress page(va + off);
        uint64_t* pte = WalkToPtr(KernelPageTable, page, /*create=*/false);
        if (!pte || !(*pte & VMM_PRESENT))
        {
            SerialPrintf("VMM: VmmKernelMarkReadOnly: page 0x%lx not present\n",
                         page.raw());
            ok = false;
            continue;
        }
        *pte &= ~VMM_WRITABLE;
        Invlpg(page);
    }
    IrqSpinLockRelease(&g_kernelPtLock, ptFlags);
    return ok;
}

void VmmSwitchPageTable(PageTable pt)
{
    __asm__ volatile("mov %0, %%cr3" : : "r"(pt.pml4.raw()) : "memory");
}

PageTable VmmCreateUserPageTable()
{
    PhysicalAddress pml4Phys = AllocTablePage();
    if (!pml4Phys) return PageTable{};
    ZeroPage(pml4Phys);

    uint64_t* newPml4  = reinterpret_cast<uint64_t*>(PhysToVirt(pml4Phys).raw());
    uint64_t* kernPml4 = reinterpret_cast<uint64_t*>(PhysToVirt(g_kernelCR3).raw());

    const uint64_t irq=IrqSpinLockAcquire(&g_kernelPtLock);
    for (uint64_t i = 256; i < 512; i++)
        newPml4[i] = kernPml4[i];
    IrqSpinLockRelease(&g_kernelPtLock,irq);

    return PageTable(pml4Phys);
}

static void FreeTableLevel(PhysicalAddress tablePhys, int level, bool preserveBorrowedDevices,
                           uint64_t base, VmmBorrowedLeafQuery query, void* context)
{
    uint64_t* table = reinterpret_cast<uint64_t*>(PhysToVirt(tablePhys).raw());
    if (level > 1)
    {
        for (uint64_t i = 0; i < 512; i++)
        {
            if (!(table[i] & VMM_PRESENT)) continue;
            if (table[i] & (1ULL << 7)) continue; // huge page, skip
            FreeTableLevel(PhysicalAddress(table[i] & PHYS_MASK), level - 1, preserveBorrowedDevices,
                           base + (i << (12 + 9 * (level - 1))), query, context);
        }
    }
    else
    {
        // Leaf level (PT): unref data pages (handles COW shared pages)
        for (uint64_t i = 0; i < 512; i++)
        {
            if (!VmmLeafBacked(table[i])) continue;
            PhysicalAddress pagePhys(table[i] & PHYS_MASK);
            // BRO-176 map accounting: this process's USER PTE for the frame is
            // being torn down — drop its mapcount in lockstep with the unref so
            // the freeing site sees mapCount==0 only when no PTE remains.
            if (table[i] & VMM_USER)
                PmmMapDec(pagePhys);
            const bool borrowed = query ? query(VirtualAddress(base + (i << 12)),table[i],context) :
                preserveBorrowedDevices && ((table[i] & PTE_TAG_MASK) >> PTE_TAG_SHIFT) ==
                    static_cast<uint64_t>(MemTag::Device);
            if (!borrowed) PmmUnrefPage(pagePhys);
        }
        // Teardown owns this address space exclusively after its final TLB
        // acknowledgement. Unlink before its L1 frame can be recycled.
        const auto irq=IrqSpinLockAcquire(&g_userPtLock);
        auto* sidecar=g_userOwnerSidecars.Remove(tablePhys.raw());
        IrqSpinLockRelease(&g_userPtLock,irq);
        if(sidecar)PmmFreePage(VirtToPhys(VirtualAddress(reinterpret_cast<uint64_t>(sidecar))));
    }
    PmmFreePage(tablePhys);
}

void VmmDestroyUserPageTable(PageTable pt, bool preserveBorrowedDevices,
                             VmmBorrowedLeafQuery query, void* context)
{
    if (!pt) return;

    uint64_t* pml4 = reinterpret_cast<uint64_t*>(PhysToVirt(pt.pml4).raw());

    for (uint64_t i = 0; i < 256; i++)
    {
        if (!(pml4[i] & VMM_PRESENT)) continue;
        FreeTableLevel(PhysicalAddress(pml4[i] & PHYS_MASK), 3, preserveBorrowedDevices,
                       i << 39, query, context);
    }

    // The lower tables are gone: drop the user half so a stale CR3 (a bug the
    // fault guard looks for) reaches nothing through this root, while the
    // kernel half stays valid and the kernel can still report it instead of
    // triple-faulting.
    for (uint64_t i = 0; i < 256; i++) pml4[i] = 0;
#if !defined(BROOK_HOST_TEST)
    FaultGuardRootFree(pt.pml4.raw());
#endif
    PmmFreePage(pt.pml4);
}

} // namespace brook
