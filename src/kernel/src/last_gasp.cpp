// last_gasp.cpp -- reset-surviving breadcrumbs (last_gasp.h, last_gasp_model.h).
// Built -mgeneral-regs-only: the NMI, #DF, #MC and LAPIC timer paths call in.
// Every store into the region is MOVNTI (non-temporal): a platform reset drops
// dirty cache lines, so a plain store could still be sitting in L1-L3 when a
// triple fault resets the machine. No locks, no GS access on the fatal paths.
#include "last_gasp.h"
#include "compat_census.h"
#include "cpu.h"
#include "kprintf.h"
#include "net.h"
#include "process.h"
#include "scheduler.h"
#include "smp.h"
#include "string.h"
#include "strong_random.h"
#include "tsc_clock.h"
#include "memory/physical_memory.h"
#include "memory/virtual_memory.h"

extern "C" uint8_t g_lastGaspSyscalls = 0;

namespace brook {
namespace {
using namespace lastgasp;

Region* g_region;     // direct-map view, null until armed
uint64_t g_base;
uint32_t g_cpus;
// The previous boot's region, copied before this boot writes anything.
alignas(64) uint64_t g_previous[RegionBytes / 8];
bool g_previousCopied;
// WB shadows of the region's counters: the writers never load a line they
// just wrote with MOVNTI (that load would force the write-combining buffer out
// and cost ~100 ns); the region gets an NT copy of each new value.
uint64_t g_syscallCounts[MaxCpus];
uint64_t g_eventNext[MaxCpus], g_ticks[MaxCpus], g_nmis[MaxCpus];

inline uint64_t Rdtsc()
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (uint64_t(hi) << 32) | lo;
}
inline void Nt(uint64_t* p, uint64_t v) { __asm__ volatile("movnti %1, %0" : "=m"(*p) : "r"(v)); }
inline void Fence() { __asm__ volatile("sfence" ::: "memory"); }

inline CpuSlot* Slot(uint32_t cpu)
{
    Region* r = __atomic_load_n(&g_region, __ATOMIC_ACQUIRE);
    return r && cpu < MaxCpus ? &r->cpu[cpu] : nullptr;
}

void Push(uint32_t cpu, Event kind, uint32_t pid, uint32_t other, uint64_t a, uint64_t b)
{
    Region* r = __atomic_load_n(&g_region, __ATOMIC_ACQUIRE);
    if (!r || cpu >= MaxCpus) return;
    CpuSlot& s = r->cpu[cpu];
    // One writer per ring (this CPU); an interrupt that pushes in between
    // takes the next slot, so at worst one entry is torn.
    const uint64_t n = g_eventNext[cpu]++;
    Nt(&s.eventNext, n + 1);
    EventEntry& e = r->events[cpu][n & (EventsPerCpu - 1)];
    Nt(&e.a, a);
    Nt(&e.b, b);
    Nt(&e.kindCpuPid, uint64_t(uint8_t(kind)) | (uint64_t(cpu & 0xff) << 8) | (uint64_t(pid & 0xffff) << 16) |
                          (uint64_t(other & 0xffff) << 32));
    Nt(&e.tsc, Rdtsc());
}

// Plain fill of a fresh region: done once with interrupts on, then flushed.
void FlushRange(const void* start, uint64_t bytes)
{
    const uint64_t first = reinterpret_cast<uint64_t>(start) & ~uint64_t(63);
    const uint64_t end = reinterpret_cast<uint64_t>(start) + bytes;
    for (uint64_t p = first; p < end; p += 64) __asm__ volatile("clflush (%0)" :: "r"(p) : "memory");
    __asm__ volatile("mfence" ::: "memory");
}

char g_report[12288];
uint32_t g_reportBytes;

void PrintLines(const char* text)
{
    for (const char* line = text; *line;) {
        const char* end = line;
        while (*end && *end != '\n') ++end;
        char copy[320];
        uint32_t n = uint32_t(end - line);
        if (n > sizeof(copy) - 1) n = sizeof(copy) - 1;
        memcpy(copy, line, n);
        copy[n] = 0;
        KPrintf("%s\n", copy);
        line = *end ? end + 1 : end;
    }
}
} // namespace

void LastGaspBootLoad()
{
    const uint64_t base = PmmLastGaspBase();
    if (!base) { KPrintf("lastgasp: no region in this memory map\n"); return; }
    auto* raw = reinterpret_cast<uint64_t*>(PhysToVirt(PhysicalAddress(base)).raw());
    memcpy(g_previous, raw, sizeof(g_previous));
    g_previousCopied = true;
    {
        CompatText t(g_report, sizeof(g_report));
        FormatReport(t, g_previous, base, 40);
        g_reportBytes = t.used;
    }
    PrintLines(g_report);

    // Arm for this boot: zero, canary page, header last.
    uint64_t tag = 0;
    if (!RdrandU64(&tag) || !tag) tag = Rdtsc() | 1;
    memset(raw, 0, CanaryOffset);
    for (uint64_t i = CanaryOffset / 8; i < RegionBytes / 8; ++i) raw[i] = CanaryWord(base + i * 8, tag);
    auto* r = reinterpret_cast<Region*>(raw);
    const uint32_t cpus = SmpGetCpuCount();
    g_cpus = cpus ? (cpus < MaxCpus ? cpus : MaxCpus) : MaxCpus;
    Header h{};
    h.version = Version; h.cpus = g_cpus; h.physBase = base; h.bootTag = tag; h.bootTsc = Rdtsc();
    h.state = uint32_t(State::Running); h.stateTsc = h.bootTsc;
    r->header = h;
    FlushRange(raw, RegionBytes);
    Nt(&r->header.magic, Magic);
    Fence();
    g_base = base;
    __atomic_store_n(&g_region, r, __ATOMIC_RELEASE);
    Push(0, Event::Boot, 0, 0, tag, base);
    KPrintf("lastgasp: region %lx..%lx armed boot_tag=%lx (movnti breadcrumbs; syscalls %s)\n",
            (unsigned long)base, (unsigned long)(base + RegionBytes), (unsigned long)tag,
            g_lastGaspSyscalls ? "on" : "off (tick-sampled)");
}

static uint8_t g_smpIndexReady;

uint32_t LastGaspCpu()
{
    if (!__atomic_load_n(&g_region, __ATOMIC_ACQUIRE)) return ~0u;
    if (!__atomic_load_n(&g_smpIndexReady, __ATOMIC_ACQUIRE)) return 0;
    if (ReadMsr(0xC0000101u) < 0xFFFF800000000000ull) return ~0u;
    return SmpCurrentCpuIndex();
}

void LastGaspLateBoot()
{
    Region* r = __atomic_load_n(&g_region, __ATOMIC_ACQUIRE);
    if (!r) return;
    __atomic_store_n(&g_smpIndexReady, uint8_t(1), __ATOMIC_RELEASE);
    const auto st = TscClockReadStatus();
    Nt(&r->header.tscKhz, st.khz);
    const uint32_t cpus = SmpGetCpuCount();
    if (cpus) {
        g_cpus = cpus < MaxCpus ? cpus : MaxCpus;
        uint64_t* word = reinterpret_cast<uint64_t*>(&r->header.version);  // version | cpus << 32
        Nt(word, uint64_t(Version) | (uint64_t(g_cpus) << 32));
    }
    Fence();
}

void LastGaspTick(uint32_t cpu, uint64_t rip, uint64_t cs, uint64_t rsp)
{
    CpuSlot* s = Slot(cpu);
    if (!s) return;
    Nt(&s->tickRip, rip);
    Nt(&s->tickRsp, rsp);
    Nt(&s->tickCs, cs);
    Nt(&s->ticks, ++g_ticks[cpu]);
    Nt(&s->syscalls, g_syscallCounts[cpu]);
    if (const Process* p = ProcessCurrent(); p && p->magic == PROCESS_MAGIC) {
        Nt(&s->tickPid, uint64_t(p->pid) | (uint64_t(p->tgid) << 16));
        uint64_t cr3;
        __asm__ volatile("movq %%cr3, %0" : "=r"(cr3));
        Nt(&s->tickCr3, cr3);
        // The task's own syscall fields (written at syscall entry anyway).
        if (!__atomic_load_n(&g_lastGaspSyscalls, __ATOMIC_RELAXED)) {
            const bool inside = (p->syscallEntryMs >> 63) != 0;
            Nt(&s->syscall, SyscallWord(p->currentSyscallNum, p->pid, p->tgid, inside));
        }
    }
    Nt(&s->tickTsc, Rdtsc());
    Fence();
}

void LastGaspSyscall(uint32_t cpu, uint64_t nr, uint32_t tid, uint32_t tgid)
{
    if (cpu >= MaxCpus) return;
    ++g_syscallCounts[cpu];
    CpuSlot* s = Slot(cpu);
    if (!s) return;
    Nt(&s->syscall, SyscallWord(nr, tid, tgid, true));
    Nt(&s->syscallTsc, Rdtsc());
}

void LastGaspVector(uint32_t cpu, uint32_t vector, uint32_t errorCode, uint64_t rip)
{
    CpuSlot* s = Slot(cpu);
    if (!s) return;
    Nt(&s->vector, uint64_t(vector) | (uint64_t(errorCode) << 32));
    Nt(&s->vectorRip, rip);
    Nt(&s->vectorTsc, Rdtsc());
    Push(cpu, Event::Exception, 0, 0, rip, (uint64_t(vector) << 32) | errorCode);
    Fence();
}

void LastGaspNmi(uint32_t cpu, uint64_t rip)
{
    CpuSlot* s = Slot(cpu);
    if (!s) return;
    Nt(&s->nmis, ++g_nmis[cpu]);
    uint8_t port61;
    __asm__ volatile("inb $0x61, %0" : "=a"(port61));  // read only: SERR (bit 7) / IOCHK (bit 6) NMI status
    Nt(&s->vector, 2);
    Nt(&s->vectorRip, rip);
    Nt(&s->vectorTsc, Rdtsc());
    Push(cpu, Event::Nmi, 0, 0, rip, port61);
    Fence();
}

void LastGaspFatal(uint32_t cpu, uint32_t vector, uint64_t rip, uint64_t rsp, uint64_t cr2)
{
    CpuSlot* s = Slot(cpu);
    if (!s) return;
    Nt(&s->fatalRip, rip);
    Nt(&s->fatalRsp, rsp);
    Nt(&s->fatalCr2, cr2);
    Nt(&s->fatalVector, uint64_t(vector) + 1);
    Push(cpu, vector == 8 ? Event::DoubleFault : vector == 18 ? Event::MachineCheck : Event::Exception,
         0, 0, rip, (uint64_t(vector) << 32));
    Fence();
}

void LastGaspEvent(uint32_t cpu, Event kind, uint32_t pid, uint32_t otherPid, uint64_t a, uint64_t b)
{
    Push(cpu, kind, pid, otherPid, a, b);
}

void LastGaspSetState(State state, uint32_t detail)
{
    Region* r = __atomic_load_n(&g_region, __ATOMIC_ACQUIRE);
    if (!r) return;
    // Never downgrade: a watchdog reset that follows a #DF halt stays
    // "watchdog", and the platform reset write it issues does not hide it.
    if (StateRank(state) < StateRank(r->header.state)) return;
    uint64_t* word = reinterpret_cast<uint64_t*>(&r->header.state);  // state | detail << 32
    Nt(word, uint64_t(uint32_t(state)) | (uint64_t(detail) << 32));
    Nt(&r->header.stateTsc, Rdtsc());
    Fence();
    const uint32_t cpu = LastGaspCpu();
    Push(cpu, Event::State, 0, 0, uint32_t(state), detail);
    Fence();
}

ResetClass LastGaspPreviousClass()
{
    if (!g_previousCopied) return ResetClass::Unknown;
    const Verdict v = Judge(g_previous, g_base ? g_base : PmmLastGaspBase());
    return Classify(v, reinterpret_cast<const Region*>(g_previous)->header.state);
}

uint32_t LastGaspFormat(char* out, uint32_t capacity, bool withPrevious)
{
    CompatText t(out, capacity);
    Region* r = __atomic_load_n(&g_region, __ATOMIC_ACQUIRE);
    t.str("lastgasp armed="); t.num(r ? 1 : 0);
    t.str(" base="); t.num(g_base, true);
    t.str(" syscalls="); t.str(__atomic_load_n(&g_lastGaspSyscalls, __ATOMIC_RELAXED) ? "on" : "tick");
    if (r) {
        t.str(" state="); t.str(StateName(r->header.state)); t.str(" boot_tag="); t.num(r->header.bootTag, true);
        t.str(" tsc_khz="); t.num(r->header.tscKhz);
    }
    t.str("\n");
    if (r) {
        const uint64_t now = Rdtsc();
        const uint64_t khz = r->header.tscKhz;
        for (uint32_t c = 0; c < g_cpus && c < MaxCpus; ++c) {
            const CpuSlot& s = r->cpu[c];
            t.str("lastgasp cpu="); t.num(c);
            t.str(" hb_us="); t.num(TscDeltaUs(now, s.tickTsc, khz));
            t.str(" ticks="); t.num(s.ticks); t.str(" syscalls="); t.num(s.syscalls);
            t.str(" pid="); t.num(s.tickPid & 0xffff); t.str(" sys="); t.num(SyscallNr(s.syscall));
            t.str(" in="); t.num(SyscallInside(s.syscall)); t.str(" vec="); t.num(s.vector & 0xff);
            t.str(" nmis="); t.num(s.nmis); t.str(" fatal="); t.num(s.fatalVector);
            t.str("\n");
        }
    }
    if (withPrevious && g_previousCopied && g_reportBytes) {
        t.str("== previous boot (lastgasp RAM) ==\n");
        t.str(g_report);
    }
    return t.used;
}

bool LastGaspHandleCommand(const char* cmd)
{
    if (strncmp(cmd, "lastgasp", 8) != 0) return false;
    const char* rest = cmd + 8;
    if (!strcmp(rest, " syscalls on") || !strcmp(rest, " syscalls off")) {
        __atomic_store_n(&g_lastGaspSyscalls, uint8_t(rest[11] == 'n'), __ATOMIC_RELEASE);
    } else if (!strcmp(rest, " test-state")) {
        // Bridge self-check of the classifier on the next boot: marks this
        // boot as a platform reset without resetting.
        LastGaspSetState(State::PlatformReset, 0x7e57);
    } else if (*rest && strcmp(rest, " status") != 0 && strcmp(rest, " previous") != 0) {
        DebugChannelSend("{\"lastgasp_error\":\"Usage: lastgasp status|previous|syscalls on|syscalls off|test-state\"}\n");
        return true;
    }
    static char text[16384];
    const bool previous = !strcmp(rest, " previous");
    if (previous) {
        memcpy(text, g_report, g_reportBytes < sizeof(text) - 1 ? g_reportBytes : sizeof(text) - 1);
        text[g_reportBytes < sizeof(text) - 1 ? g_reportBytes : sizeof(text) - 1] = 0;
    } else {
        LastGaspFormat(text, sizeof(text));
    }
    static char reply[20480];
    CompatText r(reply, sizeof(reply));
    r.str("{\"lastgasp\":\"");
    for (const char* p = text; *p; ++p) {
        if (*p == '\n') r.str("\\n");
        else if (*p == '"' || *p == '\\') { char e[3] = {'\\', *p, 0}; r.str(e); }
        else { char c[2] = {*p, 0}; r.str(c); }
    }
    r.str("\"}\n");
    DebugChannelSend(reply);
    return true;
}

} // namespace brook
