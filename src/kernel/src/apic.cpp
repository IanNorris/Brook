#include "gdt.h"
#include "platform/quirks.h"
#include "kernel_constinit.h"
#include "ioapic_route_policy.h"
#include "apic.h"
#include "last_gasp.h"
#include "stall_watch.h"
#include "sched_watchdog.h"
#include "fault_guard.h"
#include "hard_lockup.h"
extern "C" void PlatformPowerResetWatchdogTick(uint64_t now);
#include "boot_timing.h"
#include "idt.h"
#include "gs_paranoid.h"
#include "fpu_irq.h"
#include "register_test.h"
#include "memory/virtual_memory.h"
#include "memory/physical_memory.h"
#include "serial.h"
#include "portio.h"
#include "smp.h"
#include "spinlock.h"
#include "panic.h"
#include "kvmclock.h"
#include "tsc_clock.h"
#include "tlb_wait_stats.h"
#include "tlb_ack_round.h"
#include "vmware_clock.h"
#include "vmware_clock_policy.h"
#include "tick_clock.h"
#include "runtime_accounting.h"
#include "timer_irq_arrivals.h"
#include "highres_runtime.h"
#include "scheduler.h"
#include "process.h"
#include "mouse.h"

// Declared at global scope in idt.cpp
void IdtInstallHandler(uint8_t vector, void* handler);

// Tagged placement new (freestanding: no <new>) for the timer IRQ slots.
struct BrookTimerSlotPlace{};
inline void* operator new(__SIZE_TYPE__,void* storage,BrookTimerSlotPlace) noexcept {return storage;}

namespace brook {

// Per-CPU lock diagnostics — indexed by CPU index.
LockDiagInfo g_lockDiag[MAX_CPUS] = {};

// ---------------------------------------------------------------------------
// Port I/O
// ---------------------------------------------------------------------------

// Short I/O delay using an unused port.
static inline void IoDelay()
{
    outb(0x80, 0);
}

// ---------------------------------------------------------------------------
// MSR access
// ---------------------------------------------------------------------------

static inline uint64_t ReadMsr(uint32_t msr)
{
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

static inline void WriteMsr(uint32_t msr, uint64_t val)
{
    __asm__ volatile("wrmsr" : : "c"(msr),
                     "a"(static_cast<uint32_t>(val)),
                     "d"(static_cast<uint32_t>(val >> 32)));
}

// ---------------------------------------------------------------------------
// LAPIC MMIO access
// ---------------------------------------------------------------------------

static uint64_t g_lapicVirt = 0;
static uint32_t g_timerTicksPerMs = 0;
static uint32_t g_timerTicksOrigCalibration = 0;  // snapshot of initial calibration for clamp

// Raw ISR invocation counter, only ever incremented by the BSP LAPIC timer
// ISR. Never adjusted by RTC nudge/slew code, so it reflects actual LAPIC
// firing rate and can be used as drift signal for rate correction.
volatile uint64_t g_lapicRawTickCount = 0;

// Epoch incremented whenever the rate changes. Each CPU's LAPIC timer ISR
// compares against its cached last-seen epoch and reprograms its local
// TIMER_INIT_CNT from g_timerTicksPerMs when stale. Avoids needing IPIs.
static volatile uint32_t g_timerRateEpoch = 0;
static constexpr uint32_t MAX_CPUS_FOR_RATE_CACHE = 32;
static volatile uint32_t g_lastSeenRateEpoch[MAX_CPUS_FOR_RATE_CACHE] = {};

static inline uint32_t LapicRead(uint32_t offset)
{
    return *reinterpret_cast<volatile uint32_t*>(g_lapicVirt + offset);
}

static inline void LapicWrite(uint32_t offset, uint32_t val)
{
    *reinterpret_cast<volatile uint32_t*>(g_lapicVirt + offset) = val;
}

// ---------------------------------------------------------------------------
// Step 1: Disable the legacy 8259 PIC
// ---------------------------------------------------------------------------

static void DisablePic()
{
    // Send ICW1 to both PICs.
    outb(0x20, 0x11);  IoDelay();
    outb(0xA0, 0x11);  IoDelay();
    // ICW2: remap master → vectors 32-39, slave → vectors 40-47.
    outb(0x21, 0x20);  IoDelay();
    outb(0xA1, 0x28);  IoDelay();
    // ICW3: cascade.
    outb(0x21, 0x04);  IoDelay();
    outb(0xA1, 0x02);  IoDelay();
    // ICW4: 8086 mode.
    outb(0x21, 0x01);  IoDelay();
    outb(0xA1, 0x01);  IoDelay();
    // Mask ALL interrupts on both PICs.
    outb(0x21, 0xFF);
    outb(0xA1, 0xFF);
    SerialPuts("APIC: 8259 PIC disabled\n");
}

// ---------------------------------------------------------------------------
// Step 2: Enable LAPIC via IA32_APIC_BASE MSR
// ---------------------------------------------------------------------------

static constexpr uint32_t IA32_APIC_BASE_MSR   = 0x1B;
static constexpr uint64_t APIC_BASE_GLOBAL_EN  = (1ULL << 11);

static bool EnableLapicMsr()
{
    uint64_t base = ReadMsr(IA32_APIC_BASE_MSR);
    base |= APIC_BASE_GLOBAL_EN;
    WriteMsr(IA32_APIC_BASE_MSR, base);

    // Verify it's still enabled.
    uint64_t verify = ReadMsr(IA32_APIC_BASE_MSR);
    if (!(verify & APIC_BASE_GLOBAL_EN))
    {
        SerialPuts("APIC: failed to enable via MSR\n");
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Step 3: Map LAPIC MMIO into virtual address space
// ---------------------------------------------------------------------------

static bool MapLapic(uint64_t physBase)
{
    // LAPIC is a single 4KB page.
    g_lapicVirt = VmmAllocPages(1, VMM_WRITABLE, MemTag::Device, KernelPid).raw();
    if (g_lapicVirt == 0)
    {
        SerialPuts("APIC: failed to allocate virtual page for LAPIC\n");
        return false;
    }

    // Remap the allocated virtual page to the LAPIC physical page.
    // VmmAllocPages already mapped a physical page there — unmap it first,
    // free the backing page, then map LAPIC physical.
    PhysicalAddress oldPhys = VmmVirtToPhys(KernelPageTable, VirtualAddress(g_lapicVirt));
    VmmUnmapPage(KernelPageTable, VirtualAddress(g_lapicVirt));
    if (oldPhys) PmmFreePage(oldPhys);

    // PAT slot3 (PCD|PWT) is UC: register accesses must not use a RAM cache type.
    if (!VmmMapPage(KernelPageTable, VirtualAddress(g_lapicVirt), PhysicalAddress(physBase),
                    VMM_WRITABLE | VMM_NO_EXEC | VMM_CACHE_DISABLE | VMM_WRITE_THRU,
                    MemTag::Device, KernelPid))
    {
        SerialPuts("APIC: failed to map LAPIC MMIO\n");
        return false;
    }

    SerialPrintf("APIC: LAPIC mapped phys 0x%p → virt 0x%p\n",
                 reinterpret_cast<void*>(physBase),
                 reinterpret_cast<void*>(g_lapicVirt));
    return true;
}

// ---------------------------------------------------------------------------
// Step 4: Software-enable the LAPIC and set spurious vector
// ---------------------------------------------------------------------------

static void SoftEnableLapic()
{
    // Set spurious interrupt vector and enable bit.
    LapicWrite(LapicReg::SVR,
               LAPIC_SVR_ENABLE | LAPIC_SPURIOUS_VECTOR);

    // Zero the Task Priority Register — accept all interrupt classes.
    LapicWrite(LapicReg::TPR, 0);
}

// ---------------------------------------------------------------------------
// LAPIC timer spurious ISR — just send EOI.
// ---------------------------------------------------------------------------

// Compatibility cache for older modules. Current callers use ApicTickCount().
// Stable elapsed samples publish a global monotonic floor; IRQ counts remain
// separate and are never interpreted as precise service/wall time on KVM.
volatile uint64_t g_lapicTickCount = 0;
enum TickElapsedSource : uint32_t { TickIrqs, TickPvclock, TickVmwareTsc, TickNativeTsc };
static uint32_t g_tickSource = TickIrqs;
static uint64_t g_tickOriginNs = 0;
static uint64_t g_tickOriginTsc = 0;
static uint64_t g_tickOriginMs = 0;
static uint64_t g_tickRejectedSamples = 0;
static uint64_t g_timerRateAdjustments = 0;

bool ApicInitElapsedClock()
{
    if (__atomic_load_n(&g_tickSource, __ATOMIC_ACQUIRE)!=TickIrqs) return true;
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    bool selected = __atomic_load_n(&g_tickSource, __ATOMIC_ACQUIRE)!=TickIrqs;
    if (!selected) {
        uint64_t now = 0;
        if (KvmClockReadStableNs(&now)) {
            g_tickOriginNs = now;
            g_tickOriginMs = __atomic_load_n(&g_lapicTickCount, __ATOMIC_ACQUIRE);
            __atomic_store_n(&g_tickSource, uint32_t(TickPvclock), __ATOMIC_RELEASE);
            selected = true;
            SerialPrintf("APIC: elapsed clock KVM pvclock (origin_ms=%lu)\n", g_tickOriginMs);
        } else if (VmwareClockReadTicks(&now)) {
            g_tickOriginTsc=now;
            g_tickOriginMs=__atomic_load_n(&g_lapicTickCount,__ATOMIC_ACQUIRE);
            __atomic_store_n(&g_tickSource,uint32_t(TickVmwareTsc),__ATOMIC_RELEASE);
            selected=true;
            SerialPrintf("APIC: elapsed clock VMware TSC (origin_ms=%lu khz=%u)\n",
                         g_tickOriginMs,VmwareClockTscKhz());
        }
    }
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
    return selected;
}

// Called by TscClockSelect with interrupts disabled, after the TSC clock has
// been anchored to the current delivered-tick count. Delivered ticks keep
// driving the scheduler; elapsed milliseconds now follow the TSC.
void ApicSelectTscElapsedClock()
{
    if (__atomic_load_n(&g_tickSource, __ATOMIC_ACQUIRE)!=TickIrqs || !TscClockAvailable()) return;
    g_tickOriginMs = __atomic_load_n(&g_lapicTickCount, __ATOMIC_ACQUIRE);
    __atomic_store_n(&g_tickSource, uint32_t(TickNativeTsc), __ATOMIC_RELEASE);
    SerialPrintf("APIC: elapsed clock invariant TSC (origin_ms=%lu)\n", g_tickOriginMs);
}

// Forward-declare scheduler tick (defined in scheduler.cpp).
void SchedulerTimerTick(bool allowPreempt, const TimerWakeToken* timerProbe,bool periodicTimer,uint64_t interruptedRip,TimerIrqSchedulerStages* stages);

uint64_t SchedulerContextSwitchGeneration(unsigned cpu);

// Forward-declare thread state dump (defined in scheduler.cpp).
void SchedulerDumpThreadStates();

// Forward-declare profiler sample (defined in profiler.cpp).
void ProfilerSample(uint64_t interruptedRip, uint64_t interruptedCs, uint64_t interruptedRbp);

// Forward-declare RTC recalibration (defined in rtc.cpp).
void RtcRecalibrateLapic();

// Validate the iret frame on the stack before iretq.  Called from the naked
// timer ISR after LapicTimerHandlerInner returns but before we pop registers.
// The iret frame starts 120 bytes above the current RSP (15 pushed GPRs).
//
// frame layout: [RIP, CS, RFLAGS, RSP, SS]  (each 8 bytes)
extern "C" __attribute__((used))
void ValidateIretFrame(const uint64_t* frame)
{
    uint64_t rip    = frame[0];
    uint64_t cs     = frame[1];
    uint64_t rflags = frame[2];
    uint64_t rsp    = frame[3];
    uint64_t ss     = frame[4];

    bool bad = false;

    // Validate CS is a known selector
    if (cs != GDT_KERNEL_CODE && cs != GDT_USER_CODE &&
        cs != (GDT_USER_CODE & ~3u) && !GdtIsCompatCode(cs))
    {
        SerialPrintf("!!! IRET VALIDATE: bad CS=0x%lx\n", cs);
        bad = true;
    }

    // Validate SS matches expected value for the privilege level
    uint64_t expectedSs = (cs & 3) ? GDT_USER_DATA : GDT_KERNEL_DATA;
    if (ss != expectedSs && ss != 0)
    {
        SerialPrintf("!!! IRET VALIDATE: bad SS=0x%lx (expected 0x%lx) CS=0x%lx\n",
                     ss, expectedSs, cs);
        bad = true;
    }

    // Validate RIP is canonical
    uint64_t ripTop = rip >> 47;
    if (ripTop != 0 && ripTop != 0x1FFFF)
    {
        SerialPrintf("!!! IRET VALIDATE: non-canonical RIP=0x%lx\n", rip);
        bad = true;
    }

    // Validate RSP is canonical
    uint64_t rspTop = rsp >> 47;
    if (rspTop != 0 && rspTop != 0x1FFFF)
    {
        SerialPrintf("!!! IRET VALIDATE: non-canonical RSP=0x%lx\n", rsp);
        bad = true;
    }

    // Check GDT entry for SS=0x10 (kernel data segment)
    // Read GDTR to get GDT base
    struct { uint16_t limit; uint64_t base; } __attribute__((packed)) gdtr;
    __asm__ volatile("sgdt %0" : "=m"(gdtr));
    auto* gdt = reinterpret_cast<const uint8_t*>(gdtr.base);
    // GDT[2] = offset 0x10, access byte is at offset 5 within the entry
    uint8_t access = gdt[0x10 + 5];
    if (access != 0x92 && access != 0x93)
    {
        SerialPrintf("!!! IRET VALIDATE: GDT[2] access=0x%x (expected 0x92/0x93)\n",
                     access);
        bad = true;
    }

    if (bad)
    {
        SerialPrintf("!!! IRET frame: RIP=0x%lx CS=0x%lx RFLAGS=0x%lx RSP=0x%lx SS=0x%lx\n",
                     rip, cs, rflags, rsp, ss);
        SerialPrintf("!!! GDT base=0x%lx limit=0x%x\n", gdtr.base, gdtr.limit);
        // Dump GDT entries 0-5
        auto* gdtEntries = reinterpret_cast<const uint64_t*>(gdtr.base);
        for (int i = 0; i < 6; i++)
            SerialPrintf("!!!   GDT[%d] = 0x%016lx\n", i, gdtEntries[i]);

        // Halt this CPU
        __asm__ volatile("cli\n\thlt");
    }
}

static SpinLock g_timerIrqControlLock;
struct alignas(64) TimerIrqArrivalSlot {
    SpinLock lock;TimerIrqArrivalModel model;uint64_t dropped=0;
};
// The arrival model has non-zero sentinels; as a constant-initialised array it
// sat in .data (~230 KB). Raw .bss storage, constructed by
// TimerIrqArrivalSlotsInit() at the start of ApicInit (BSP, before the LAPIC
// timer runs). Every path checks g_timerIrqSlotsReady; samples need an odd
// epoch, which only TimerIrqArrivalsChange (after init) publishes.
alignas(TimerIrqArrivalSlot) static uint8_t g_timerIrqSlotStorage[sizeof(TimerIrqArrivalSlot)*MAX_CPUS];
static bool g_timerIrqSlotsReady=false;
#define g_timerIrqSlots (reinterpret_cast<TimerIrqArrivalSlot*>(g_timerIrqSlotStorage))
static void TimerIrqArrivalSlotsInit(){
    if(__atomic_load_n(&g_timerIrqSlotsReady,__ATOMIC_ACQUIRE))return;
    for(unsigned cpu=0;cpu<MAX_CPUS;++cpu)new(&g_timerIrqSlots[cpu],BrookTimerSlotPlace{}) TimerIrqArrivalSlot{};
    __atomic_store_n(&g_timerIrqSlotsReady,true,__ATOMIC_RELEASE);
}
static uint64_t g_timerIrqEpoch=0;
static bool g_timerIrqExhausted=false;
static void TimerIrqArrivalsChange(bool enabled,bool clear){
    if(!__atomic_load_n(&g_timerIrqSlotsReady,__ATOMIC_ACQUIRE))return;
    // Caller holds control lock. Publish off before resetting individual CPU
    // slots; a delayed old IRQ sample is rejected by the slot's new epoch.
    const auto old=__atomic_load_n(&g_timerIrqEpoch,__ATOMIC_ACQUIRE);
    __atomic_store_n(&g_timerIrqEpoch,old&~uint64_t(1),__ATOMIC_RELEASE);
    if(g_timerIrqExhausted || old>~uint64_t(0)-2)g_timerIrqExhausted=true;
    const uint64_t epoch=g_timerIrqExhausted?0:((old&~uint64_t(1))+2)|(enabled?1:0);
    for(unsigned cpu=0;cpu<MAX_CPUS;++cpu){
        SpinLockAcquire(&g_timerIrqSlots[cpu].lock);
        if(clear)g_timerIrqSlots[cpu].model.Reset(epoch);else g_timerIrqSlots[cpu].model.SetEpoch(epoch);
        SpinLockRelease(&g_timerIrqSlots[cpu].lock);
    }
    __atomic_store_n(&g_timerIrqEpoch,epoch,__ATOMIC_RELEASE);
}
void TimerIrqArrivalsEnable(bool enabled){
    SpinLockAcquire(&g_timerIrqControlLock);TimerIrqArrivalsChange(enabled,enabled);SpinLockRelease(&g_timerIrqControlLock);
}
void TimerIrqArrivalsReset(){
    SpinLockAcquire(&g_timerIrqControlLock);
    TimerIrqArrivalsChange(__atomic_load_n(&g_timerIrqEpoch,__ATOMIC_ACQUIRE)&1,true);
    SpinLockRelease(&g_timerIrqControlLock);
}
uint64_t TimerIrqArrivalsEpoch(){return __atomic_load_n(&g_timerIrqEpoch,__ATOMIC_ACQUIRE);}
unsigned TimerIrqArrivalsCpuCapacity(){return MAX_CPUS;}
TimerIrqArrivalSnapshot TimerIrqArrivalsRead(unsigned cpu){
    if(cpu>=MAX_CPUS || !__atomic_load_n(&g_timerIrqSlotsReady,__ATOMIC_ACQUIRE))return {};
    SpinLockAcquire(&g_timerIrqSlots[cpu].lock);auto s=g_timerIrqSlots[cpu].model.Snapshot();SpinLockRelease(&g_timerIrqSlots[cpu].lock);
    s.contended=__atomic_load_n(&g_timerIrqSlots[cpu].dropped,__ATOMIC_RELAXED);return s;
}

static SpinLock g_timerWakeLock;
static TimerWakeTimingModel g_timerWake;
static uint64_t g_timerWakeEpoch=0,g_timerWakeEntryDrops=0,g_timerWakeRecordDrops=0;
static void TimerWakeDrop(uint64_t* counter){
    auto old=__atomic_load_n(counter,__ATOMIC_RELAXED);
    while(old!=~uint64_t(0) && !__atomic_compare_exchange_n(counter,&old,old+1,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED)){}
}
static TimerIrqHandlerToken TimerIrqArrivalsObserve(uint64_t rip,uint64_t cs){
    const auto epoch=TimerIrqArrivalsEpoch();if(!(epoch&1))return {};
    const unsigned cpu=SmpCurrentCpuIndex();if(cpu>=MAX_CPUS)return {};
    uint64_t now=0;if(!ReadStableElapsedClockNs(&now))now=0;
    if(!SpinLockTryAcquire(&g_timerIrqSlots[cpu].lock)){TimerWakeDrop(&g_timerIrqSlots[cpu].dropped);return {};}
    const auto token=g_timerIrqSlots[cpu].model.Observe(epoch,now,rip,cs,cpu,SchedulerContextSwitchGeneration(cpu));
    SpinLockRelease(&g_timerIrqSlots[cpu].lock);return token;
}
static void TimerIrqHandlerComplete(const TimerIrqHandlerToken& token,uint64_t scheduler,const TimerIrqSchedulerStages& stages){
    if(!token.epoch || token.cpu>=MAX_CPUS)return;
    const unsigned cpu=SmpCurrentCpuIndex();
    uint64_t end=0;if(!ReadStableElapsedClockNs(&end))end=0;
    auto& slot=g_timerIrqSlots[token.cpu];
    if(!SpinLockTryAcquire(&slot.lock)){TimerWakeDrop(&slot.dropped);return;}
    slot.model.Complete(token,scheduler,end,cpu,SchedulerContextSwitchGeneration(cpu),&stages);SpinLockRelease(&slot.lock);
}
void TimerWakeTimingEnable(bool enabled){
    SpinLockAcquire(&g_timerWakeLock);g_timerWake.Enable(enabled);
    __atomic_store_n(&g_timerWakeEpoch,g_timerWake.Epoch(),__ATOMIC_RELEASE);SpinLockRelease(&g_timerWakeLock);
}
void TimerWakeTimingReset(){
    SpinLockAcquire(&g_timerWakeLock);g_timerWake.Reset();
    __atomic_store_n(&g_timerWakeEpoch,g_timerWake.Epoch(),__ATOMIC_RELEASE);SpinLockRelease(&g_timerWakeLock);
}
TimerWakeSnapshot TimerWakeTimingRead(){
    SpinLockAcquire(&g_timerWakeLock);auto s=g_timerWake.Snapshot();SpinLockRelease(&g_timerWakeLock);
    s.contendedEntries=__atomic_load_n(&g_timerWakeEntryDrops,__ATOMIC_RELAXED);
    s.contendedRecords=__atomic_load_n(&g_timerWakeRecordDrops,__ATOMIC_RELAXED);return s;
}
uint64_t TimerWakeTimingNow(){uint64_t now=0;return ReadStableElapsedClockNs(&now)?now:0;}
TimerWakeToken TimerWakeTimingBegin(uint64_t rip,uint64_t cs){
    const auto epoch=__atomic_load_n(&g_timerWakeEpoch,__ATOMIC_ACQUIRE);
    if(!(epoch&1) || ApicGetId()!=0)return {};
    const bool available=KvmStealAvailable(0);
    const auto sample=RuntimeReadSample(available,[](uint64_t* wall){return ReadStableElapsedClockNs(wall);},
        [](uint64_t* steal){return KvmStealReadNs(0,steal);});
    const auto now=sample.valid?sample.wallNs:TimerWakeTimingNow();
    if(!SpinLockTryAcquire(&g_timerWakeLock)){TimerWakeDrop(&g_timerWakeEntryDrops);return {};}
    const auto t=g_timerWake.Begin(epoch,now,rip,cs,available && sample.valid,sample.stealNs);SpinLockRelease(&g_timerWakeLock);return t;
}
void TimerWakeTimingComplete(const TimerWakeToken& t,uint64_t scheduler,uint64_t runtime,
                             uint64_t scan,uint64_t end,uint32_t candidates,uint64_t afterBsp,uint32_t completionCpu){
    if(!SpinLockTryAcquire(&g_timerWakeLock)){TimerWakeDrop(&g_timerWakeRecordDrops);return;}
    g_timerWake.Complete(t,scheduler,runtime,scan,end,candidates,afterBsp,completionCpu);SpinLockRelease(&g_timerWakeLock);
}

namespace {
struct HighresLocalClockEvent {
    uint64_t nextPeriodic = 0;
    uint64_t programmed = HighresNoDeadline;
};
HighresLocalClockEvent g_highresClock[MAX_CPUS];
uint64_t g_highresRequest = HighresModeRequest(0, false);
#if defined(BROOK_HIGHRES_TRANSIENT)
uint64_t g_highresAcks[MAX_CPUS];

bool CanChangeHighresMode(uint64_t epoch)
{
    return g_lapicVirt && g_timerTicksPerMs && SmpGetCpuCount() && epoch != (~uint64_t(0) >> 2);
}

bool CanEnableHighresMode()
{
    uint64_t now;
    // RTC rate correction owns TIMER_INIT_CNT in IRQ-count clock mode. Where
    // the LAPIC timer interrupt is lost in deep C-states (platform quirk,
    // the Dell XPS 13 9343) one-shot deadlines are not offered at all.
    return __atomic_load_n(&g_tickSource, __ATOMIC_ACQUIRE) != TickIrqs &&
           !platform::QuirkActive(platform::Quirk::LapicTimerLostDeepCState) &&
           ReadStableElapsedClockNs(&now);
}

void PublishHighresMode(uint32_t cpu, uint64_t request, HighresTimerMode mode)
{
    const auto old = __atomic_load_n(&g_highresAcks[cpu], __ATOMIC_RELAXED);
    if (mode == HighresTimerMode::Periodic && old == HighresModeAck(request, HighresTimerMode::ClockFallback))
        return; // An unstable restoration remains visible for this request.
    const uint64_t ack = HighresModeAck(request, mode);
    if (old == ack) return;
    constexpr uint32_t modeMask = 3u << 17;
    const uint32_t expected = mode == HighresTimerMode::OneShot ? 0 : LAPIC_TIMER_PERIODIC;
    const auto observed = LapicRead(LapicReg::LVT_TIMER);
    const bool matches = (observed & (modeMask | LAPIC_TIMER_MASKED | 0xff)) ==
                         (expected | LAPIC_TIMER_VECTOR);
    __atomic_store_n(&g_highresAcks[cpu],
                     matches ? ack : HighresModeAck(request, HighresTimerMode::Unseen), __ATOMIC_RELEASE);
}

HighresModeStatus ObserveHighresMode(uint64_t request)
{
    HighresModeTotals totals{};
    for (uint32_t cpu = 0; cpu < SmpGetCpuCount(); ++cpu) {
        const auto ack = __atomic_load_n(&g_highresAcks[cpu], __ATOMIC_ACQUIRE);
        totals.Observe(request, ack);
    }
    const auto epoch = HighresModeEpoch(request);
    const bool canChange = CanChangeHighresMode(epoch);
    return {epoch, HighresModeRequested(request), totals.participants,
            totals.periodic, totals.oneShot, totals.pending, totals.clockFallback,
            canChange && CanEnableHighresMode(), canChange};
}
#endif

bool ReadHighresClock(uint64_t& now)
{
    return ReadStableElapsedClockNs(&now);
}

void ProgramHighres(HighresLocalClockEvent& clock, uint64_t now, uint64_t deadline)
{
    clock.programmed = deadline < clock.nextPeriodic ? deadline : clock.nextPeriodic;
    LapicWrite(LapicReg::TIMER_INIT_CNT, HighresLapicCount(now, clock.programmed, g_timerTicksPerMs));
}
}

bool ApicEnableHighresDeadlines()
{
    uint64_t now;
    if (!g_lapicVirt || !g_timerTicksPerMs || !ReadHighresClock(now)) return false;
    __atomic_store_n(&g_highresRequest, HighresModeRequest(0, true), __ATOMIC_RELEASE);
    SerialPuts("features: highres-deadline=on (LAPIC one-shot)\n");
    return true;
}

bool ApicHighresDeadlinesEnabled()
{
    return HighresModeRequested(__atomic_load_n(&g_highresRequest, __ATOMIC_ACQUIRE));
}

bool ApicReadHighresLocalClock(uint64_t& now)
{
    // The ready lock masks IRQs so local mode cannot change under the caller.
    if (!ApicHighresDeadlinesEnabled()) return false;
    return g_highresClock[SmpCurrentCpuIndex()].nextPeriodic && ReadHighresClock(now);
}

#if defined(BROOK_HIGHRES_TRANSIENT)
HighresModeStatus ApicHighresModeStatus()
{
    return ObserveHighresMode(__atomic_load_n(&g_highresRequest, __ATOMIC_ACQUIRE));
}

HighresModeResult ApicRequestHighresModeLocked(bool on, const uint64_t* expectedEpoch,
                                             uint64_t* admittedEpoch)
{
    const uint64_t request = __atomic_load_n(&g_highresRequest, __ATOMIC_RELAXED);
    const uint64_t epoch = HighresModeEpoch(request);
    if (!HighresModeMatches(request, expectedEpoch)) return HighresModeResult::Stale;
    if (!CanChangeHighresMode(epoch))
        return HighresModeResult::Unavailable;
    const uint64_t next = HighresModeNext(request, on);
    if (on && (next != request || expectedEpoch) && !CanEnableHighresMode())
        return HighresModeResult::Unavailable;
    // Do not restart admission before all CPUs have acted on Off. Allow Off
    // to supersede an incomplete On, including permanent clock fallback.
    if (next != request) {
        if (on && epoch && ObserveHighresMode(request).pending) return HighresModeResult::Busy;
        __atomic_store_n(&g_highresRequest, next, __ATOMIC_RELEASE);
    }
    if (admittedEpoch) *admittedEpoch = HighresModeEpoch(next);
    return HighresModeResult::Accepted;
}
#endif

void ApicAdvanceHighresDeadline(uint64_t deadline)
{
    auto& clock = g_highresClock[SmpCurrentCpuIndex()];
    uint64_t now;
    if (deadline < clock.programmed && ReadHighresClock(now))
        ProgramHighres(clock, now, deadline);
}

// C handler called from the naked ISR wrapper below.
// interruptedRip/interruptedCs/interruptedRbp are passed from the naked
// handler (extracted from the CPU interrupt frame on the stack).
void TlbEpochFlushLocal();  // BRO-179 passive epoch flush (defined below)
extern "C" void LapicTimerHandlerInner(uint64_t interruptedRip, uint64_t interruptedCs,
                                    uint64_t interruptedRbp, uint64_t interruptedRsp)
{
    // BRO-166 invariant guard. In ring 0 the active GS base must be this CPU's
    // KernelCpuEnv (a kernel-canonical, high-half address). If a SWAPGS
    // imbalance left it at the user value (0, or any non-kernel address) the
    // first gs-relative access below (e.g. SmpCurrentCpuIndex's gs:176) would
    // #PF at a low address — or silently read garbage and corrupt g_perCpu[].
    // Read the base via rdmsr (NOT gs-relative — a gs read would itself fault
    // when the base is 0) and fail loudly with the interrupted context instead.
    {
        constexpr uint32_t IA32_GS_BASE_MSR = 0xC0000101;
        uint64_t gsBase = ReadMsr(IA32_GS_BASE_MSR);
        if (gsBase < 0xFFFF800000000000ULL)
        {
            KernelPanic("BRO-166: LAPIC timer ISR with bad GS base 0x%lx — "
                        "interrupted RIP=0x%lx CS=0x%lx RBP=0x%lx",
                        gsBase, interruptedRip, interruptedCs, interruptedRbp);
        }
    }

    bool highresEoi = false;
    bool highresClockUnstable = false;
    bool timerModeOwnsRate = false;
    const uint64_t request = __atomic_load_n(&g_highresRequest, __ATOMIC_ACQUIRE);
    const bool requested = HighresModeRequested(request);
    const uint64_t epoch = HighresModeEpoch(request);
    if (requested || epoch) {
        const uint32_t cpu = SmpCurrentCpuIndex();
        auto& clock = g_highresClock[cpu];
        const bool wasOneShot = clock.nextPeriodic != 0;
        const bool hasWait = SchedulerHighresEarliest(cpu) != HighresNoDeadline;
        const bool sampleClock = requested || wasOneShot || hasWait;
        // Read the countdown before the timestamp so sampling overhead
        // cannot bring the next coarse boundary forward.
        const uint32_t remaining = epoch && requested && !wasOneShot ?
                                   LapicRead(LapicReg::TIMER_CUR_CNT) : 0;
        uint64_t now = 0;
        const bool stable = sampleClock && ReadHighresClock(now);
        highresClockUnstable = sampleClock && !stable;
        const auto plan = HighresPlanIrq(clock.nextPeriodic, clock.programmed, requested, stable, now);
        if (plan.action == HighresTimerAction::BeginOneShot) {
            const uint64_t delay = epoch ? HighresPeriodicRemainderNs(remaining, g_timerTicksPerMs) :
                                           HighresPeriodNs;
            clock.nextPeriodic = now + delay;
            LapicWrite(LapicReg::LVT_TIMER, LAPIC_TIMER_VECTOR);
        } else if (plan.action == HighresTimerAction::RestorePeriodic) {
            // Consume this existing coarse boundary once. The hardware
            // reloads at the original calibrated cadence after the handoff.
            clock = {};
            LapicWrite(LapicReg::LVT_TIMER, LAPIC_TIMER_PERIODIC | LAPIC_TIMER_VECTOR);
            LapicWrite(LapicReg::TIMER_INIT_CNT, g_timerTicksPerMs);
            const uint32_t lapic = LapicRead(LapicReg::ID) >> 24;
            if (lapic < MAX_CPUS_FOR_RATE_CACHE)
                g_lastSeenRateEpoch[lapic] = g_timerRateEpoch;
        } else if (plan.action == HighresTimerAction::KeepOneShot) {
            clock.nextPeriodic = HighresNextBoundary(clock.nextPeriodic, now);
        }
        timerModeOwnsRate = wasOneShot || clock.nextPeriodic;
        bool ready = false;
        if (timerModeOwnsRate || hasWait) {
            LapicWrite(LapicReg::EOI, 0);
            highresEoi = true;
            // Off leaves existing generations and exact deadlines intact.
            // Their same heap is serviced at the owning periodic IRQ.
            ready = stable ? SchedulerHighresExpire(cpu, now) : SchedulerHighresClockFallback(cpu);
        }
        if (clock.nextPeriodic) {
            uint64_t after = now;
            ReadHighresClock(after);
            ProgramHighres(clock, after, SchedulerHighresEarliest(cpu));
        }
#if defined(BROOK_HIGHRES_TRANSIENT)
        PublishHighresMode(cpu, request, clock.nextPeriodic ? HighresTimerMode::OneShot :
                          highresClockUnstable ? HighresTimerMode::ClockFallback :
                                                 HighresTimerMode::Periodic);
#endif
        if (!plan.coarseTick) {
            // Deadline-only IRQ: no periodic scheduler or profiler sample,
            // including the clock-loss path using the last programmed target.
            if (ready) SchedulerHighresDispatchIdle(cpu);
            return;
        }
    }
#if defined(BROOK_HIGHRES_TRANSIENT)
    else {
        // Even before the first transient request, acknowledge the actual
        // boot mode from each local LAPIC timer interrupt.
        PublishHighresMode(SmpCurrentCpuIndex(), request, HighresTimerMode::Periodic);
    }
#endif

    const auto peerProbe=TimerIrqArrivalsObserve(interruptedRip,interruptedCs);
    const auto timerProbe=TimerWakeTimingBegin(interruptedRip,interruptedCs);
    if (!highresEoi) LapicWrite(LapicReg::EOI, 0);
    if (__atomic_load_n(&g_hardLockupNmiRequested, __ATOMIC_RELAXED)) HardLockupTick();
    brook::StallWatchTick(interruptedRip);
    brook::SchedWatchdogTick(interruptedRip, interruptedCs);
    brook::FaultGuardTick(SmpCurrentCpuIndex());
    brook::LastGaspTick(SmpCurrentCpuIndex(), interruptedRip, interruptedCs, interruptedRsp);
    if (SmpCurrentCpuIndex() == 0) SerialDeferredDrain();

    // BRO-179: passive TLB-epoch flush. If the quarantine drainer has bumped the
    // epoch, this CPU does its full flush here (IF=1 safe point) and publishes,
    // letting the drainer release frames once every CPU has flushed. Cheap no-op
    // when up to date.
    TlbEpochFlushLocal();

    // Only BSP counts delivered timer interrupts. Every CPU refreshes stable
    // elapsed time so AP slices do not depend on BSP interrupt availability.
    // Using LAPIC ID check (cheaper than SmpCurrentCpuIndex).
    uint8_t cpuId = static_cast<uint8_t>(LapicRead(LapicReg::ID) >> 24);
    if (cpuId == 0)
    {
        __atomic_add_fetch(&g_lapicRawTickCount, 1, __ATOMIC_RELAXED);
        if (__atomic_load_n(&g_tickSource, __ATOMIC_ACQUIRE)==TickIrqs)
            ApicInitElapsedClock();
    }
    const auto source = __atomic_load_n(&g_tickSource, __ATOMIC_ACQUIRE);
    if (source == TickPvclock && (highresClockUnstable || (epoch && !requested)) &&
        SmpCurrentCpuIndex() == 0) {
        // The BSP's own versioned pvclock record can still supply coarse
        // ticks if KVM only revoked the cross-vCPU stability guarantee.
        // Retain this path after switching Off, even once the old heap is
        // empty. Use the BSP boot origin and publish only monotonic samples;
        // invalid data, unlike a missing stability flag, cannot advance time.
        uint64_t now, sample;
        if (KvmClockTryReadLocalNs(&now) && TickClockElapsedMs(g_tickOriginNs, g_tickOriginMs, now, &sample))
            TickClockPublishFloor(&g_lapicTickCount, sample);
        else
            ApicTickCount();
    } else if (source != TickIrqs) {
        ApicTickCount();
    } else if (cpuId == 0) {
        const uint64_t previous = __atomic_load_n(&g_lapicTickCount, __ATOMIC_ACQUIRE);
        if (previous != ~uint64_t(0)) TickClockPublishFloor(&g_lapicTickCount, previous + 1);
        // CMOS may discipline the fallback interrupt frequency, never rebase
        // the deadline domain. Lost IRQs are not clock-frequency evidence on
        // a stable-pvclock host, so this controller is disabled there.
        if ((__atomic_load_n(&g_lapicRawTickCount, __ATOMIC_RELAXED) & 0x3FF) == 0)
            RtcRecalibrateLapic();
    }

    // Propagate rate changes to every CPU: when BSP adjusts the timer rate,
    // it bumps g_timerRateEpoch. Each CPU checks here and reprograms its
    // local LAPIC TIMER_INIT_CNT when stale. Writing TIMER_INIT_CNT during
    // a running periodic timer is safe — it restarts the countdown.
    if (!timerModeOwnsRate && cpuId < MAX_CPUS_FOR_RATE_CACHE)
    {
        uint32_t curEpoch = g_timerRateEpoch;
        if (g_lastSeenRateEpoch[cpuId] != curEpoch)
        {
            LapicWrite(LapicReg::TIMER_INIT_CNT, g_timerTicksPerMs);
            g_lastSeenRateEpoch[cpuId] = curEpoch;
        }
    }

    // Touchpad tap-to-click: release a tap whose drag window closed while the
    // pad sent no packets. A single load per BSP tick when nothing is pending.
    if (cpuId == 0)
    {
        const uint64_t tapDeadline = __atomic_load_n(&g_touchpadTapDeadline, __ATOMIC_ACQUIRE);
        if (tapDeadline)
        {
            const uint64_t now = ApicTickCount();
            if (now >= tapDeadline) MouseTouchpadTapPoll(now);
        }
    }

    // A restart whose device quiesce hung is forced after a bounded wait.
    PlatformPowerResetWatchdogTick(ApicTickCount());

    // Record a profiler sample (fast no-op when profiling is disabled).
    ProfilerSample(interruptedRip, interruptedCs, interruptedRbp);

    // Drive scheduler wakeups/accounting on every CPU. Only preempt arbitrary
    // non-idle work when the interrupted context was user mode; Brook kernel
    // code is not generally safe to timeslice while holding internal locks.
    bool userMode = (interruptedCs & 3) != 0;
    const uint64_t peerScheduler=peerProbe.epoch?TimerWakeTimingNow():0;
    TimerIrqSchedulerStages stages{};
    SchedulerTimerTick(userMode,timerProbe.epoch?&timerProbe:nullptr,true,interruptedRip,peerProbe.epoch?&stages:nullptr);
    TimerIrqHandlerComplete(peerProbe,peerScheduler,stages);
}

// Naked ISR entry for LAPIC timer (vector 32).
// Performs swapgs when entering from ring 3 so that gs-relative kernel data
// (KernelCpuEnv at gs:0) is accessible throughout the handler.
// Passes the interrupted RIP (rdi) and CS (rsi) to the inner handler for
// profiler sampling.
//
// IMPORTANT: apic.cpp/scheduler.cpp/profiler.cpp are compiled with
// -mgeneral-regs-only, so this interrupt path must not touch vector state.
// The scheduler saves/restores user x87/SSE/AVX state only at actual context
// switches.
__attribute__((naked))
static void LapicTimerHandler(void)
{
    __asm__ volatile(
        // BRO-178: GPRs first, THEN paranoid swapgs (rax/rcx/rdx saved for rdmsr,
        // ebx carries the did-swap flag). The old CS-RPL test ran before the
        // pushes and mis-decided when an IPI/timer hit a ring-0 user-GS window.
        "push %%rax\n\t"
        "push %%rbx\n\t"
        "push %%rcx\n\t"
        "push %%rdx\n\t"
        "push %%rsi\n\t"
        "push %%rdi\n\t"
        "push %%rbp\n\t"
        "push %%r8\n\t"
        "push %%r9\n\t"
        "push %%r10\n\t"
        "push %%r11\n\t"
        "push %%r12\n\t"
        "push %%r13\n\t"
        "push %%r14\n\t"
        "push %%r15\n\t"

        GS_PARANOID_ENTRY_EBX

        // BRO-187: preserve the interrupted thread's x87/SSE/AVX state on an
        // aligned slot on its kernel stack before the handler clobbers vector
        // registers. Sets r14 = original RSP (GPR base), r15 = XSAVE slot.
        BROOK_FPU_SAVE_IRQ

        // Stack layout after 15 pushes (read via r14 = saved GPR base, since
        // RSP now points at the XSAVE slot):
        //   r14+64  = interrupted RBP
        //   r14+120 = interrupted RIP
        //   r14+128 = interrupted CS
        "movq 120(%%r14), %%rdi\n\t"    // arg1 = interrupted RIP
        "movq 128(%%r14), %%rsi\n\t"    // arg2 = interrupted CS
        "movq 64(%%r14), %%rdx\n\t"     // arg3 = interrupted RBP
        "movq 144(%%r14), %%rcx\n\t"    // arg4 = interrupted RSP (64-bit mode always pushes SS:RSP)

        "cld\n\t"
        "call LapicTimerHandlerInner\n\t"

        "movq %%r14, %%rdi\n\t"
        "movq %%r15, %%rsi\n\t"
        "xorl %%edx, %%edx\n\t"
        "call IrqSignalProbe\n\t"

        // Validate iret frame before restoring GPRs.
        // The frame is at r14+120 (15 pushed regs × 8 bytes from the GPR base).
        "leaq 120(%%r14), %%rdi\n\t"
        "call ValidateIretFrame\n\t"

        // BRO-187: restore the interrupted FPU state AFTER all handler C calls
        // (which clobber vector regs), then restore RSP to the GPR base.
        BROOK_FPU_RESTORE_IRQ

        // BRO-178: paranoid swapgs restore (ebx flag) BEFORE popping GPRs.
        GS_PARANOID_EXIT_EBX

        // Restore GPRs
        "pop %%r15\n\t"
        "pop %%r14\n\t"
        "pop %%r13\n\t"
        "pop %%r12\n\t"
        "pop %%r11\n\t"
        "pop %%r10\n\t"
        "pop %%r9\n\t"
        "pop %%r8\n\t"
        "pop %%rbp\n\t"
        "pop %%rdi\n\t"
        "pop %%rsi\n\t"
        "pop %%rdx\n\t"
        "pop %%rcx\n\t"
        "pop %%rbx\n\t"
        "pop %%rax\n\t"

        IRETQ_NORMALIZE_RFLAGS   // BRO-207: NT must be 0 at iretq
        "iretq\n\t"
        :
        :
        : "memory"
    );
}

// ---------------------------------------------------------------------------
// Step 5: Calibrate LAPIC timer against PIT channel 2 (~10ms)
//
// PIT channel 2 is connected to the PC speaker gate but can be used as a
// one-shot timer without enabling the speaker.  We gate it for ~10ms and
// count how many LAPIC timer ticks that takes.
// ---------------------------------------------------------------------------

static constexpr uint32_t PIT_FREQUENCY      = 1193182;   // Hz

static uint32_t g_tscKhzSamples[5] = {};
static uint32_t g_tscKhz = 0;
static inline uint64_t CalibrationTsc()
{
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

static uint32_t CalibrateLapicTimerOnce(uint32_t windowMs, uint32_t* tscKhz = nullptr)
{
    LapicWrite(LapicReg::TIMER_DIVIDE, 0x3);

    uint32_t pitTicks = (PIT_FREQUENCY * windowMs) / 1000;

    uint8_t prev61 = inb(0x61);
    outb(0x61, (prev61 & ~0x02) | 0x01);

    outb(0x43, 0xB0);
    outb(0x42, static_cast<uint8_t>(pitTicks & 0xFF));
    outb(0x42, static_cast<uint8_t>(pitTicks >> 8));

    LapicWrite(LapicReg::TIMER_INIT_CNT, 0xFFFFFFFF);
    const uint64_t tscStart = CalibrationTsc();

    while (!(inb(0x61) & 0x20)) {}

    const uint64_t tscEnd = CalibrationTsc();
    uint32_t remaining = LapicRead(LapicReg::TIMER_CUR_CNT);
    if (tscKhz) {
        // The same PIT one-shot window also yields the boot CPU's TSC rate.
        const uint64_t delta = tscEnd > tscStart ? tscEnd - tscStart : 0;
        const uint64_t khz = delta * PIT_FREQUENCY / (static_cast<uint64_t>(pitTicks) * 1000);
        *tscKhz = khz <= 0xFFFFFFFFu ? static_cast<uint32_t>(khz) : 0;
    }
    LapicWrite(LapicReg::TIMER_INIT_CNT, 0);

    outb(0x61, prev61);

    uint32_t elapsed = 0xFFFFFFFF - remaining;
    return elapsed / windowMs;
}

static uint32_t CalibrateLapicTimer()
{
    // Take the max of several samples. CPU steal (host load, turbo transitions)
    // only makes a sample read LOW — the LAPIC still advances at a fixed
    // hardware rate, but we observe fewer cycles per PIT window. So the
    // maximum of several samples is the closest to the true rate.
    //
    // Also use a longer per-sample window (25ms) to reduce the relative
    // impact of any single stall.
    uint32_t best = 0;
    uint32_t samples[5] = {};
    for (int i = 0; i < 5; ++i)
    {
        uint32_t s = CalibrateLapicTimerOnce(25, &g_tscKhzSamples[i]);
        samples[i] = s;
        if (s > best) best = s;
    }

    SerialPrintf("APIC: LAPIC calibrated %u ticks/ms (samples %u %u %u %u %u)\n",
                 best, samples[0], samples[1], samples[2], samples[3], samples[4]);
    g_tscKhz = BootTimingMedianKhz(g_tscKhzSamples);
    SerialPrintf("APIC: TSC %u kHz (samples %u %u %u %u %u)\n", g_tscKhz,
                 g_tscKhzSamples[0], g_tscKhzSamples[1], g_tscKhzSamples[2],
                 g_tscKhzSamples[3], g_tscKhzSamples[4]);
    return best;
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

bool ApicInit(uint64_t localApicPhysical)
{
    if (localApicPhysical == 0)
    {
        SerialPuts("APIC: no LAPIC address\n");
        return false;
    }

    TimerIrqArrivalSlotsInit();
    DisablePic();

    if (!EnableLapicMsr())   return false;
    if (!MapLapic(localApicPhysical)) return false;

    SoftEnableLapic();

    // Install LAPIC timer handler at vector 32 (replaces PIC IRQ0 stub).
    IdtInstallHandler(LAPIC_TIMER_VECTOR,
                      reinterpret_cast<void*>(LapicTimerHandler));

    g_timerTicksPerMs = CalibrateLapicTimer();
    g_timerTicksOrigCalibration = g_timerTicksPerMs;

    // Program the LAPIC timer: periodic, ~1ms interval.
    LapicWrite(LapicReg::TIMER_DIVIDE, 0x3);  // divide by 16
    LapicWrite(LapicReg::LVT_TIMER,
               LAPIC_TIMER_PERIODIC | LAPIC_TIMER_VECTOR);
    LapicWrite(LapicReg::TIMER_INIT_CNT, g_timerTicksPerMs);  // 1ms period

    SerialPrintf("APIC: LAPIC ID=%u, version=0x%x, timer running at 1ms intervals\n",
                 ApicGetId(),
                 LapicRead(LapicReg::VERSION) & 0xFF);

    // Sanity-check: verify LAPIC-tick-counted ms advance at the same rate as
    // an independent PIT-gated wall-clock window.  PIT channel 2 is 16-bit,
    // so a single one-shot tops out at ~54ms (65535/1193182).  For longer
    // windows we chain multiple 50ms one-shots.  Expected: dMs ~= windowMs.
    {
        __asm__ volatile("sti");

        auto measure = [](uint32_t windowMs) {
            constexpr uint32_t CHUNK_MS = 50;
            constexpr uint32_t PIT_CHUNK = (PIT_FREQUENCY * CHUNK_MS) / 1000;

            uint64_t tStart = ApicTickCount();
            uint32_t chunks = windowMs / CHUNK_MS;
            uint8_t  prev61 = inb(0x61);
            for (uint32_t i = 0; i < chunks; i++)
            {
                outb(0x61, prev61 & ~0x03);
                outb(0x43, 0xB0);
                outb(0x42, static_cast<uint8_t>(PIT_CHUNK & 0xFF));
                outb(0x42, static_cast<uint8_t>(PIT_CHUNK >> 8));
                outb(0x61, (prev61 & ~0x02) | 0x01);
                while (!(inb(0x61) & 0x20)) {}
            }
            outb(0x61, prev61);
            uint64_t tEnd = ApicTickCount();

            uint64_t dMs   = tEnd - tStart;
            uint32_t realMs = chunks * CHUNK_MS;
            int32_t  skew  = static_cast<int32_t>(dMs) -
                             static_cast<int32_t>(realMs);
            SerialPrintf("APIC: self-test — %u ms real, %lu ms kernel "
                         "(skew %d ms, %d%%)\n",
                         realMs, dMs, skew,
                         (skew * 100) / static_cast<int32_t>(realMs));
        };

        measure(50);
        measure(200);
        measure(500);
    }

    return true;
}

void ApicSendEoi()
{
    LapicWrite(LapicReg::EOI, 0);
}

uint8_t ApicGetId()
{
    return static_cast<uint8_t>(LapicRead(LapicReg::ID) >> 24);
}

uint32_t ApicGetTscKhz()
{
    return g_tscKhz;
}

void ApicGetTscKhzSamples(uint32_t (&samples)[5])
{
    for (unsigned i = 0; i < 5; ++i) samples[i] = g_tscKhzSamples[i];
}

uint8_t ApicWatchdogMaxLvt()
{
    return g_lapicVirt ? static_cast<uint8_t>(LapicRead(LapicReg::VERSION) >> 16) : 0;
}

uint32_t ApicWatchdogLvt() { return LapicRead(LapicReg::LVT_PERF); }
void ApicSetWatchdogLvt(uint32_t value) { LapicWrite(LapicReg::LVT_PERF, value); }

uint32_t ApicGetTimerTicksPerMs()
{
    return g_timerTicksPerMs;
}

// Adjust the LAPIC periodic timer rate based on observed drift vs RTC.
// `observedTicksPerSec` is how many ISR-increments actually occurred in the
// last real wall-clock second (measured from CMOS).  If the LAPIC is firing
// too fast, observed > 1000 and we increase INIT_COUNT so the next interval
// is longer (fewer ticks/sec). Apply 25% of the correction with a
// 10% deadband to avoid oscillation. Clamped to [0.25×, 4×] the original
// boot-time calibration so we can never brick the scheduler tick.
void ApicAdjustTimerRate(uint32_t observedTicksPerSec)
{
    if (__atomic_load_n(&g_tickSource, __ATOMIC_ACQUIRE)!=TickIrqs) return;
    if (g_timerTicksPerMs == 0 || g_timerTicksOrigCalibration == 0) return;

    // Reject wildly implausible observations — likely a missed RTC second
    // boundary or CPU halt during the measurement window.
    if (observedTicksPerSec < 200 || observedTicksPerSec > 5000) return;

    // Deadband: ignore errors < 10%.  CMOS 1s resolution + integer sampling
    // windows adds a few % phase noise even at 10s windows; we'd rather
    // accept 10% wall-clock drift than oscillate.
    int32_t errorTicks = static_cast<int32_t>(observedTicksPerSec) - 1000;
    if (errorTicks > -100 && errorTicks < 100) return;

    // Observed rate too high → LAPIC fires too often → increase INIT_COUNT.
    // 25% proportional, 75% carry-over (heavy damping for stability).
    uint64_t cur = g_timerTicksPerMs;
    uint64_t proposed = (cur * observedTicksPerSec + 500) / 1000;
    uint64_t damped = (cur * 3 + proposed) / 4;

    uint64_t lo = g_timerTicksOrigCalibration / 2;
    uint64_t hi = static_cast<uint64_t>(g_timerTicksOrigCalibration) * 2;
    if (damped < lo) damped = lo;
    if (damped > hi) damped = hi;

    if (damped == cur) return;

    g_timerTicksPerMs = static_cast<uint32_t>(damped);
    __atomic_add_fetch(&g_timerRateAdjustments, 1, __ATOMIC_RELAXED);
    LapicWrite(LapicReg::TIMER_INIT_CNT, g_timerTicksPerMs);
    // Bump epoch so APs pick up the new rate in their next LAPIC timer ISR.
    __atomic_add_fetch(&g_timerRateEpoch, 1, __ATOMIC_RELEASE);

    SerialPrintf("apic: rate adjust obs=%u/s old=%u new=%u\n",
                 observedTicksPerSec, static_cast<uint32_t>(cur),
                 g_timerTicksPerMs);
}

uint64_t ApicGetLapicVirtBase()
{
    return g_lapicVirt;
}

// ---------------------------------------------------------------------------
// NMI delivery via LAPIC ICR (for panic halt)
// ---------------------------------------------------------------------------
// ICR format (low 32 bits):
//   bits  7:0  = vector (ignored for NMI delivery mode)
//   bits 10:8  = delivery mode (100 = NMI)
//   bit  11    = destination mode (0 = physical)
//   bit  14    = level (1 = assert)
//   bits 19:18 = destination shorthand (00 = use ICR_HI dest field)
// ICR_HI bits 31:24 = destination APIC ID

void ApicSendNmi(uint8_t targetApicId)
{
    // Wait for previous IPI to be delivered
    while (LapicRead(LapicReg::ICR_LO) & (1u << 12))
        __asm__ volatile("pause");

    LapicWrite(LapicReg::ICR_HI, static_cast<uint32_t>(targetApicId) << 24);
    // Delivery mode = NMI (0b100 << 8), level assert (1 << 14)
    LapicWrite(LapicReg::ICR_LO, (0x4 << 8) | (1u << 14));
}

bool ApicSendNmiBounded(uint8_t targetApicId)
{
    if (!g_lapicVirt) return false;
    for (uint32_t i=0;i<100000;++i) {
        if (!(LapicRead(LapicReg::ICR_LO)&(1u<<12))) {
            LapicWrite(LapicReg::ICR_HI,static_cast<uint32_t>(targetApicId)<<24);
            LapicWrite(LapicReg::ICR_LO,(0x4<<8)|(1u<<14));
            return true;
        }
        __asm__ volatile("pause" ::: "memory");
    }
    return false;
}

void ApicBroadcastNmi()
{
    if (!g_lapicVirt) return; // LAPIC not initialized

    // Wait for previous IPI to be delivered (with bounded timeout)
    for (int i = 0; i < 100000; i++) {
        if (!(LapicRead(LapicReg::ICR_LO) & (1u << 12)))
            break;
        __asm__ volatile("pause");
    }

    // Shorthand = 11 (all excluding self), delivery mode = NMI
    LapicWrite(LapicReg::ICR_LO, (0x3 << 18) | (0x4 << 8) | (1u << 14));
}

// ---------------------------------------------------------------------------
// Reschedule IPI — kicks idle CPUs into running the scheduler
// ---------------------------------------------------------------------------

// The handler needs the same naked ISR treatment as the timer handler
// because SchedulerTimerTick can context-switch, which requires all GPRs
// saved and swapgs handled properly.
extern "C" void ReschedIpiHandlerInner(uint64_t interruptedCs)
{
    RegisterTestReschedArrival();
    LapicWrite(LapicReg::EOI, 0);
    // Only allow preemption when the IPI interrupted user mode (CPL 3).
    // Brook kernel code is not preemptible — it may hold internal locks
    // (KMutex, KRwLock, ticket locks) that would deadlock or corrupt
    // callee-saved register state if the process were descheduled mid-hold.
    bool userMode = (interruptedCs & 3) != 0;
    SchedulerTimerTick(userMode,nullptr,false,0,nullptr);
}

__attribute__((naked))
static void ReschedIpiHandler(void)
{
    __asm__ volatile(
        "push %%rax\n\t"
        "push %%rbx\n\t"
        "push %%rcx\n\t"
        "push %%rdx\n\t"
        "push %%rsi\n\t"
        "push %%rdi\n\t"
        "push %%rbp\n\t"
        "push %%r8\n\t"
        "push %%r9\n\t"
        "push %%r10\n\t"
        "push %%r11\n\t"
        "push %%r12\n\t"
        "push %%r13\n\t"
        "push %%r14\n\t"
        "push %%r15\n\t"

        // BRO-178: paranoid swapgs by actual GS base (ebx = did-swap flag).
        GS_PARANOID_ENTRY_EBX

        // SchedulerTimerTick can call ordinary C code and context-switch.
        // Keep interrupted x87/SSE/AVX state on this thread's kernel stack,
        // just as in the timer wrapper; -mgeneral-regs-only is not transitive.
        BROOK_FPU_SAVE_IRQ

        "movq 128(%%r14), %%rdi\n\t"    // arg1 = interrupted CS

        "cld\n\t"
        "call ReschedIpiHandlerInner\n\t"

        "movq %%r14, %%rdi\n\t"
        "movq %%r15, %%rsi\n\t"
        "movl $1, %%edx\n\t"
        "call IrqSignalProbe\n\t"

        BROOK_FPU_RESTORE_IRQ

        // BRO-178: paranoid swapgs restore (ebx flag) before popping GPRs.
        GS_PARANOID_EXIT_EBX

        "pop %%r15\n\t"
        "pop %%r14\n\t"
        "pop %%r13\n\t"
        "pop %%r12\n\t"
        "pop %%r11\n\t"
        "pop %%r10\n\t"
        "pop %%r9\n\t"
        "pop %%r8\n\t"
        "pop %%rbp\n\t"
        "pop %%rdi\n\t"
        "pop %%rsi\n\t"
        "pop %%rdx\n\t"
        "pop %%rcx\n\t"
        "pop %%rbx\n\t"
        "pop %%rax\n\t"
        IRETQ_NORMALIZE_RFLAGS   // BRO-207: NT must be 0 at iretq
        "iretq\n\t"
        :
        :
        : "memory"
    );
}

void ApicSendRescheduleIpi(uint8_t targetApicId)
{
    // Wait for previous IPI to be delivered
    while (LapicRead(LapicReg::ICR_LO) & (1u << 12))
        __asm__ volatile("pause");

    LapicWrite(LapicReg::ICR_HI, static_cast<uint32_t>(targetApicId) << 24);
    // Delivery mode = fixed (0), level assert, vector = LAPIC_RESCHED_VECTOR
    LapicWrite(LapicReg::ICR_LO, LAPIC_RESCHED_VECTOR | (1u << 14));
}
#ifdef BROOK_REGISTER_TEST_HOOKS
bool ApicTestTryRescheduleIpi(uint8_t targetApicId)
{
    uint64_t flags;__asm__ volatile("pushfq; pop %0; cli":"=r"(flags)::"memory");
    bool idle=false;
    for(unsigned i=0;i<100000;++i) {
        if(!(LapicRead(LapicReg::ICR_LO)&(1u<<12))){idle=true;break;}
        __asm__ volatile("pause");
    }
    if(idle) {
        LapicWrite(LapicReg::ICR_HI,static_cast<uint32_t>(targetApicId)<<24);
        LapicWrite(LapicReg::ICR_LO,LAPIC_RESCHED_VECTOR|(1u<<14));
    }
    if(flags&512)__asm__ volatile("sti":::"memory");
    return idle;
}
#endif

void ApicInitReschedIpi()
{
    ::IdtInstallHandler(LAPIC_RESCHED_VECTOR,
                        reinterpret_cast<void*>(ReschedIpiHandler));
}

// ---------------------------------------------------------------------------
// TLB Shootdown IPI — with deadlock detection diagnostics
// ---------------------------------------------------------------------------
//
// Protocol (BRO-192: monotonic-generation, ABA-free, deadlock-free):
//   1. Initiator modifies PTE, does local invlpg/CR3 reload.
//   2. Initiator acquires g_tlbRequest.lock via TlbLockAcquireServicing (IF=0)
//      — while spinning for the lock it KEEPS SERVICING the in-flight request
//      and the PMM-drain epoch, so a CPU spinning here can never wedge them.
//   3. Fills {targetCr3, addr, targetMask}, then publishes a fresh monotonic
//      `generation` LAST (release). Sends TLB_SHOOTDOWN_VECTOR IPI to each target.
//   4. Waits until every target has published g_cpuTlbAckGen[i] >= generation
//      (with a timeout that forgives CPUs not running targetCr3).
//   5. Releases lock.
//
// Handler (naked ISR on target CPU) and the lock-spin self-service path BOTH
// call the single helper TlbServiceLocal(): flush as the request dictates, then
// publish g_cpuTlbAckGen[cpu] = generation.
//
// Why this is ABA-free: a CPU records the *generation* it serviced, not a bit in
// a reused bitmap. A delayed/stale service from an older generation writes a
// SMALLER value than any newer waiter requires, so it can never falsely satisfy a
// republished request — the freed-while-mapped hazard the old reused-slot
// pendingCount/ackBitmap scheme exposed (a forgive-then-republish window let a
// late acker decrement the next generation's count). Monotonicity closes it.
//
// Why this is deadlock-free: the old scheme spun IF=0 in TlbShootdownWait while
// holding the lock; a sibling thread of the SAME process (currentCr3==targetCr3)
// that was itself spinning IF=0 to acquire this lock could never service the IPI
// and was never forgiven → circular wait. Now the lock-acquire spin services the
// in-flight request itself, so it always acks while it waits.
//
// The handler must NOT acquire any lock — the initiator holds the spinlock and
// waits synchronously, so any lock attempt would deadlock.

struct TlbShootdownRequest {
    IrqSpinLock     lock;             // Must be IrqSpinLock: initiator needs IF=0 during wait
    uint64_t        targetCr3;        // only invalidate if CPU's CR3 matches
    uint64_t        addr;             // page VA to invalidate (0 = full flush)
    volatile uint64_t targetMask;     // CPUs that must service the current generation
    volatile uint32_t unconditional;  // 1 = every CPU does a full CR3 reload regardless
                                      // of targetCr3 (currently unused; epoch barrier
                                      // handles the quarantine drain instead)
    volatile uint64_t generation;     // monotonic; published LAST under lock (release)
};

BROOK_CONSTINIT static TlbShootdownRequest g_tlbRequest{};

// Per-CPU: the highest shootdown generation this CPU has serviced. Monotonic —
// this is what makes the protocol ABA-free across the single reused request slot.
static volatile uint64_t g_cpuTlbAckGen[MAX_CPUS] = {};

// Independent from TLB requests and PMM quarantine. Concurrent publishers may
// coalesce: acknowledging a newer epoch also satisfies every earlier epoch.
static volatile uint64_t g_memoryBarrierEpoch=0;
static volatile uint64_t g_cpuMemoryBarrierAck[MAX_CPUS]={};
// Caller pins CPU identity with IF=0. No NMI path calls this helper.
static inline void MemoryBarrierServicePinned(uint32_t cpu)
{
    const uint64_t epoch=__atomic_load_n(&g_memoryBarrierEpoch,__ATOMIC_ACQUIRE);
    if(cpu<MAX_CPUS && __atomic_load_n(&g_cpuMemoryBarrierAck[cpu],__ATOMIC_RELAXED)<epoch) {
        __asm__ volatile("mfence" ::: "memory");
        // IRQs disabled through publication: a nested service cannot publish a
        // newer acknowledgement and then have it overwritten by this one.
        __atomic_store_n(&g_cpuMemoryBarrierAck[cpu],epoch,__ATOMIC_RELEASE);
    }
}
static void MemoryBarrierServiceLocal()
{
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    MemoryBarrierServicePinned(SmpCurrentCpuIndex());
    if(flags & (1ULL<<9))__asm__ volatile("sti" ::: "memory");
}

// Service the in-flight per-AS shootdown for THIS cpu, if it is a pending target
// of the current generation. Shared by the IPI handler and the lock-acquire spin.
// Idempotent and safe at IF=0: touches only this CPU's TLB plus monotonic atomics
// and takes no lock. A torn/stale field read at a generation boundary is harmless
// (worst case: a redundant flush or a wrong invlpg address — never a missed flush
// the waiter observes, because the ack records the generation actually seen).
static inline void TlbServiceLocal(uint32_t cpu)
{
    if (cpu >= MAX_CPUS)
        return;
    uint64_t gen = __atomic_load_n(&g_tlbRequest.generation, __ATOMIC_ACQUIRE);
    if (gen == 0)
        return;
    if (__atomic_load_n(&g_cpuTlbAckGen[cpu], __ATOMIC_ACQUIRE) >= gen)
        return;
    uint64_t tmask = __atomic_load_n(&g_tlbRequest.targetMask, __ATOMIC_ACQUIRE);
    if (!(tmask & (1ULL << cpu)))
        return;

    uint64_t myCr3;
    __asm__ volatile("movq %%cr3, %0" : "=r"(myCr3));
    if (__atomic_load_n(&g_tlbRequest.unconditional, __ATOMIC_ACQUIRE))
    {
        __asm__ volatile("movq %0, %%cr3" :: "r"(myCr3) : "memory");
    }
    else if ((myCr3 & ~0xFFFULL) ==
             (__atomic_load_n(&g_tlbRequest.targetCr3, __ATOMIC_ACQUIRE) & ~0xFFFULL))
    {
        uint64_t addr = __atomic_load_n(&g_tlbRequest.addr, __ATOMIC_ACQUIRE);
        if (addr != 0)
            __asm__ volatile("invlpg (%0)" :: "r"(addr) : "memory");
        else
            __asm__ volatile("movq %0, %%cr3" :: "r"(myCr3) : "memory");
    }
    // else: not running the target AS — a context switch already reloaded CR3
    // (full flush), so no stale entries remain; just publish the ack below.

    // Publish AFTER the flush. RELEASE so the flush is globally ordered before any
    // waiter observes the ack. Monotonic max: never regress a newer ack.
    if (gen > __atomic_load_n(&g_cpuTlbAckGen[cpu], __ATOMIC_RELAXED))
        __atomic_store_n(&g_cpuTlbAckGen[cpu], gen, __ATOMIC_RELEASE);
}

// The acknowledgement wait is bounded in time: see TlbAckRound (10 ms rounds on
// the stable clock). It was 10,000,000 pause iterations, which measured as more
// than 227 ms on hardware.
//
// The PMM-drain epoch barrier below keeps that iteration count for its own
// escalation steps. It waits with interrupts on and no lock held, and its last
// step is a panic, so its (much longer than documented) budget is left alone.
static constexpr uint64_t TLB_EPOCH_BARRIER_SPINS = 10000000;

// ---------------------------------------------------------------------------
// BRO-179 passive TLB-epoch barrier (replaces the old IPI-and-wait barrier).
//
// Why the old barrier deadlocked: it targeted ALL online CPUs unconditionally
// while holding g_tlbRequest.lock and spun for their ACKs. A target CPU that was
// itself trying to start a NORMAL shootdown spins on that SAME lock with IF=0
// (IrqSpinLockAcquire does cli-then-spin) and so can never service the barrier
// IPI → never ACKs → timeout. If it also held g_vmmLock/g_pmmLock it was a true
// circular deadlock (drainer waits for its ack; it waits for the lock the
// drainer holds). Normal per-AS shootdowns avoid this because they only target
// CPUs whose CR3 == targetCr3 (running that AS in user mode, IF=1), never CPUs
// spinning in-kernel on the lock.
//
// Passive epoch design (deadlock-free by construction):
//   * g_tlbEpoch is bumped when the quarantine drainer wants to release a batch.
//   * Every CPU, at a safe point (LAPIC timer tick, IF=1), runs
//     TlbEpochFlushLocal(): if it is behind the epoch it does a FULL CR3 reload
//     (CR4.PGE is OFF — verified — so this evicts ALL entries incl. kernel
//     mappings, which is the BRO-179 root) and publishes the epoch it flushed.
//   * The drainer holds NO lock while waiting; it spins (IF=1) until every CPU
//     in the snapshot's online set has published >= the target epoch, then
//     releases the batch. Generous timeout → PANIC (fail loud, never release an
//     unflushed frame — a privesc-class invariant).
// The drainer holds no lock, so a CPU in a bounded IF=0 section simply flushes on
// its next tick; normal shootdowns are completely independent of this path.
//
// NOTE: correctness here REQUIRES CR4.PGE to stay OFF (so CR3 reload is a full
// flush). Asserted at init (ApicVerifyNoGlobalPages). If PGE is ever enabled,
// this barrier must switch to a CR4.PGE toggle or INVPCID-all.
//
// LIMITATION (real HW): a CPU in deep idle without ARAT can stop its LAPIC timer
// and never advance its epoch → the drainer would time out. A fire-and-forget
// nudge IPI on epoch bump (TODO) wakes such CPUs; on KVM the periodic LAPIC
// timer fires through hlt, so the timer backstop suffices for validation.
static volatile uint64_t g_tlbEpoch = 0;
static volatile uint64_t g_cpuFlushedEpoch[MAX_CPUS] = {};

// BRO-179: set by TlbFlushAllCpusBarrier while it is NMI-escalating a stuck CPU.
// Referenced (RIP-relative) by the naked NMI handler in smp.cpp: when a non-panic
// NMI lands and this is set, the handler services this CPU's epoch flush (via
// TlbNmiFlushRecord) instead of just returning. extern "C" so the asm can name it.
extern "C" volatile uint8_t g_tlbNmiActive = 0;

// Called at a safe point (IF=1) on each CPU — currently the LAPIC timer tick.
// Cheap no-op when this CPU is already up to date with g_tlbEpoch.
void TlbEpochFlushLocal()
{
    MemoryBarrierServiceLocal();
    uint32_t cpu;
    __asm__ volatile("movl %%gs:176, %0" : "=r"(cpu));
    if (cpu >= MAX_CPUS) return;
    uint64_t target = __atomic_load_n(&g_tlbEpoch, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&g_cpuFlushedEpoch[cpu], __ATOMIC_RELAXED) >= target)
        return;
    // Full TLB flush via CR3 reload (serializing; PGE off → evicts everything).
    uint64_t cr3;
    __asm__ volatile("movq %%cr3, %0" : "=r"(cr3));
    __asm__ volatile("movq %0, %%cr3" :: "r"(cr3) : "memory");
    // Publish AFTER the flush. The CR3 reload is architecturally serializing, so
    // the flush is globally ordered before this release store.
    __atomic_store_n(&g_cpuFlushedEpoch[cpu], target, __ATOMIC_RELEASE);
}

// BRO-179: NMI-context epoch flush. Called ONLY from the naked NMI handler asm
// (smp.cpp) with the CPU index derived from the IST stack RSP — NOT from %gs,
// because an NMI can land while a user-mode GS base is loaded. This is what makes
// the epoch barrier ACTIVE: a CPU stuck in a long IF=0 region (e.g. spinning in
// SerialLockAcquire, which holds cli across its whole critical section and so
// never takes the timer tick that would call TlbEpochFlushLocal) is forced by the
// NMI to flush and publish, so it can no longer starve the PMM-drain barrier.
//
// NMI-safety (must hold — a fault here would prematurely unmask NMI and corrupt
// the shared IST stack): the whole translation unit is built -mgeneral-regs-only
// -mno-sse and the kernel is -fno-stack-protector -mno-red-zone, so this touches
// no XMM/TLS/canary; it only does a mov cr3 and an aligned atomic store to an
// always-mapped static array, neither of which can fault. Idempotent: re-entry or
// a racing timer-tick flush just re-stores the same monotone `target`.
extern "C" void TlbNmiFlushRecord(uint64_t cpuIdx)
{
    if (cpuIdx >= MAX_CPUS)
        return;
    uint64_t target = __atomic_load_n(&g_tlbEpoch, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&g_cpuFlushedEpoch[cpuIdx], __ATOMIC_RELAXED) >= target)
        return;
    uint64_t cr3;
    __asm__ volatile("movq %%cr3, %0" : "=r"(cr3));
    __asm__ volatile("movq %0, %%cr3" :: "r"(cr3) : "memory");
    __atomic_store_n(&g_cpuFlushedEpoch[cpuIdx], target, __ATOMIC_RELEASE);
}

extern "C" void TlbShootdownHandlerInner()
{
    // Single source of truth for "satisfy the in-flight shootdown for this CPU",
    // shared with the lock-acquire self-service path (TlbLockAcquireServicing).
    uint32_t cpu;
    __asm__ volatile("movl %%gs:176, %0" : "=r"(cpu));
    MemoryBarrierServicePinned(cpu);
    TlbServiceLocal(cpu);

    LapicWrite(LapicReg::EOI, 0);
}

// Naked ISR — same structure as ReschedIpiHandler.
__attribute__((naked))
static void TlbShootdownHandler(void)
{
    __asm__ volatile(
        "push %%rax\n\t"
        "push %%rbx\n\t"
        "push %%rcx\n\t"
        "push %%rdx\n\t"
        "push %%rsi\n\t"
        "push %%rdi\n\t"
        "push %%rbp\n\t"
        "push %%r8\n\t"
        "push %%r9\n\t"
        "push %%r10\n\t"
        "push %%r11\n\t"
        "push %%r12\n\t"
        "push %%r13\n\t"
        "push %%r14\n\t"
        "push %%r15\n\t"

        // BRO-178: paranoid swapgs by actual GS base (ebx = did-swap flag).
        // This is the handler that was crashing at gs:176 (CR2=0xB0) when a
        // TLB-shootdown IPI arrived during a ring-0 user-GS window.
        GS_PARANOID_ENTRY_EBX

        "cld\n\t"
        "call TlbShootdownHandlerInner\n\t"

        // BRO-178: paranoid swapgs restore (ebx flag) before popping GPRs.
        GS_PARANOID_EXIT_EBX

        "pop %%r15\n\t"
        "pop %%r14\n\t"
        "pop %%r13\n\t"
        "pop %%r12\n\t"
        "pop %%r11\n\t"
        "pop %%r10\n\t"
        "pop %%r9\n\t"
        "pop %%r8\n\t"
        "pop %%rbp\n\t"
        "pop %%rdi\n\t"
        "pop %%rsi\n\t"
        "pop %%rdx\n\t"
        "pop %%rcx\n\t"
        "pop %%rbx\n\t"
        "pop %%rax\n\t"
        IRETQ_NORMALIZE_RFLAGS   // BRO-207: NT must be 0 at iretq
        "iretq\n\t"
        :
        :
        : "memory"
    );
}

void ApicInitTlbShootdown()
{
    ::IdtInstallHandler(TLB_SHOOTDOWN_VECTOR,
                        reinterpret_cast<void*>(TlbShootdownHandler));
}

// Send a TLB shootdown IPI to a specific CPU by its CPU index.
static void ApicSendTlbShootdownIpi(uint32_t targetCpuIndex)
{
    const CpuInfo* info = SmpGetCpu(targetCpuIndex);
    if (!info || !info->online)
        return;

    uint8_t apicId = info->apicId;

    // Wait for previous IPI delivery to complete
    while (LapicRead(LapicReg::ICR_LO) & (1u << 12))
        __asm__ volatile("pause");

    LapicWrite(LapicReg::ICR_HI, static_cast<uint32_t>(apicId) << 24);
    // Fixed delivery, level assert, vector = TLB_SHOOTDOWN_VECTOR
    LapicWrite(LapicReg::ICR_LO, TLB_SHOOTDOWN_VECTOR | (1u << 14));
}

bool ApicMemoryBarrierAllCpus()
{
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    if(!(flags & (1ULL<<9)))KernelPanic("membarrier: requires interrupts enabled and no caller locks");
    const uint32_t self=SmpCurrentCpuIndex();
    const uint32_t count=SmpGetCpuCount();
    uint64_t targets=0;
    for(uint32_t i=0;i<count;++i) {
        const CpuInfo* info=SmpGetCpu(i);
        if(info && info->online)targets|=1ULL<<i;
    }
    __asm__ volatile("mfence" ::: "memory");
    uint64_t prior=__atomic_load_n(&g_memoryBarrierEpoch,__ATOMIC_ACQUIRE);
    for(;;) {
        if(prior==~uint64_t{0}) {
            __asm__ volatile("sti" ::: "memory");
            return false; // Never wrap: old ACKs must not satisfy a new request.
        }
        if(__atomic_compare_exchange_n(&g_memoryBarrierEpoch,&prior,prior+1,false,
                                      __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))break;
    }
    const uint64_t epoch=prior+1;
    MemoryBarrierServiceLocal();
    // CPU identity and the shared per-CPU APIC ICR pair stay pinned until all
    // IPIs have been sent. No request lock or address-space lock is acquired.
    for(uint32_t i=0;i<count;++i)
        if(i!=self && (targets & (1ULL<<i)))ApicSendTlbShootdownIpi(i);
    __asm__ volatile("sti" ::: "memory");
    const uint64_t start=ApicTickCount();
    for(;;) {
        bool complete=true;
        for(uint32_t i=0;i<count;++i)
            if((targets & (1ULL<<i)) &&
               __atomic_load_n(&g_cpuMemoryBarrierAck[i],__ATOMIC_ACQUIRE)<epoch)complete=false;
        if(complete) {
            __asm__ volatile("mfence" ::: "memory");
            return true;
        }
        // Fail closed; an off-CR3 CPU still owes its memory barrier. Timer
        // ticks and the existing TLB-lock spin service this independent epoch.
        if(ApicTickCount()-start>1000)return false;
        __asm__ volatile("pause" ::: "memory");
    }
}

// Dump diagnostic info when TLB shootdown times out — called with IF=0.
// Uses SerialPrintf which busy-waits the UART (safe without locks).
// Retained for future use if graceful forgiveness is insufficient.
[[noreturn, maybe_unused]]
static void TlbShootdownTimeoutPanic(uint32_t myCpu, uint64_t targetMask,
                                      uint64_t gen, uint64_t targetCr3,
                                      uint64_t addr)
{
    uint32_t cpuCount = SmpGetCpuCount();
    uint64_t notAcked = 0;
    for (uint32_t i = 0; i < cpuCount; i++)
        if ((targetMask & (1ULL << i)) &&
            __atomic_load_n(&g_cpuTlbAckGen[i], __ATOMIC_ACQUIRE) < gen)
            notAcked |= (1ULL << i);

    SerialPrintf("\n!!! TLB_SHOOTDOWN: TIMEOUT — deadlock detected !!!\n");
    SerialPrintf("  initiator: CPU %u\n", myCpu);
    SerialPrintf("  targetCr3: 0x%lx  addr: 0x%lx  generation: %lu\n", targetCr3, addr, gen);
    SerialPrintf("  targetMask: 0x%lx  not-acked: 0x%lx\n", targetMask, notAcked);
    SerialPrintf("  not-acked CPUs (IF=0, holding lock?):\n");

    for (uint32_t i = 0; i < cpuCount; i++)
    {
        if (!(notAcked & (1ULL << i))) continue;

        const auto& diag = g_lockDiag[i];
        if (diag.held && diag.file)
        {
            SerialPrintf("    CPU %u: IF=0, lock at %s:%u\n",
                         i, diag.file, diag.line);
        }
        else
        {
            SerialPrintf("    CPU %u: IF=0, no lock info (held=%u)\n",
                         i, diag.held);
        }
    }

    // Halt all APs and panic
    SerialPrintf("KERNEL PANIC: TLB shootdown deadlock\n");
    SmpHaltAllAPs();
    while (true) __asm__ volatile("hlt");
}

// Self-servicing acquire for g_tlbRequest.lock. It is a ticket lock (see
// spinlock.h); while we spin IF=0 waiting for our turn we KEEP servicing the
// in-flight shootdown and the PMM-drain epoch for THIS cpu. That is what breaks
// the BRO-192 same-CR3 deadlock: a sibling thread spinning here still acks the
// current holder's request (and advances the drain epoch) instead of wedging it.
static uint64_t TlbLockAcquireServicing(uint32_t myCpu)
{
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");

    uint32_t ticket = __atomic_fetch_add(&g_tlbRequest.lock.next, 1, __ATOMIC_RELAXED);
    while (__atomic_load_n(&g_tlbRequest.lock.serving, __ATOMIC_ACQUIRE) != ticket)
    {
        TlbServiceLocal(myCpu);     // ack the current holder's request if targeted
        TlbEpochFlushLocal();       // keep the PMM-drain epoch advancing too
        __asm__ volatile("pause" ::: "memory");
    }

    if (myCpu < 64)
    {
        g_lockDiag[myCpu].file = __FILE__;
        g_lockDiag[myCpu].line = __LINE__;
        __atomic_store_n(&g_lockDiag[myCpu].held, 1u, __ATOMIC_RELEASE);
    }
    LockWatchAcquire(&g_tlbRequest.lock,LockWatchKind::IrqSpin);
    return flags;
}

// IRQ-off time spent by shootdown initiators (`tlb waits status`). Always on:
// three stable-clock reads per remote shootdown, next to an IPI round trip.
static TlbWaitStats g_tlbWaitStats;
TlbWaitSnapshot TlbWaitStatsRead(){return g_tlbWaitStats.Snapshot();}
void TlbWaitStatsReset(){g_tlbWaitStats.Reset();}
static uint64_t TlbWaitNow(){uint64_t now=0;return ReadStableElapsedClockNs(&now)?now:0;}

// Spin until every target CPU has published g_cpuTlbAckGen[i] >= gen. At the end
// of each 10 ms round (TlbAckRound, stable clock), forgive CPUs not running
// targetCr3 (a context switch reloads CR3 = a full flush, so they hold no stale
// entries) and re-IPI the rest; CPUs still on targetCr3 MUST ack to guarantee no
// stale writable entry survives (critical for CoW fork), so the wait for them
// has no upper bound. Forgiveness depends only on the target's published CR3,
// never on how long we waited, so a shorter round does not weaken coherence: it
// only notices a departed target or a lost IPI sooner. Self-service in the
// lock-acquire spin guarantees same-CR3 CPUs eventually ack, so this does not
// livelock. We also advance our own drain epoch while waiting IF=0.
// Returns the widest set of targets still silent at a round end (0 if none).
static uint64_t TlbShootdownWait(uint32_t myCpu, uint64_t targetMask,
                              uint64_t targetCr3, uint64_t addr, uint64_t gen, uint64_t caller)
{
    uint64_t timedOutMask = 0;
    uint32_t cpuCount = SmpGetCpuCount();
    uint64_t forgivenMask = 0;
    uint64_t rounds = 0;
    TlbAckRound round(TlbWaitNow());
    for (;;)
    {
        uint64_t remaining = 0;
        for (uint32_t i = 0; i < cpuCount; i++)
        {
            if (i == myCpu || !(targetMask & (1ULL << i))) continue;
            if (forgivenMask & (1ULL << i)) continue;
            if (__atomic_load_n(&g_cpuTlbAckGen[i], __ATOMIC_ACQUIRE) < gen)
                remaining |= (1ULL << i);
        }
        if (remaining == 0)
            return timedOutMask;

        TlbEpochFlushLocal();
        __asm__ volatile("pause" ::: "memory");
        if (round.Expired(TlbWaitNow))
        {
            uint32_t forgiven = 0;
            uint32_t stillWaiting = 0;
            for (uint32_t i = 0; i < cpuCount; i++)
            {
                if (!(remaining & (1ULL << i))) continue;

                const CpuInfo* info = SmpGetCpu(i);
                uint64_t cpuCr3 = info ? __atomic_load_n(&info->currentCr3, __ATOMIC_ACQUIRE) : 0;
                bool onTargetCr3 = cpuCr3 && ((cpuCr3 & ~0xFFFULL) == (targetCr3 & ~0xFFFULL));

                if (!onTargetCr3)
                {
                    forgivenMask |= (1ULL << i);
                    forgiven++;
                }
                else
                {
                    // Re-IPI in case the original shootdown IPI was lost; the CPU's
                    // own lock-acquire self-service will also ack it.
                    ApicSendTlbShootdownIpi(i);
                    stillWaiting++;
                }
            }

            // The silent forgiveness path is otherwise invisible (hot logs
            // are quiet by default); each round here was a long IF=0 spin.
            timedOutMask |= remaining;
            g_tlbWaitStats.Timeout(TlbWaitNow(), myCpu, caller, remaining, forgiven);

            if (stillWaiting == 0)
            {
                if (forgiven > 0 && !g_hotLogQuiet)
                    SerialPrintf("TLB_SHOOTDOWN: forgave %u CPU(s) (different CR3), cr3=0x%lx addr=0x%lx\n",
                                 forgiven, targetCr3, addr);
                return timedOutMask;
            }
            // Keep waiting. SerialPrintf only appends to the deferred tail
            // once the serial writer is up, so logging here does not extend
            // the IF=0 wait. Rounds are 10 ms: report the first (hot logs
            // only) and then one line a second while a target stays silent.
            ++rounds;
            if ((rounds == 1 && !g_hotLogQuiet) || rounds % 100 == 0)
                SerialPrintf("TLB_SHOOTDOWN: cpu %u waited %lu ms, forgave %u, still waiting for %u "
                             "(mask=0x%lx) on target CR3=0x%lx caller=0x%lx\n", myCpu,
                             rounds * (TlbAckRound::BoundNs / 1000000), forgiven, stillWaiting,
                             remaining & ~forgivenMask, targetCr3, caller);
            round.Restart(TlbWaitNow());
        }
    }
}

// An initiator that arrives with interrupts on waits for a busy request lock
// with interrupts on, outside the ticket queue, for up to this long. The queue
// (TlbLockAcquireServicing) is IF=0 from the moment a ticket is taken, so every
// CPU that queued behind one slow holder went dark with it: 196 ms of lock wait
// behind a 227 ms ack wait was measured. After the bound the initiator queues
// anyway, so a stream of IF=0 queuers cannot starve it.
static constexpr uint64_t TLB_LOCK_IRQ_ON_WAIT_NS = 100000000; // 100 ms
static constexpr uint32_t TLB_LOCK_IRQ_ON_RETRIES = 4096;      // bound without a stable clock

static void Shootdown(uint64_t targetCr3, uint64_t address, uint64_t cpuMask, bool user, uint64_t caller)
{
    uint64_t localFlags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(localFlags) :: "memory");
    const bool irqOn = (localFlags & (1ULL << 9)) != 0;
    uint64_t irqOnSince = 0;
    uint32_t irqOnRetries = 0;
    for (;;) {
        // Stay on this CPU from local invalidation through target selection.
        // A pass that gives up the CPU to wait for the lock starts again here:
        // the caller changed the page tables before calling, so an
        // invalidation and a target set computed at any later time are valid,
        // and after a migration the previous CPU is an ordinary target.
        uint64_t cr3;
        __asm__ volatile("movq %%cr3, %0" : "=r"(cr3));
        if (!user || cr3 == targetCr3) {
            if (address) __asm__ volatile("invlpg (%0)" :: "r"(address) : "memory");
            else __asm__ volatile("movq %0, %%cr3" :: "r"(cr3) : "memory");
        }

        const uint32_t myCpu = SmpCurrentCpuIndex();
        const uint32_t cpuCount = SmpGetCpuCount();
        uint64_t targetMask = 0;
        for (uint32_t i = 0; i < cpuCount; ++i) {
            if (i == myCpu || !(cpuMask & (1ULL << i))) continue;
            const auto* info = SmpGetCpu(i);
            if (!info || !info->online) continue;
            // Scheduler publishes the next CR3 with interrupts off. If it is
            // switching away, it cannot use old user entries before the reload.
            // If it switches in after this check, that reload sees the updated PTE.
            if (user && __atomic_load_n(&info->currentCr3, __ATOMIC_ACQUIRE) != targetCr3)
                continue;
            targetMask |= 1ULL << i;
        }
        if (!targetMask) break;

        // The statistics time the IF=0 part only: this pass.
        const uint64_t waitStart = TlbWaitNow();
        uint64_t flags = 0;
        bool queue = !irqOn;
        if (irqOn && irqOnRetries) {
            if (!irqOnSince) irqOnSince = waitStart;
            queue = irqOnRetries >= TLB_LOCK_IRQ_ON_RETRIES ||
                    (waitStart && irqOnSince && waitStart > irqOnSince &&
                     waitStart - irqOnSince >= TLB_LOCK_IRQ_ON_WAIT_NS);
        }
        if (queue) {
            flags = TlbLockAcquireServicing(myCpu);
        } else if (!IrqSpinLockTryAcquire(&g_tlbRequest.lock, &flags)) {
            // Busy. Nothing is held and nothing computed above is kept, so
            // take interrupts (ticks, and the holder's shootdown IPI if this
            // CPU is one of its targets) until the lock looks free.
            if (!irqOnRetries++) g_tlbWaitStats.IrqOnLockWait();
            __asm__ volatile("sti" ::: "memory");
            for (uint32_t i = 0; i < 256 &&
                 __atomic_load_n(&g_tlbRequest.lock.serving, __ATOMIC_ACQUIRE) !=
                 __atomic_load_n(&g_tlbRequest.lock.next, __ATOMIC_RELAXED); ++i)
                __asm__ volatile("pause" ::: "memory");
            __asm__ volatile("cli" ::: "memory");
            continue;
        }
        const uint64_t waitLocked = TlbWaitNow();
        g_tlbRequest.targetCr3 = targetCr3;
        g_tlbRequest.addr = address;
        __atomic_store_n(&g_tlbRequest.unconditional, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&g_tlbRequest.targetMask, targetMask, __ATOMIC_RELAXED);
        const uint64_t gen = __atomic_add_fetch(&g_tlbRequest.generation, 1, __ATOMIC_ACQ_REL);
        for (uint32_t i = 0; i < cpuCount; ++i)
            if (targetMask & (1ULL << i)) ApicSendTlbShootdownIpi(i);
        const uint64_t pending = TlbShootdownWait(myCpu, targetMask, targetCr3, address, gen, caller);
        IrqSpinLockRelease(&g_tlbRequest.lock, flags);
        g_tlbWaitStats.Complete(waitStart, waitLocked, TlbWaitNow(), myCpu, caller, pending);
        break;
    }
    if (irqOn) __asm__ volatile("sti" ::: "memory");
}

void TlbShootdown(uint64_t targetCr3, uint64_t virtualAddr, uint64_t cpuMask)
{
    Shootdown(targetCr3, virtualAddr, cpuMask, false, reinterpret_cast<uint64_t>(__builtin_return_address(0)));
}

void TlbShootdownFull(uint64_t targetCr3, uint64_t cpuMask)
{
    Shootdown(targetCr3, 0, cpuMask, false, reinterpret_cast<uint64_t>(__builtin_return_address(0)));
}

void TlbShootdownUser(uint64_t targetCr3, uint64_t address, uint64_t cpuMask)
{
    Shootdown(targetCr3, address, cpuMask, true, reinterpret_cast<uint64_t>(__builtin_return_address(0)));
}

// BRO-179 quarantine drain barrier — passive epoch implementation (see the
// design note above TlbEpochFlushLocal). Bumps the global epoch, flushes self,
// then waits (holding NO lock) until every online CPU has flushed since the bump.
// PANICS on timeout — never returns having left a CPU un-flushed, because the
// drainer releases physical frames back to the allocator only after this returns.
//
// MUST be called from a context with IF=1 and NO IrqSpinLock held (it busy-waits
// for remote CPUs to reach their next safe point). The PMM drain thread satisfies
// this.
void TlbFlushAllCpusBarrier()
{
    // One-time precondition check: the CR3-reload flush is a FULL flush only when
    // global pages are disabled (CR4.PGE off). The panel flagged this as the
    // single thing that would silently defeat the fix. Verify once; fail loud if
    // PGE is ever enabled so this is caught immediately, not as recurring SIG1.
    static volatile bool s_pgeChecked = false;
    if (!s_pgeChecked)
    {
        uint64_t cr4;
        __asm__ volatile("movq %%cr4, %0" : "=r"(cr4));
        if (cr4 & ((1ULL << 7) | (1ULL << 17)))
            KernelPanic("BRO-179: CR4.PGE or CR4.PCIDE is set — epoch barrier's CR3 reload no "
                        "longer flushes global kernel pages; switch to CR4.PGE "
                        "toggle or INVPCID-all (cr4=0x%lx)", cr4);
        s_pgeChecked = true;
    }

    // Always flush self first (covers uniprocessor and the drainer's own CPU).
    {
        uint64_t cr3;
        __asm__ volatile("movq %%cr3, %0" : "=r"(cr3));
        __asm__ volatile("movq %0, %%cr3" :: "r"(cr3) : "memory");
    }

    uint32_t cpuCount = SmpGetCpuCount();
    if (cpuCount <= 1)
        return;

    uint32_t myCpu = SmpCurrentCpuIndex();

    // Snapshot the online set we will wait on.
    uint64_t onlineMask = 0;
    for (uint32_t i = 0; i < cpuCount; i++)
    {
        const CpuInfo* info = SmpGetCpu(i);
        if (info && info->online)
            onlineMask |= (1ULL << i);
    }

    // Bump the epoch: every CPU must perform a full flush AFTER this point before
    // any frame freed before this point may be reused.
    uint64_t target = __atomic_add_fetch(&g_tlbEpoch, 1, __ATOMIC_ACQ_REL);

    // Self is flushed as of the reload above (which happened after the bump's
    // read-modify-write is irrelevant — self already has a fresh TLB).
    if (myCpu < MAX_CPUS)
        __atomic_store_n(&g_cpuFlushedEpoch[myCpu], target, __ATOMIC_RELEASE);

    // Wait, holding NO lock, until every other online CPU has flushed >= target.
    // A CPU normally reaches this passively: its LAPIC timer tick (IF=1) runs
    // TlbEpochFlushLocal() within a bounded time of leaving any IF=0 section. But
    // a CPU stuck in a LONG IF=0 region that never calls TlbEpochFlushLocal (e.g.
    // spinning in SerialLockAcquire, which holds cli across its whole critical
    // section) would never flush and would starve this barrier (BRO-179 timeout
    // panic). So after a passive grace period we ESCALATE: send a targeted NMI to
    // each still-missing CPU. The NMI is delivered even with IF=0 and, while
    // g_tlbNmiActive is set, the handler runs TlbNmiFlushRecord() to flush+publish
    // for that CPU. Deadlock-free: we hold no lock, so no CPU can be blocked on us.
    static constexpr uint32_t BARRIER_MAX_NMI_ROUNDS = 12; // ~0.5s total budget
    uint64_t spins = 0;
    uint32_t nmiRounds = 0;
    bool nmiArmed = false;
    for (;;)
    {
        uint64_t missing = 0;
        for (uint32_t i = 0; i < cpuCount; i++)
        {
            if (i == myCpu || !(onlineMask & (1ULL << i))) continue;
            if (__atomic_load_n(&g_cpuFlushedEpoch[i], __ATOMIC_ACQUIRE) < target)
                missing |= (1ULL << i);
        }
        if (missing == 0)
        {
            if (nmiArmed)
                __atomic_store_n(&g_tlbNmiActive, 0u, __ATOMIC_RELEASE);
            return;
        }

        __asm__ volatile("pause" ::: "memory");

        // First escalation after a passive grace; each subsequent NMI round
        // waits four times longer and re-sends, to ride out a CPU briefly
        // trapped in an SMI (which masks NMI) before declaring a genuine wedge.
        // These are pause-iteration counts (hundreds of ms each on hardware),
        // not the "~10ms"/"~40ms" once documented here.
        const uint64_t limit = (nmiRounds == 0)
                                   ? TLB_EPOCH_BARRIER_SPINS
                                   : (TLB_EPOCH_BARRIER_SPINS * 4);
        if (++spins > limit)
        {
            if (nmiRounds < BARRIER_MAX_NMI_ROUNDS)
            {
                // Arm the NMI epoch-service path, then poke each stuck CPU. Re-read
                // info->online so a genuinely parked AP is never targeted (it would
                // never ack and falsely trip the wedge panic below).
                __atomic_store_n(&g_tlbNmiActive, 1u, __ATOMIC_RELEASE);
                nmiArmed = true;
                for (uint32_t i = 0; i < cpuCount; i++)
                {
                    if (!(missing & (1ULL << i))) continue;
                    const CpuInfo* info = SmpGetCpu(i);
                    if (info && info->online)
                        ApicSendNmi(info->apicId);
                }
                nmiRounds++;
                spins = 0;
                continue;
            }
            // NMI escalation exhausted: a CPU is genuinely wedged (or in an
            // unbounded SMI). Refuse to release frames; fail loud.
            __atomic_store_n(&g_tlbNmiActive, 0u, __ATOMIC_RELEASE);
            KernelPanic("BRO-179: TLB epoch barrier timeout — online=0x%lx missing=0x%lx "
                        "target=%lu (a CPU never flushed even after %u NMI rounds; "
                        "refusing to release frames unsafely)",
                        onlineMask, missing, target, nmiRounds);
        }
    }
}
// The I/O APIC is accessed through two MMIO registers:
//   IOREGSEL (offset 0x00): write the register index to read/write.
//   IOWIN    (offset 0x10): read or write the selected register.
//
// Redirection table entries start at register index 0x10 (entry 0 low) and
// are 64 bits wide, accessed as two consecutive 32-bit registers:
//   lo = 0x10 + 2 * entry
//   hi = 0x11 + 2 * entry
//
// Each entry format:
//   bits  7:0  = delivery vector
//   bits 10:8  = delivery mode (000 = fixed)
//   bit  11    = destination mode (0 = physical APIC ID)
//   bit  13    = polarity (0 = active high)
//   bit  15    = trigger mode (0 = edge, 1 = level)
//   bit  16    = mask (1 = masked)
//   bits 63:56 = destination APIC ID (in hi register)

static uint64_t  g_ioApicVirt   = 0;
static uint32_t  g_ioApicGsiBase = 0;
static uint32_t g_ioApicEntries;
static IoApicRoutePolicy g_ioApicRoutePolicy;
static IrqSpinLock g_ioApicRouteLock;

static inline void IoApicWrite(uint8_t reg, uint32_t val)
{
    *reinterpret_cast<volatile uint32_t*>(g_ioApicVirt + 0x00) = reg;
    *reinterpret_cast<volatile uint32_t*>(g_ioApicVirt + 0x10) = val;
}

static inline uint32_t IoApicRead(uint8_t reg)
{
    *reinterpret_cast<volatile uint32_t*>(g_ioApicVirt + 0x00) = reg;
    return *reinterpret_cast<volatile uint32_t*>(g_ioApicVirt + 0x10);
}

bool IoApicInit(uint64_t ioApicPhysical, uint32_t gsiBase)
{
    if (ioApicPhysical == 0)
    {
        SerialPuts("IOAPIC: no I/O APIC address\n");
        return false;
    }

    g_ioApicVirt = VmmAllocPages(1, VMM_WRITABLE, MemTag::Device, KernelPid).raw();
    if (g_ioApicVirt == 0)
    {
        SerialPuts("IOAPIC: failed to allocate virtual page\n");
        return false;
    }

    PhysicalAddress oldPhys = VmmVirtToPhys(KernelPageTable, VirtualAddress(g_ioApicVirt));
    VmmUnmapPage(KernelPageTable, VirtualAddress(g_ioApicVirt));
    if (oldPhys) PmmFreePage(oldPhys);

    // Match the LAPIC register mapping's explicit uncached memory type.
    if (!VmmMapPage(KernelPageTable, VirtualAddress(g_ioApicVirt), PhysicalAddress(ioApicPhysical),
                    VMM_WRITABLE | VMM_NO_EXEC | VMM_CACHE_DISABLE | VMM_WRITE_THRU,
                    MemTag::Device, KernelPid))
    {
        SerialPuts("IOAPIC: failed to map MMIO\n");
        return false;
    }

    g_ioApicGsiBase = gsiBase;

    uint32_t version  = IoApicRead(0x01);
    uint32_t maxEntry = (version >> 16) & 0xFF;
    g_ioApicEntries=maxEntry+1;g_ioApicRoutePolicy={};

    // Mask all redirection entries at startup.
    for (uint32_t i = 0; i <= maxEntry; ++i)
    {
        IoApicWrite(static_cast<uint8_t>(0x10 + 2 * i),     0x00010000u); // masked
        IoApicWrite(static_cast<uint8_t>(0x11 + 2 * i),     0x00000000u);
    }

    SerialPrintf("IOAPIC: mapped phys 0x%p → virt 0x%p, %u entries, GSI base %u\n",
                 reinterpret_cast<void*>(ioApicPhysical),
                 reinterpret_cast<void*>(g_ioApicVirt),
                 maxEntry + 1u, gsiBase);
    return true;
}

#include "ioapic_route.inc"

void ApicInitTimerOnAp()
{
    // Software-enable the LAPIC on this AP and zero the Task Priority
    // Register so it accepts all interrupt classes. Without SVR bit 8
    // set the LAPIC silently drops the timer IRQs we're about to ask
    // it to deliver, which leaves the AP stuck in its startup hlt loop
    // forever (manifests as ~30% of boots hanging at "COMPOSITOR: thread
    // started" once everything else has gone idle).
    LapicWrite(LapicReg::SVR,
               LAPIC_SVR_ENABLE | LAPIC_SPURIOUS_VECTOR);
    LapicWrite(LapicReg::TPR, 0);

    // Start the LAPIC timer on this AP using the BSP's calibrated ticks/ms.
    // The LAPIC is already enabled and MMIO-mapped (shared virtual address).
    LapicWrite(LapicReg::TIMER_DIVIDE, 0x3);  // divide by 16
    LapicWrite(LapicReg::LVT_TIMER,
               LAPIC_TIMER_PERIODIC | LAPIC_TIMER_VECTOR);
    LapicWrite(LapicReg::TIMER_INIT_CNT, g_timerTicksPerMs);  // 1ms period
}

uint64_t ApicRawBspIrqCount()
{
    return __atomic_load_n(&g_lapicRawTickCount,__ATOMIC_RELAXED);
}

uint64_t ApicTickCount()
{
    const auto source=__atomic_load_n(&g_tickSource,__ATOMIC_ACQUIRE);
    if (source!=TickIrqs) {
        uint64_t now = 0, sample = 0;
        bool valid=false;
        if (source==TickPvclock)
            valid=KvmClockReadStableNs(&now) && TickClockElapsedMs(g_tickOriginNs,g_tickOriginMs,now,&sample);
        else if (source==TickVmwareTsc)
            valid=VmwareClockReadTicks(&now) && VmwareTscElapsedMs(g_tickOriginTsc,g_tickOriginMs,now,VmwareClockTscKhz(),&sample);
        else {
            // Same ns domain as CLOCK_MONOTONIC; anchored at origin_ms*1e6.
            now=TscClockReadNs();sample=now/1000000ULL;valid=now!=0;
        }
        if (valid)
            return TickClockPublishFloor(&g_lapicTickCount, sample);
        // Retain the last published floor through an unavailable/regressing
        // sample. Falling back to a freshly counted IRQ would invent time.
        __atomic_add_fetch(&g_tickRejectedSamples, 1, __ATOMIC_RELAXED);
    }
    return __atomic_load_n(&g_lapicTickCount, __ATOMIC_ACQUIRE);
}

uint64_t ApicReadVmwareElapsedNs()
{
    if (__atomic_load_n(&g_tickSource,__ATOMIC_ACQUIRE)!=TickVmwareTsc) return 0;
    uint64_t ticks=0,ns=0;
    if (!VmwareClockReadTicks(&ticks) ||
        !VmwareTscElapsedNs(g_tickOriginTsc,g_tickOriginMs,ticks,VmwareClockTscKhz(),&ns))
        return 0;
    static uint64_t floor=0;
    return TickClockPublishFloor(&floor,ns);
}

ApicClockSnapshot ApicGetClockSnapshot()
{
    ApicClockSnapshot snapshot{};
    snapshot.elapsedMs = ApicTickCount();
    const auto source=__atomic_load_n(&g_tickSource,__ATOMIC_ACQUIRE);
    snapshot.pvclock = source==TickPvclock;
    snapshot.vmwareTsc = source==TickVmwareTsc;
    snapshot.nativeTsc = source==TickNativeTsc;
    snapshot.rawBspIrqs = __atomic_load_n(&g_lapicRawTickCount, __ATOMIC_RELAXED);
    if (snapshot.pvclock) {
        snapshot.originNs = g_tickOriginNs;
        snapshot.originMs = g_tickOriginMs;
    }
    if (snapshot.nativeTsc) {
        const auto tsc=TscClockReadStatus();
        snapshot.originMs=g_tickOriginMs;snapshot.originNs=tsc.originNs;
        snapshot.originTsc=tsc.originTsc;snapshot.tscKhz=tsc.khz;
    }
    if (snapshot.vmwareTsc) {
        snapshot.originMs=g_tickOriginMs;
        snapshot.originTsc=g_tickOriginTsc;
        snapshot.tscKhz=VmwareClockTscKhz();
    }
    snapshot.rejectedSamples = __atomic_load_n(&g_tickRejectedSamples, __ATOMIC_RELAXED);
    snapshot.rateAdjustments = __atomic_load_n(&g_timerRateAdjustments, __ATOMIC_RELAXED);
    snapshot.timerTicksPerMs = g_timerTicksPerMs;
    snapshot.initialTimerTicksPerMs = g_timerTicksOrigCalibration;
    return snapshot;
}

} // namespace brook
