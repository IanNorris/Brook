#include "cpu_memory_type_batch.h"
#include "cpu.h"
#include "gdt.h"
#include "serial.h"
#include "cpu_memory_type.h"
#include "framebuffer_memory_type.h"
#include "cpu_execute_disable.h"
#include "smp.h"

// ---------------------------------------------------------------------------
// CR0 / CR4 bit definitions
// ---------------------------------------------------------------------------

// CR0
static constexpr uint64_t CR0_MP = (1ULL << 1);  // Monitor co-processor
static constexpr uint64_t CR0_EM = (1ULL << 2);  // Emulation (must be 0 for FPU)
static constexpr uint64_t CR0_NE = (1ULL << 5);  // Numeric Error (native FPU errors)

// CR4
static constexpr uint64_t CR4_OSFXSR    = (1ULL << 9);   // OS supports FXSAVE/FXRSTOR
static constexpr uint64_t CR4_OSXMMEXCPT = (1ULL << 10); // OS handles SIMD FP exceptions
static constexpr uint64_t CR4_OSXSAVE    = (1ULL << 18); // OS uses XSAVE/XRSTOR & enables AVX

static inline uint64_t ReadCr0() { uint64_t v; __asm__ volatile("mov %%cr0,%0":"=r"(v)); return v; }
static inline void     WriteCr0(uint64_t v) { __asm__ volatile("mov %0,%%cr0"::"r"(v)); }
static inline uint64_t ReadCr4() { uint64_t v; __asm__ volatile("mov %%cr4,%0":"=r"(v)); return v; }
static inline void     WriteCr4(uint64_t v) { __asm__ volatile("mov %0,%%cr4"::"r"(v):"memory"); }

static bool g_patFailed;
static uint32_t g_patInitialized;

bool CpuInitExecuteDisable()
{
    uint64_t before = 0, after = 0;
    const bool ready = brook::CpuEnableExecuteDisable(
        [](uint32_t leaf, uint32_t& a, uint32_t& b, uint32_t& c, uint32_t& d) {
            __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(leaf), "c"(0));
        }, [] { return ReadMsr(MSR_EFER); },
        [](uint64_t value) { WriteMsr(MSR_EFER, value); }, before, after);
    brook::SerialPrintf("CPU: execute-disable %s (EFER before=0x%lx after=0x%lx)\n",
                        ready ? "enabled" : "unavailable", before, after);
    return ready;
}

void CpuInitMemoryTypes()
{
    struct InterruptGuard {
        uint64_t flags;
        InterruptGuard() { __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory"); }
        ~InterruptGuard() { if (flags & (1u << 9)) __asm__ volatile("sti" ::: "memory"); }
    } interrupts;
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1), "c"(0));
    uint64_t target = 0;
    if (!(edx & (1u << 16)) || !brook::CpuPatWithWriteCombining(ReadMsr(0x277), target)) {
        __atomic_store_n(&g_patFailed, true, __ATOMIC_RELEASE);
        brook::SerialPuts("CPU: PAT layout unsupported; write-combining disabled\n");
        return;
    }
    __asm__ volatile("" ::: "memory");
    WriteMsr(0x277, target);
    __asm__ volatile("" ::: "memory");
    // Invalidate local translations after programming PAT. Slot4 has no users
    // until all admitted CPUs have completed this early startup path.
    const auto cr4 = ReadCr4();
    if (cr4 & (1u << 7)) {
        WriteCr4(cr4 & ~(uint64_t{1} << 7));
        WriteCr4(cr4);
    } else {
        uint64_t cr3;
        __asm__ volatile("mov %%cr3,%0; mov %0,%%cr3" : "=r"(cr3) :: "memory");
    }
    if (ReadMsr(0x277) != target) {
        __atomic_store_n(&g_patFailed, true, __ATOMIC_RELEASE);
        brook::SerialPuts("CPU: PAT readback failed; write-combining disabled\n");
        return;
    }
    __atomic_fetch_add(&g_patInitialized, 1, __ATOMIC_RELEASE);
    brook::SerialPrintf("CPU: PAT WC slot4 ready value=0x%lx\n", target);
}

extern "C" bool CpuWriteCombiningReady()
{
    return __atomic_load_n(&g_patInitialized, __ATOMIC_ACQUIRE) != 0 &&
           !__atomic_load_n(&g_patFailed, __ATOMIC_ACQUIRE);
}

static brook::FramebufferMtrrs g_framebufferMtrrs;
static bool ReadFramebufferMtrrs(brook::FramebufferMtrrs& result)
{
    uint32_t a,b,c,d;
    __asm__ volatile("cpuid":"=a"(a),"=b"(b),"=c"(c),"=d"(d):"a"(0),"c"(0));
    if(b!=0x756e6547 || d!=0x49656e69 || c!=0x6c65746e) return false; // GenuineIntel
    __asm__ volatile("cpuid":"=a"(a),"=b"(b),"=c"(c),"=d"(d):"a"(1),"c"(0));
    if((d&((1u<<12)|(1u<<16)))!=((1u<<12)|(1u<<16))) return false;
    uint64_t target=0,current=ReadMsr(0x277);
    if(!brook::CpuPatWithWriteCombining(current,target) || current!=target) return false;
    __asm__ volatile("cpuid":"=a"(a),"=b"(b),"=c"(c),"=d"(d):"a"(0x80000000u),"c"(0));
    if(a<0x80000008u) return false;
    __asm__ volatile("cpuid":"=a"(a),"=b"(b),"=c"(c),"=d"(d):"a"(0x80000008u),"c"(0));
    result.physicalBits=a&255;
    result.capability=ReadMsr(0xfe);result.defaults=ReadMsr(0x2ff);
    result.count=result.capability&255;
    if(result.count>32) return false;
    for(unsigned i=0;i<result.count;++i) {
        result.base[i]=ReadMsr(0x200+2*i);result.mask[i]=ReadMsr(0x201+2*i);
    }
    if(result.capability&(1ull<<8)) {
        result.fixed[0]=ReadMsr(0x250);result.fixed[1]=ReadMsr(0x258);result.fixed[2]=ReadMsr(0x259);
        for(unsigned i=0;i<8;++i) result.fixed[i+3]=ReadMsr(0x268+i);
    }
    return true;
}

bool CpuPrepareFramebufferWc(uint64_t begin,uint64_t end)
{
    if(ReadCr0()&((1ull<<30)|(1ull<<29))) return false;
    brook::FramebufferMtrrs snapshot;
    if(!ReadFramebufferMtrrs(snapshot) || !brook::FramebufferMtrrsAllowWc(snapshot,begin,end)) return false;
    g_framebufferMtrrs=snapshot;
    brook::SerialPrintf("CPU: framebuffer PAT=WC MTRR default=%u enabled=1 effective=WC (Intel)\n",
                        static_cast<unsigned>(snapshot.defaults&255));
    return true;
}

bool CpuFramebufferWcCompatible()
{
    brook::FramebufferMtrrs snapshot;
    return ReadFramebufferMtrrs(snapshot) && brook::FramebufferMtrrsEqual(snapshot,g_framebufferMtrrs);
}

bool CpuCaptureCacheSnapshot(brook::CpuCacheSnapshot& out)
{
    out={};struct InterruptGuard {uint64_t flags;
        InterruptGuard(){__asm__ volatile("pushfq; popq %0; cli":"=r"(flags)::"memory");}
        ~InterruptGuard(){if(flags&(1ull<<9))__asm__ volatile("sti":::"memory");}} guard;
    brook::FramebufferMtrrs before{},after{};const uint64_t cr0=ReadCr0();
    uint32_t a,b,c,d;__asm__ volatile("cpuid":"=a"(a),"=b"(b),"=c"(c),"=d"(d):"a"(1),"c"(0));
    if(!ReadFramebufferMtrrs(before))return false;
    const uint64_t pat=ReadMsr(0x277);
    if(!ReadFramebufferMtrrs(after) || !brook::FramebufferMtrrsEqual(before,after) ||
       ((cr0^ReadCr0())&((1ull<<30)|(1ull<<29))) || ReadMsr(0x277)!=pat)return false;
    out.mtrrs=before;out.pat=pat;out.cacheDisabled=(cr0&(1ull<<30))!=0;
    out.notWriteThrough=(cr0&(1ull<<29))!=0;out.clflush=(d&(1u<<19))!=0;
    out.clflushLine=((b>>8)&255)*8;out.valid=true;return true;
}

bool CpuObserveMemoryTypes(uint64_t page0,uint64_t page1,brook::CpuMemoryTypeObservation& out)
{
    out={};
    struct InterruptGuard {
        uint64_t flags;
        InterruptGuard(){__asm__ volatile("pushfq; popq %0; cli":"=r"(flags)::"memory");}
        ~InterruptGuard(){if(flags&(1ull<<9))__asm__ volatile("sti":::"memory");}
    } guard;
    brook::FramebufferMtrrs before{},after{};const auto cr0=ReadCr0();
    if(!ReadFramebufferMtrrs(before))return false;
    const uint64_t pat=ReadMsr(0x277);const auto cpu=brook::SmpCurrentCpuIndex();
    if(!ReadFramebufferMtrrs(after) || !brook::FramebufferMtrrsEqual(before,after) ||
       ((cr0^ReadCr0())&((1ull<<30)|(1ull<<29))) || ReadMsr(0x277)!=pat)return false;
    brook::CpuMemoryTypeObservation result{};result.cpu=cpu;result.patSlot0=uint8_t(pat&255);
    result.cacheDisabled=(cr0&(1ull<<30))!=0;result.notWriteThrough=(cr0&(1ull<<29))!=0;
    if(!brook::MtrrObservePage(before,page0,result.page0) || !brook::MtrrObservePage(before,page1,result.page1))return false;
    out=result;return true;
}

bool CpuObserveMemoryTypesBatch(const uint64_t* pages,unsigned count,brook::CpuMemoryTypeObservation* out)
{
    struct InterruptGuard {
        uint64_t flags;
        InterruptGuard(){__asm__ volatile("pushfq; popq %0; cli":"=r"(flags)::"memory");}
        ~InterruptGuard(){if(flags&(1ull<<9))__asm__ volatile("sti":::"memory");}
    } guard;
    struct Hw {
        uint64_t cr0(){return ReadCr0();}
        uint64_t pat(){return ReadMsr(0x277);}
        uint32_t cpu(){return brook::SmpCurrentCpuIndex();}
        bool mtrrs(brook::FramebufferMtrrs& m){return ReadFramebufferMtrrs(m);}
    } hw;
    return brook::CpuObserveMemoryTypesBatchWith(hw,pages,count,out);
}

void CpuInitFpu()
{
    // ---- CR0: enable native x87 FPU, disable software emulation ----
    uint64_t cr0 = ReadCr0();
    cr0 &= ~CR0_EM;   // clear EM — no software emulation
    cr0 |=  CR0_MP;   // set MP  — WAIT/FWAIT raises #NM if TS set
    cr0 |=  CR0_NE;   // set NE  — native FP error reporting (not legacy IRQ13)
    WriteCr0(cr0);

    // ---- FNINIT — put x87 FPU in known default state ----
    __asm__ volatile("fninit");

    // ---- CR4: tell the CPU the OS can handle SSE state ----
    uint64_t cr4 = ReadCr4();
    cr4 |= CR4_OSFXSR;     // OS supports FXSAVE/FXRSTOR (required to use SSE)
    cr4 |= CR4_OSXMMEXCPT; // OS handles #XM (SIMD floating-point exceptions)
    WriteCr4(cr4);

    brook::SerialPrintf("CPU: FPU/SSE enabled (CR0=0x%lx CR4=0x%lx)\n",
                        ReadCr0(), ReadCr4());

    // Report SSE4.2 — glibc ifunc resolvers use it to pick optimised paths.
    uint32_t ecx_val;
    __asm__ volatile("cpuid" : "=c"(ecx_val) : "a"(1) : "ebx", "edx");
    brook::SerialPrintf("CPU: SSE3=%s SSSE3=%s SSE4.1=%s SSE4.2=%s\n",
                        (ecx_val & (1U << 0)) ? "yes" : "no",
                        (ecx_val & (1U << 9)) ? "yes" : "no",
                        (ecx_val & (1U << 19)) ? "yes" : "no",
                        (ecx_val & (1U << 20)) ? "yes" : "no");

    CpuEnableXsaveAvx();
}

// Enable XSAVE-managed CPU state so AVX/AVX2 instructions don't #UD in user
// space.  Sets CR4.OSXSAVE and writes XCR0 = 0x7 (x87 | SSE | AVX).
//
    // The scheduler and profiler save/restore the full x87 + SSE + AVX state
    // with XSAVE/XRSTOR once this is enabled.
void CpuEnableXsaveAvx()
{
    // CPUID.1.ECX[26] = XSAVE supported by hardware.  qemu64 model lacks
    // it; -cpu host (KVM) and -cpu Skylake-Client and friends have it.
    uint32_t cpuid1_ecx = 0, cpuid1_edx = 0, cpuid1_ebx = 0;
    __asm__ volatile("cpuid"
                     : "=b"(cpuid1_ebx), "=c"(cpuid1_ecx), "=d"(cpuid1_edx)
                     : "a"(1));
    if (!(cpuid1_ecx & (1U << 26)))
    {
        brook::SerialPrintf("CPU: XSAVE not supported by HW; AVX disabled\n");
        return;
    }

    // Set CR4.OSXSAVE — required before XGETBV/XSETBV and before CPUID
    // reports OSXSAVE=1 to user-space (which glibc ifunc resolvers gate on).
    uint64_t cr4 = ReadCr4();
    cr4 |= CR4_OSXSAVE;
    WriteCr4(cr4);

    // Read current XCR0 (just for logging).
    uint32_t xcr0_lo = 0, xcr0_hi = 0;
    __asm__ volatile("xgetbv"
                     : "=a"(xcr0_lo), "=d"(xcr0_hi)
                     : "c"(0));

    // Always enable x87 (bit 0) + SSE (bit 1).  Add AVX (bit 2) iff
    // CPUID.1.ECX[28] is set — required by Intel SDM (don't enable a
    // state component the CPU doesn't advertise).
    uint32_t newXcr0 = xcr0_lo | 0x3;
    bool hasAvx = (cpuid1_ecx & (1U << 28)) != 0;
    if (hasAvx) newXcr0 |= 0x4;

    __asm__ volatile("xsetbv"
                     :
                     : "a"(newXcr0), "d"(0u), "c"(0u));

    // Also read AVX2 from CPUID.7.0.EBX[5] for diagnostic logging.
    uint32_t leaf7_ebx = 0;
    __asm__ volatile("cpuid"
                     : "=b"(leaf7_ebx)
                     : "a"(7u), "c"(0u)
                     : "edx");

    brook::SerialPrintf("CPU: XSAVE enabled (CR4.OSXSAVE=1, XCR0=0x%x, AVX=%s, AVX2=%s)\n",
                        newXcr0,
                        hasAvx ? "yes" : "no",
                        (leaf7_ebx & (1U << 5)) ? "yes" : "no");
}

bool CpuHasSse2()
{
    // CPUID leaf 1, EDX bit 26 = SSE2.  On x86-64 this is always true,
    // but check explicitly for correctness.
    uint32_t edx;
    __asm__ volatile("cpuid" : "=d"(edx) : "a"(1) : "ebx", "ecx");
    return (edx >> 26) & 1;
}

bool CpuHasRdrand()
{
    // CPUID leaf 1, ECX bit 30 = RDRAND support.
    uint32_t ecx;
    __asm__ volatile("cpuid" : "=c"(ecx) : "a"(1) : "ebx", "edx");
    return (ecx >> 30) & 1;
}

// ---------------------------------------------------------------------------
// SYSCALL / SYSRET MSR setup
// ---------------------------------------------------------------------------

#ifdef BROOK_IA32_ENTRY
extern "C" void Ia32RejectCstar();
#endif

void CpuInitSyscallMsrs(uint64_t lstarEntry)
{
    // STAR MSR: [63:48] = SYSRET CS/SS base, [47:32] = SYSCALL CS
    // SYSCALL: CS = STAR[47:32], SS = STAR[47:32] + 8
    // SYSRET:  SS = STAR[63:48] + 8, CS = STAR[63:48] + 16 (64-bit mode)
    uint64_t star = (static_cast<uint64_t>(GDT_STAR_USER) << 48) |
                    (static_cast<uint64_t>(GDT_STAR_KERNEL) << 32);
    WriteMsr(MSR_STAR, star);

    // LSTAR: the RIP that SYSCALL jumps to.
    WriteMsr(MSR_LSTAR, lstarEntry);

#ifdef BROOK_IA32_ENTRY
    // Leave SYSENTER disabled even if firmware set up its independent MSRs.
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "0"(1u), "2"(0u));
    if (edx & (1u << 11)) WriteMsr(0x174, 0); // IA32_SYSENTER_CS
    WriteMsr(MSR_CSTAR, reinterpret_cast<uint64_t>(&Ia32RejectCstar));
#else
    WriteMsr(MSR_CSTAR, 0);
#endif

    // FMASK: RFLAGS bits to clear on SYSCALL.
    // Clear IF (bit 9) so interrupts are disabled on entry.
    // Clear TF (bit 8) so we don't single-step the kernel entry.
    // Clear DF (bit 10) so string ops go forward.
    // Clear NT (bit 14) and AC (bit 18) so a user thread's flags cannot leak
    // into the kernel across SYSCALL (BRO-207). NT is the critical one: unlike
    // interrupt/trap gates, SYSCALL does NOT auto-clear NT, so a user RFLAGS
    // with NT=1 would run the kernel with NT set, get saved by context_switch,
    // and eventually crash on a naked handler's IRETQ (NT=1 makes IRETQ attempt
    // an unsupported nested-task return -> #GP(0)). AC is masked to match Linux
    // and to keep SMAP semantics well-defined regardless of CR4.SMAP.
    WriteMsr(MSR_FMASK,
             (1ULL << 9) | (1ULL << 8) | (1ULL << 10) | (1ULL << 14) | (1ULL << 18));

    // Enable the SCE (SysCall Enable) bit in EFER.
    uint64_t efer = ReadMsr(MSR_EFER);
    efer |= EFER_SCE;
    WriteMsr(MSR_EFER, efer);

    brook::SerialPrintf("CPU: SYSCALL/SYSRET enabled (STAR=0x%016lx LSTAR=0x%016lx)\n",
                        star, lstarEntry);
}

void CpuSetKernelGsBase(KernelCpuEnv* env)
{
    env->selfPtr = reinterpret_cast<uint64_t>(env);
    // Set GS.base so the kernel can access env via gs: directly.
    // MSR_KERNEL_GS_BASE is what SWAPGS swaps with — set to 0 (user GS).
    WriteMsr(MSR_GS_BASE, reinterpret_cast<uint64_t>(env));
    WriteMsr(MSR_KERNEL_GS_BASE, 0);
}
