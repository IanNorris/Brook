#pragma once
#include <stdint.h>

#include "x86_selectors.h"

// STAR names the kernel code slot and the base for user SYSRET selectors.
static constexpr uint16_t GDT_KERNEL_CODE = BROOK_SEL_KERNEL_CODE;
static constexpr uint16_t GDT_KERNEL_DATA = BROOK_SEL_KERNEL_DATA;
static constexpr uint16_t GDT_USER_DATA = BROOK_SEL_USER_DATA;
static constexpr uint16_t GDT_USER_CODE = BROOK_SEL_USER_CODE;
static constexpr uint16_t GDT_TSS = BROOK_SEL_TSS;
static constexpr uint16_t GDT_STAR_KERNEL = GDT_KERNEL_CODE;
static constexpr uint16_t GDT_STAR_USER = BROOK_SEL_STAR_USER;

static_assert(GDT_KERNEL_DATA == GDT_STAR_KERNEL + 8);
static_assert(GDT_USER_DATA == ((GDT_STAR_USER + 8) | 3));
static_assert(GDT_USER_CODE == ((GDT_STAR_USER + 16) | 3));
static_assert(GDT_TSS == (GDT_USER_CODE & ~3u) + 8);
#ifdef BROOK_IA32_ENTRY
static_assert(BROOK_SEL_USER32_CODE == (GDT_STAR_USER | 3));
#endif

constexpr bool GdtIsCompatCode(uint64_t selector)
{
#ifdef BROOK_IA32_ENTRY
    return selector == BROOK_SEL_USER32_CODE;
#else
    (void)selector;
    return false;
#endif
}

// IST slots in the TSS (1-indexed; 0 = no IST).
static constexpr uint8_t IST_DOUBLE_FAULT = 1;  // IST1 → dedicated double-fault stack
static constexpr uint8_t IST_NMI         = 2;  // IST2 → dedicated NMI stack
// IST3 → dedicated machine-check stack. #MC ignores IF and can land in the
// SYSCALL entry window while RSP still holds the user stack, or on a
// corrupt kernel stack; without its own stack that is a #DF at best.
static constexpr uint8_t IST_MACHINE_CHECK = 3;

struct GdtEntry {
    uint16_t limitLow;
    uint16_t baseLow;
    uint8_t  baseMiddle;
    uint8_t  access;
    uint8_t  granularity;  // high nibble: flags, low nibble: limit high
    uint8_t  baseHigh;
} __attribute__((packed));

constexpr GdtEntry GdtSegment(uint32_t base, uint32_t limit, uint8_t access, uint8_t flags)
{
    return {
        static_cast<uint16_t>(limit & 0xffff), static_cast<uint16_t>(base & 0xffff),
        static_cast<uint8_t>(base >> 16), access,
        static_cast<uint8_t>(flags | ((limit >> 16) & 0xf)), static_cast<uint8_t>(base >> 24)
    };
}

#ifdef BROOK_IA32_ENTRY
// Set the accessed bits before write-protecting the table. Compat CS and
// user data cover the 32-bit address range, with D/B=1 and 4 KiB granularity.
inline constexpr GdtEntry GdtUser32Segment = GdtSegment(0, 0xfffff, 0xfb, 0xc0);
// The same descriptor not present: compat CS until the IA-32 entry runtime
// flag enables it (ia32_policy.h). A far transfer to it raises #NP in ring 3.
inline constexpr GdtEntry GdtUser32SegmentAbsent = GdtSegment(0, 0xfffff, 0x7b, 0xc0);
inline constexpr GdtEntry GdtUserDataSegment = GdtSegment(0, 0xfffff, 0xf3, 0xc0);
inline constexpr GdtEntry GdtUser64Segment = GdtSegment(0, 0xffff, 0xfb, 0x20);
#else
inline constexpr GdtEntry GdtUserDataSegment = GdtSegment(0, 0xffff, 0xf2, 0x00);
inline constexpr GdtEntry GdtUser64Segment = GdtSegment(0, 0xffff, 0xfa, 0x20);
#endif

// A 64-bit TSS descriptor occupies TWO consecutive 8-byte GDT slots.
struct TssDescriptor {
    uint16_t limitLow;
    uint16_t baseLow;
    uint8_t  baseMid;
    uint8_t  access;       // 0x89 = Present | Type=TSS available
    uint8_t  limitHighFlags;
    uint8_t  baseHigh;
    uint32_t baseUpper;
    uint32_t _reserved;
} __attribute__((packed));

struct GdtDescriptor {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

// 64-bit Task State Segment.
struct Tss64 {
    uint32_t _reserved0;
    uint64_t rsp[3];         // RSP0–RSP2: ring-transition stacks
    uint64_t _reserved1;
    uint64_t ist[7];         // IST1–IST7: interrupt stack table
    uint64_t _reserved2;
    uint16_t _reserved3;
    uint16_t ioBitmapOffset; // set to sizeof(Tss64) to disable I/O bitmap
} __attribute__((packed));

// Maximum CPUs supported.
static constexpr uint32_t GDT_MAX_CPUS = 64;

// Populate the GDT (with TSS), load it via lgdt, reload segment registers,
// and load the TSS via ltr.  Must be called before IdtInit.
void GdtInit();

// Initialise the AP's TSS and GDT descriptor. The AP loads its own table
// and TSS selector before it starts scheduling.
uint16_t GdtInitAp(uint32_t cpuIndex);

// Load the GDT and TSS selector on the current CPU (for AP use after GdtInitAp).
void GdtLoadOnAp(uint32_t cpuIndex, uint16_t tssSelector);

#ifdef BROOK_IA32_ENTRY
namespace brook { struct Ia32TlsState; }
void GdtInstallTls(const brook::Ia32TlsState& state);
// Make the compat CS descriptor present in every CPU's table (one-way).
void GdtEnableCompatCode();
#endif

// Set TSS.RSP0 — the kernel stack loaded by the CPU on ring 3 → ring 0
// transitions (interrupts, exceptions, but NOT SYSCALL).
void GdtSetTssRsp0(uint64_t stackTop);

// Per-CPU version: set RSP0 on a specific CPU's TSS.
void GdtSetTssRsp0ForCpu(uint32_t cpuIndex, uint64_t stackTop);

// Get the TSS for a specific CPU.
Tss64* GdtGetTss(uint32_t cpuIndex);

// Write-protect the shared GDT after AP startup in the default build.
// The opt-in IA-32 CPU-local tables contain live TLS slots.
void GdtWriteProtect();

// Base address of the per-CPU IST NMI stacks (g_nmiStacks[0][0]).  Each CPU's
// NMI runs on its own 4096-byte stack at base + cpuIndex*4096, so the panic NMI
// handler derives its CPU index from RSP without relying on GS (which may hold a
// user-mode base when the NMI lands).  Stride is exactly 4096 bytes.
extern "C" uint64_t GdtNmiStacksBase();
static constexpr uint64_t GDT_NMI_STACK_STRIDE = 4096;

// Immutable bootstrap/IST storage bounds; no locks or allocation.
bool GdtProfilerStackBounds(uint32_t cpu, uint64_t frame, uint64_t& base, uint64_t& end);

// Fault guard (fault_guard.cpp): integrity of the per-CPU descriptor state the
// CPU needs to deliver #DF. Bits of the returned mask; 0 = intact. Lock-free,
// interrupt safe. `onThisCpu` also compares GDTR and TR with the live values.
enum GdtIntegrityBit : uint32_t {
    GdtBadIstDoubleFault = 1u << 0,
    GdtBadIstNmi = 1u << 1,
    GdtBadIstMachineCheck = 1u << 2,
    GdtCanaryDoubleFault = 1u << 3,
    GdtCanaryNmi = 1u << 4,
    GdtCanaryMachineCheck = 1u << 5,
    GdtCanaryBootStack = 1u << 6,
    GdtBadKernelSegments = 1u << 7,
    GdtBadTssDescriptor = 1u << 8,
    GdtBadGdtr = 1u << 9,
    GdtBadTr = 1u << 10,
};
uint32_t GdtIntegrityCheck(uint32_t cpuIndex, bool onThisCpu);
// Rewrite the TSS IST pointers and descriptor of `cpuIndex` from their known
// values (the stacks themselves are not touched).
void GdtIntegrityRepair(uint32_t cpuIndex);
// CPU index owning the #DF or #MC IST stack that contains `address` (~0u if
// neither). Lets those handlers find their CPU without GS.
uint32_t GdtIstCpuFromAddress(uint64_t address);
// Machine-check IST stack bounds for `cpuIndex` (diagnostics).
bool GdtMachineCheckStackBounds(uint32_t cpuIndex, uint64_t& base, uint64_t& end);
