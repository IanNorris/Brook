#include "gdt.h"
#ifdef BROOK_IA32_ENTRY
#include "ia32_tls.h"
#endif
#include "serial.h"
#include "memory/virtual_memory.h"

using brook::VmmGetPte;
using brook::KernelPageTable;
using brook::VirtualAddress;
using brook::VMM_PRESENT;
using brook::VMM_WRITABLE;
using brook::SerialPrintf;

// ---- Stacks allocated in BSS (zeroed by bootloader) ----

// Primary kernel stack — we switch to this at the very start of KernelMain.
// Grows downward; stack top = &g_kernelStack[sizeof(g_kernelStack)].
uint8_t g_kernelStack[65536];  // 64 KB

// Dedicated double-fault stack (IST1) — now per-CPU, see g_dfStacks.

// Exported for KernelMain to switch stacks.
void* g_kernelStackTop = static_cast<void*>(g_kernelStack + sizeof(g_kernelStack) - 16);

// A 64-bit TSS occupies two slots after the fixed descriptors.
static constexpr uint32_t GDT_FIXED_ENTRIES = GDT_TSS / sizeof(GdtEntry);
#ifdef BROOK_IA32_ENTRY
// TLS entries are changed on each CPU independently during a context switch.
// Keep each CPU's entries in their own two cache lines.
static constexpr uint32_t GDT_TOTAL_SLOTS = 16;
static_assert(brook::Ia32TlsFirst + brook::Ia32TlsCount <= GDT_TOTAL_SLOTS);
alignas(64) static GdtEntry g_cpuGdt[GDT_MAX_CPUS][GDT_TOTAL_SLOTS];
#else
static constexpr uint32_t GDT_TOTAL_SLOTS = GDT_FIXED_ENTRIES + GDT_MAX_CPUS * 2;

// Page-aligned for write protection once all CPUs have loaded their TSS.
alignas(4096) static GdtEntry g_gdtRaw[GDT_TOTAL_SLOTS];
#endif

static GdtEntry* GdtTable(uint32_t cpu)
{
#ifdef BROOK_IA32_ENTRY
    return g_cpuGdt[cpu];
#else
    (void)cpu;
    return g_gdtRaw;
#endif
}

static uint32_t TssSlot(uint32_t cpu)
{
#ifdef BROOK_IA32_ENTRY
    (void)cpu;
    return GDT_FIXED_ENTRIES;
#else
    return GDT_FIXED_ENTRIES + cpu * 2;
#endif
}

static void LoadGdt(uint32_t cpu)
{
    const GdtDescriptor desc{GDT_TOTAL_SLOTS * sizeof(GdtEntry) - 1,
                             reinterpret_cast<uint64_t>(GdtTable(cpu))};
    __asm__ volatile("lgdt %0" : : "m"(desc) : "memory");
}

// Per-CPU TSS instances.
static Tss64 g_tssArray[GDT_MAX_CPUS];

// Per-CPU double-fault stacks.  #DF often means the interrupted kernel stack is
// already unusable, so keep enough IST headroom for a minimal serial dump.
static uint8_t g_dfStacks[GDT_MAX_CPUS][32768] __attribute__((aligned(16)));

// Per-CPU NMI stacks (4KB each).
static uint8_t g_nmiStacks[GDT_MAX_CPUS][4096] __attribute__((aligned(16)));

// Expose the NMI stacks base so the panic NMI handler can derive its CPU index
// from RSP (each CPU's NMI runs on g_nmiStacks[cpuIndex] via IST2).
extern "C" uint64_t GdtNmiStacksBase()
{
    return reinterpret_cast<uint64_t>(&g_nmiStacks[0][0]);
}

bool GdtProfilerStackBounds(uint32_t cpu, uint64_t frame, uint64_t& base, uint64_t& end)
{
    auto contains = [&](const uint8_t* stack, uint64_t size) {
        uint64_t start = reinterpret_cast<uint64_t>(stack);
        if (frame < start || frame - start >= size) return false;
        base = start;
        end = start + size;
        return true;
    };
    if (cpu == 0 && contains(g_kernelStack, sizeof(g_kernelStack))) return true;
    if (cpu >= GDT_MAX_CPUS) return false;
    return contains(g_dfStacks[cpu], sizeof(g_dfStacks[cpu])) ||
           contains(g_nmiStacks[cpu], sizeof(g_nmiStacks[cpu]));
}

static void SetTssDescriptor(uint32_t cpu, const Tss64* tss)
{
    auto* d = reinterpret_cast<TssDescriptor*>(&GdtTable(cpu)[TssSlot(cpu)]);
    uint64_t base  = reinterpret_cast<uint64_t>(tss);
    uint32_t limit = static_cast<uint32_t>(sizeof(Tss64) - 1);

    d->limitLow      = static_cast<uint16_t>(limit & 0xFFFF);
    d->baseLow       = static_cast<uint16_t>(base & 0xFFFF);
    d->baseMid       = static_cast<uint8_t>((base >> 16) & 0xFF);
    d->access        = 0x89;  // Present | DPL=0 | Type=0x9 (64-bit TSS available)
    d->limitHighFlags = static_cast<uint8_t>((limit >> 16) & 0x0F);
    d->baseHigh      = static_cast<uint8_t>((base >> 24) & 0xFF);
    d->baseUpper     = static_cast<uint32_t>((base >> 32) & 0xFFFFFFFF);
    d->_reserved     = 0;
}

void GdtInit()
{
    auto* entries = GdtTable(0);
    entries[0] = {};                                         // null
    entries[GDT_KERNEL_CODE >> 3] = GdtSegment(0, 0xffff, 0x9a, 0x20);
    entries[GDT_KERNEL_DATA >> 3] = GdtSegment(0, 0xffff, 0x92, 0x00);
    entries[3] = {};                                         // reserved
#ifdef BROOK_IA32_ENTRY
    // Absent until Ia32EntryEnable(); APs copy this slot from CPU 0.
    entries[BROOK_SEL_USER32_CODE >> 3] = GdtUser32SegmentAbsent;
#endif
    entries[GDT_USER_DATA >> 3] = GdtUserDataSegment;
    entries[GDT_USER_CODE >> 3] = GdtUser64Segment;

    // Populate BSP TSS (CPU 0): IST1 = double-fault stack, IST2 = NMI stack.
    void* dfTop = static_cast<void*>(g_dfStacks[0] + sizeof(g_dfStacks[0]) - 16);
    g_tssArray[0].ist[0]         = reinterpret_cast<uint64_t>(dfTop);
    void* nmiTop = static_cast<void*>(g_nmiStacks[0] + sizeof(g_nmiStacks[0]) - 16);
    g_tssArray[0].ist[1]         = reinterpret_cast<uint64_t>(nmiTop);
    g_tssArray[0].ioBitmapOffset = static_cast<uint16_t>(sizeof(Tss64));

    SetTssDescriptor(0, &g_tssArray[0]);
    LoadGdt(0);

    // Reload data segment registers.
    __asm__ volatile(
        "mov $0x10, %%ax\n\t"
        "mov %%ax, %%ds\n\t"
        "mov %%ax, %%es\n\t"
        "mov %%ax, %%fs\n\t"
        "mov %%ax, %%gs\n\t"
        "mov %%ax, %%ss\n\t"
        ::: "ax"
    );

    // Far return to reload CS = 0x08.
    __asm__ volatile(
        "pushq $0x08\n\t"
        "lea 1f(%%rip), %%rax\n\t"
        "pushq %%rax\n\t"
        "lretq\n\t"
        "1:\n\t"
        ::: "rax", "memory"
    );

    // Load the BSP TSS.
    __asm__ volatile("ltr %0" : : "r"(static_cast<uint16_t>(GDT_TSS)));
}

uint16_t GdtInitAp(uint32_t cpuIndex)
{
    if (cpuIndex >= GDT_MAX_CPUS) return 0;

    // Initialize the TSS for this AP.
    Tss64* tss = &g_tssArray[cpuIndex];
    __builtin_memset(tss, 0, sizeof(Tss64));

    void* dfTop = static_cast<void*>(g_dfStacks[cpuIndex] + sizeof(g_dfStacks[cpuIndex]) - 16);
    tss->ist[0]         = reinterpret_cast<uint64_t>(dfTop);
    void* nmiTop = static_cast<void*>(g_nmiStacks[cpuIndex] + sizeof(g_nmiStacks[cpuIndex]) - 16);
    tss->ist[1]         = reinterpret_cast<uint64_t>(nmiTop);
    tss->ioBitmapOffset = static_cast<uint16_t>(sizeof(Tss64));

#ifdef BROOK_IA32_ENTRY
    __builtin_memcpy(GdtTable(cpuIndex), GdtTable(0), GDT_FIXED_ENTRIES * sizeof(GdtEntry));
#endif
    SetTssDescriptor(cpuIndex, tss);
    return static_cast<uint16_t>(TssSlot(cpuIndex) * sizeof(GdtEntry));
}

void GdtLoadOnAp(uint32_t cpuIndex, uint16_t tssSelector)
{
    LoadGdt(cpuIndex);

    // Reload segment registers.
    __asm__ volatile(
        "mov $0x10, %%ax\n\t"
        "mov %%ax, %%ds\n\t"
        "mov %%ax, %%es\n\t"
        "mov %%ax, %%ss\n\t"
        ::: "ax"
    );

    // Reload CS.
    __asm__ volatile(
        "pushq $0x08\n\t"
        "lea 1f(%%rip), %%rax\n\t"
        "pushq %%rax\n\t"
        "lretq\n\t"
        "1:\n\t"
        ::: "rax", "memory"
    );

    // Load this CPU's TSS.
    __asm__ volatile("ltr %0" : : "r"(tssSelector));
}

void GdtSetTssRsp0(uint64_t stackTop)
{
    g_tssArray[0].rsp[0] = stackTop;
}

void GdtSetTssRsp0ForCpu(uint32_t cpuIndex, uint64_t stackTop)
{
    if (cpuIndex < GDT_MAX_CPUS)
        g_tssArray[cpuIndex].rsp[0] = stackTop;
}

Tss64* GdtGetTss(uint32_t cpuIndex)
{
    if (cpuIndex >= GDT_MAX_CPUS) return nullptr;
    return &g_tssArray[cpuIndex];
}

#ifdef BROOK_IA32_ENTRY
void GdtEnableCompatCode()
{
    // One 8-byte store per table: a CPU sees the absent or the present
    // descriptor, never a mix. Tables not yet copied by an AP get it from
    // CPU 0's slot.
    static_assert(sizeof(GdtEntry) == sizeof(uint64_t));
    uint64_t value;
    __builtin_memcpy(&value, &GdtUser32Segment, sizeof(value));
    for (uint32_t cpu = 0; cpu < GDT_MAX_CPUS; ++cpu)
        __atomic_store_n(reinterpret_cast<uint64_t*>(&GdtTable(cpu)[BROOK_SEL_USER32_CODE >> 3]), value,
                         __ATOMIC_RELEASE);
}

void GdtInstallTls(const brook::Ia32TlsState& state)
{
    // Called on the CPU that owns the table, with interrupts disabled.
    GdtDescriptor desc;
    __asm__ volatile("sgdt %0" : "=m"(desc) :: "memory");
    auto* table = reinterpret_cast<GdtEntry*>(desc.base);
    __builtin_memcpy(&table[brook::Ia32TlsFirst], state.entries, sizeof(state.entries));
}
#endif

void GdtWriteProtect()
{
#ifdef BROOK_IA32_ENTRY
    // The experimental CPU-local tables contain live writable TLS slots.
    SerialPrintf("GDT: CPU-local tables with writable IA-32 TLS slots\n");
#else
    // Make the GDT page(s) read-only. Any stray write will trigger a #PF
    // with the exact faulting RIP, letting us identify the culprit.
    uint64_t gdtAddr = reinterpret_cast<uint64_t>(&g_gdtRaw[0]);
    uint64_t gdtEnd  = gdtAddr + sizeof(g_gdtRaw);

    // Round down to page boundary and iterate pages
    for (uint64_t page = gdtAddr & ~0xFFFULL; page < gdtEnd; page += 4096)
    {
        uint64_t* pte = VmmGetPte(KernelPageTable, VirtualAddress(page));
        if (pte && (*pte & VMM_PRESENT))
        {
            *pte &= ~VMM_WRITABLE;
            __asm__ volatile("invlpg (%0)" :: "r"(page) : "memory");
        }
    }

    SerialPrintf("GDT: write-protected %lu bytes at 0x%lx\n",
                 sizeof(g_gdtRaw), gdtAddr);
#endif
}
