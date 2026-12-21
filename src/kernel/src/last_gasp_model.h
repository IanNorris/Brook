#pragma once
// Last-gasp breadcrumbs: pure layout, decode and classification (host tested).
//
// Why: the RTX reset itself four times during BG3 (17-19 Dec) with
// HOST_RST_STS only, no MCA, no BERT and no watchdog record, and the persisted
// lastlog ended with ordinary lines. A CPU triple fault runs no handler, so
// the only evidence is what was already in DRAM when it happened. This region
// holds, per CPU, the last syscall, the last exception/NMI vector, a timer
// tick RIP/RSP sample and a heartbeat TSC, plus a small per-CPU event ring.
// Every store into it is a non-temporal store (movnti): a platform reset drops
// dirty cache lines, and NT stores bypass the cache, so nothing waits in L1-L3.
//
// The next boot copies the region out before anything else writes it, checks
// that it survived (magic, boot tag, a fill-pattern canary that also tells
// "zeroed" from "scrambled"), and classifies how the previous boot ended from
// the state word: deliberate resets write it before their reset write; a boot
// that died without any handler leaves it at Running.
#include <stdint.h>

namespace brook::lastgasp {

inline constexpr uint64_t Page = 4096;
inline constexpr uint32_t MaxCpus = 16;            // CPUs beyond this are not tracked
inline constexpr uint32_t EventsPerCpu = 32;       // power of two
inline constexpr uint32_t CanaryBytes = 4096;      // fill-pattern page at the end
inline constexpr uint64_t RegionBytes = 32 * 1024;
inline constexpr uint64_t RegionPages = RegionBytes / Page;
inline constexpr uint64_t Magic = 0x3130505341474c42ull;  // "BLGASP01" little-endian
inline constexpr uint32_t Version = 1;
static_assert((EventsPerCpu & (EventsPerCpu - 1)) == 0, "ring size is a power of two");

// How the boot that wrote the region ended (or what it was doing last).
enum class State : uint32_t {
    Running = 1,         // no deliberate end recorded: a silent reset (triple fault, power, firmware)
    OrderlyRestart = 2,  // shutdown.cpp restart after a checked sync
    OrderlyPowerOff = 3,
    PlatformReset = 4,   // a direct reset write (bridge unclean_reset, quiesce watchdog)
    WatchdogReset = 5,   // sched watchdog hard stall escalation
    Panic = 6,           // KernelPanic / kernel exception dump: the machine halted
    FatalHalt = 7,       // #DF, fatal #MC or nested exception: that CPU halted
};

inline const char* StateName(uint32_t s)
{
    switch (static_cast<State>(s)) {
    case State::Running: return "running";
    case State::OrderlyRestart: return "orderly-restart";
    case State::OrderlyPowerOff: return "orderly-poweroff";
    case State::PlatformReset: return "platform-reset";
    case State::WatchdogReset: return "watchdog-reset";
    case State::Panic: return "panic";
    case State::FatalHalt: return "fatal-halt";
    }
    return "?";
}

// Later deliberate states may only replace an equal or lower rank.
inline constexpr uint32_t StateRank(uint32_t s)
{
    switch (static_cast<State>(s)) {
    case State::Running: return 0;
    case State::Panic: case State::FatalHalt: return 1;
    case State::PlatformReset: case State::OrderlyRestart: case State::OrderlyPowerOff: return 2;
    case State::WatchdogReset: return 3;
    }
    return 0;
}
inline constexpr uint32_t StateRank(State s) { return StateRank(uint32_t(s)); }

// Event kinds in the per-CPU ring.
enum class Event : uint8_t {
    None = 0,
    Switch = 1,      // a = new CR3, b = old CR3 (fault guard crumb)
    Exit = 2,
    ExecRoot = 3,
    RootFree = 4,
    Cr3Reject = 5,
    DoubleFault = 6, // a = RIP, b = CR2
    MachineCheck = 7,
    Integrity = 8,
    Test = 9,        // the first ten mirror faultguard::Crumb
    Nmi = 16,        // a = RIP, b = port 0x61 (bit 7 SERR, bit 6 IOCHK)
    Exception = 17,  // a = RIP, b = vector << 32 | error code (low 32)
    State = 18,      // a = new state, b = detail
    Boot = 19,       // a = boot tag
};

inline const char* EventName(uint8_t k)
{
    switch (static_cast<Event>(k)) {
    case Event::Switch: return "switch";
    case Event::Exit: return "exit";
    case Event::ExecRoot: return "exec_root";
    case Event::RootFree: return "root_free";
    case Event::Cr3Reject: return "cr3_reject";
    case Event::DoubleFault: return "double_fault";
    case Event::MachineCheck: return "machine_check";
    case Event::Integrity: return "integrity";
    case Event::Test: return "test";
    case Event::Nmi: return "nmi";
    case Event::Exception: return "exception";
    case Event::State: return "state";
    case Event::Boot: return "boot";
    case Event::None: break;
    }
    return "?";
}

struct Header {
    uint64_t magic;
    uint32_t version, cpus;   // cpus: slots in use (<= MaxCpus)
    uint64_t physBase;        // region base it was written for
    uint64_t bootTag;         // random per boot
    uint64_t bootTsc;         // TSC when the region was armed
    uint64_t tscKhz;          // 0 when unknown
    uint32_t state, stateDetail;
    uint64_t stateTsc;
};
static_assert(sizeof(Header) == 64, "last gasp header is one line");

// Per-CPU slot, four cache lines. Each line has one writer context in the
// common case; a field can tear only between a store and an interrupt on the
// same CPU, and every field stands alone.
struct CpuSlot {
    // line 0: syscall + tick
    uint64_t syscall;       // SyscallWord
    uint64_t syscallTsc;    // entry TSC
    uint64_t tickRip, tickRsp, tickCs;
    uint64_t tickTsc;       // heartbeat
    uint64_t ticks;
    uint64_t syscalls;      // entries counted at the tick (cheap: copied from a WB counter)
    // line 1: last exception / NMI / fatal
    uint64_t vector;        // vector | (error code << 32)
    uint64_t vectorRip, vectorTsc;
    uint64_t nmis;          // NMIs seen
    uint64_t fatalVector;   // 0 none, else vector + 1
    uint64_t fatalRip, fatalRsp, fatalCr2;
    // line 2: identity at the tick
    uint64_t tickPid;       // pid | tgid << 16
    uint64_t tickCr3;
    uint64_t eventNext;     // events pushed
    uint64_t reserved[5];
    // line 3: spare
    uint64_t spare[8];
};
static_assert(sizeof(CpuSlot) == 256, "cpu slot is four lines");

struct EventEntry {
    uint64_t tsc;
    uint64_t kindCpuPid;    // kind | cpu << 8 | pid << 16 | otherPid << 32
    uint64_t a, b;
};
static_assert(sizeof(EventEntry) == 32, "event entry layout");

struct Region {
    Header header;
    uint8_t pad[Page - sizeof(Header)];
    CpuSlot cpu[MaxCpus];
    EventEntry events[MaxCpus][EventsPerCpu];
};
inline constexpr uint64_t CanaryOffset = RegionBytes - CanaryBytes;
static_assert(sizeof(Region) <= CanaryOffset, "region fits before the canary page");

// Syscall word: number (16) | in-syscall flag (bit 16) | tid (16, from 20) | tgid (16, from 40).
inline constexpr uint64_t SyscallInFlag = 1ull << 16;
inline constexpr uint64_t SyscallWord(uint64_t nr, uint32_t tid, uint32_t tgid, bool inside)
{
    return (nr & 0xffff) | (inside ? SyscallInFlag : 0) | (uint64_t(tid & 0xffff) << 20) |
        (uint64_t(tgid & 0xffff) << 40);
}
inline constexpr uint32_t SyscallNr(uint64_t w) { return uint32_t(w & 0xffff); }
inline constexpr bool SyscallInside(uint64_t w) { return w & SyscallInFlag; }
inline constexpr uint32_t SyscallTid(uint64_t w) { return uint32_t((w >> 20) & 0xffff); }
inline constexpr uint32_t SyscallTgid(uint64_t w) { return uint32_t((w >> 40) & 0xffff); }

// The canary page: each word is a function of its physical address and the
// boot tag, so a surviving page is recognisable and cannot be confused with
// the previous-previous boot.
inline constexpr uint64_t CanaryWord(uint64_t physAddress, uint64_t bootTag)
{
    uint64_t x = physAddress ^ bootTag ^ 0x5bd1e9955bd1e995ull;
    x ^= x >> 29; x *= 0xbf58476d1ce4e5b9ull; x ^= x >> 32;
    return x;
}

// Survival of the previous boot's region, judged before anything is written.
enum class Survival : uint8_t {
    Preserved = 1,   // header valid, canary intact
    Partial = 2,     // header valid, canary partly lost
    Zeroed = 3,      // no header, region almost all zero (firmware cleared it)
    Lost = 4,        // no header, non-zero content (overwritten or scrambled)
};
inline const char* SurvivalName(Survival s)
{
    switch (s) {
    case Survival::Preserved: return "preserved";
    case Survival::Partial: return "partial";
    case Survival::Zeroed: return "zeroed";
    case Survival::Lost: return "lost";
    }
    return "?";
}

struct Verdict {
    Survival survival;
    bool headerValid;
    uint32_t canaryMatch, canaryWords;
    uint32_t zeroWords, totalWords;   // over the whole region
};

inline bool HeaderValid(const Header& h, uint64_t physBase)
{
    return h.magic == Magic && h.version == Version && h.physBase == physBase && h.cpus <= MaxCpus &&
        h.bootTag != 0;
}

// `words` is a copy of the whole region (RegionBytes / 8 words).
inline Verdict Judge(const uint64_t* words, uint64_t physBase)
{
    Verdict v{};
    const auto& h = *reinterpret_cast<const Header*>(words);
    v.headerValid = HeaderValid(h, physBase);
    v.totalWords = uint32_t(RegionBytes / 8);
    for (uint32_t i = 0; i < v.totalWords; ++i) if (!words[i]) ++v.zeroWords;
    v.canaryWords = CanaryBytes / 8;
    const uint32_t first = uint32_t(CanaryOffset / 8);
    if (v.headerValid)
        for (uint32_t i = 0; i < v.canaryWords; ++i)
            if (words[first + i] == CanaryWord(physBase + (uint64_t(first) + i) * 8, h.bootTag)) ++v.canaryMatch;
    if (v.headerValid) v.survival = v.canaryMatch == v.canaryWords ? Survival::Preserved : Survival::Partial;
    else v.survival = v.zeroWords * 100ull >= v.totalWords * 99ull ? Survival::Zeroed : Survival::Lost;
    return v;
}

// One-word classification of the previous reset for the boot report.
enum class ResetClass : uint8_t {
    Unknown = 0,    // region did not survive: fall back to TPM orderly bit / lastlog
    Orderly = 1,
    Watchdog = 2,
    Panic = 3,      // includes fatal halts (#DF/#MC/nested)
    Platform = 4,   // a deliberate reset write that was not an orderly shutdown
    Silent = 5,     // state still Running: nothing ran before the reset
};
inline const char* ResetClassName(ResetClass c)
{
    switch (c) {
    case ResetClass::Unknown: return "unknown";
    case ResetClass::Orderly: return "orderly";
    case ResetClass::Watchdog: return "watchdog";
    case ResetClass::Panic: return "panic";
    case ResetClass::Platform: return "platform-reset";
    case ResetClass::Silent: return "silent";
    }
    return "?";
}
inline ResetClass Classify(const Verdict& v, uint32_t state)
{
    if (!v.headerValid) return ResetClass::Unknown;
    switch (static_cast<State>(state)) {
    case State::Running: return ResetClass::Silent;
    case State::OrderlyRestart:
    case State::OrderlyPowerOff: return ResetClass::Orderly;
    case State::WatchdogReset: return ResetClass::Watchdog;
    case State::Panic:
    case State::FatalHalt: return ResetClass::Panic;
    case State::PlatformReset: return ResetClass::Platform;
    }
    return ResetClass::Unknown;
}

// Entries of one CPU ring newest first (index 0 = newest); false past the oldest.
inline bool EventAt(const Region& r, uint32_t cpu, uint32_t index, EventEntry& out)
{
    if (cpu >= MaxCpus || index >= EventsPerCpu) return false;
    const uint64_t next = r.cpu[cpu].eventNext;
    if (index >= next) return false;
    out = r.events[cpu][(next - 1 - index) & (EventsPerCpu - 1)];
    return out.tsc != 0;
}

// Microseconds from `then` to `now` given TSC kHz; ~0 when unknown.
inline uint64_t TscDeltaUs(uint64_t now, uint64_t then, uint64_t tscKhz)
{
    if (!tscKhz || now < then) return ~uint64_t(0);
    return (now - then) * 1000 / tscKhz;
}

// Newest sign of life in a region: the largest TSC any writer left.
inline uint64_t NewestTsc(const Region& r)
{
    uint64_t newest = r.header.stateTsc;
    for (uint32_t c = 0; c < MaxCpus; ++c) {
        const auto& s = r.cpu[c];
        const uint64_t v[] = {s.tickTsc, s.syscallTsc, s.vectorTsc};
        for (uint64_t x : v) if (x > newest) newest = x;
        for (uint32_t i = 0; i < EventsPerCpu; ++i) if (r.events[c][i].tsc > newest) newest = r.events[c][i].tsc;
    }
    return newest;
}

// The boot report of a previous region, one "lastgasp:" line per row.
// `Text` needs str(const char*) and num(uint64_t, bool hex). `maxEvents`
// newest events over all CPUs are listed, newest first.
template<class Text>
inline void FormatReport(Text& t, const uint64_t* words, uint64_t physBase, uint32_t maxEvents)
{
    const Verdict v = Judge(words, physBase);
    const auto& r = *reinterpret_cast<const Region*>(words);
    const ResetClass cls = Classify(v, v.headerValid ? r.header.state : 0);
    t.str("lastgasp: previous boot class="); t.str(ResetClassName(cls));
    t.str(" survival="); t.str(SurvivalName(v.survival));
    t.str(" canary="); t.num(v.canaryMatch); t.str("/"); t.num(v.canaryWords);
    t.str(" zero_words="); t.num(v.zeroWords); t.str("/"); t.num(v.totalWords);
    if (!v.headerValid) {
        t.str(cls == ResetClass::Unknown && v.survival == Survival::Zeroed
                  ? " (RAM cleared across the reset: use lastlog/TPM orderly bit)\n"
                  : " (RAM not preserved or never armed: use lastlog/TPM orderly bit)\n");
        return;
    }
    const auto& h = r.header;
    const uint64_t newest = NewestTsc(r);
    auto age = [&](uint64_t tsc) {
        if (!tsc) { t.str("-"); return; }
        const uint64_t us = TscDeltaUs(newest, tsc, h.tscKhz);
        if (us == ~uint64_t(0)) { t.str("tsc-"); t.num(newest - tsc); } else { t.num(us); t.str("us"); }
    };
    t.str(" state="); t.str(StateName(h.state)); t.str(" detail="); t.num(h.stateDetail);
    t.str(" boot_tag="); t.num(h.bootTag, true); t.str(" cpus="); t.num(h.cpus);
    t.str(" tsc_khz="); t.num(h.tscKhz);
    t.str(" alive_after_arm="); age(h.bootTsc); t.str("\n");
    for (uint32_t c = 0; c < h.cpus && c < MaxCpus; ++c) {
        const auto& s = r.cpu[c];
        if (!s.ticks && !s.syscallTsc && !s.vectorTsc && !s.fatalVector) continue;
        t.str("lastgasp: prev cpu="); t.num(c);
        t.str(" heartbeat_age="); age(s.tickTsc); t.str(" ticks="); t.num(s.ticks);
        t.str(" tick_rip="); t.num(s.tickRip, true); t.str(" tick_rsp="); t.num(s.tickRsp, true);
        t.str(" ring="); t.num(s.tickCs & 3);
        t.str(" pid="); t.num(s.tickPid & 0xffff); t.str(" tgid="); t.num((s.tickPid >> 16) & 0xffff);
        t.str(" cr3="); t.num(s.tickCr3, true);
        t.str(" sys="); t.num(SyscallNr(s.syscall)); t.str(SyscallInside(s.syscall) ? " in_syscall=1" : " in_syscall=0");
        t.str(" sys_tid="); t.num(SyscallTid(s.syscall)); t.str(" sys_age="); age(s.syscallTsc);
        t.str(" vec="); t.num(s.vector & 0xff); t.str(" err="); t.num(s.vector >> 32, true);
        t.str(" vec_rip="); t.num(s.vectorRip, true); t.str(" vec_age="); age(s.vectorTsc);
        t.str(" nmis="); t.num(s.nmis);
        if (s.fatalVector) {
            t.str(" FATAL vec="); t.num(s.fatalVector - 1); t.str(" rip="); t.num(s.fatalRip, true);
            t.str(" rsp="); t.num(s.fatalRsp, true); t.str(" cr2="); t.num(s.fatalCr2, true);
        }
        t.str("\n");
    }
    // Newest events over all CPUs: repeatedly take the newest one not yet shown.
    uint32_t taken[MaxCpus]{};
    for (uint32_t n = 0; n < maxEvents; ++n) {
        int best = -1; EventEntry bestEntry{};
        for (uint32_t c = 0; c < h.cpus && c < MaxCpus; ++c) {
            EventEntry e{};
            if (!EventAt(r, c, taken[c], e)) continue;
            if (best < 0 || e.tsc > bestEntry.tsc) { best = int(c); bestEntry = e; }
        }
        if (best < 0) break;
        ++taken[best];
        const auto& e = bestEntry;
        t.str("lastgasp: prev event age="); age(e.tsc); t.str(" cpu="); t.num(uint32_t(best));
        t.str(" kind="); t.str(EventName(uint8_t(e.kindCpuPid & 0xff)));
        t.str(" pid="); t.num((e.kindCpuPid >> 16) & 0xffff); t.str(" other="); t.num((e.kindCpuPid >> 32) & 0xffff);
        t.str(" a="); t.num(e.a, true); t.str(" b="); t.num(e.b, true); t.str("\n");
    }
}

} // namespace brook::lastgasp
