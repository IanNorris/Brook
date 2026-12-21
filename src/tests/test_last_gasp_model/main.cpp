#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "../../kernel/src/last_gasp_model.h"

using namespace brook::lastgasp;

namespace {
struct Text {
    std::string s;
    void str(const char* p) { s += p; }
    void num(uint64_t v, bool hex = false)
    {
        char b[32];
        snprintf(b, sizeof(b), hex ? "0x%llx" : "%llu", static_cast<unsigned long long>(v));
        s += b;
    }
};

constexpr uint64_t Base = 0x106eb00000ull, Tag = 0x1234abcdull;

std::vector<uint64_t> Armed(uint32_t state)
{
    std::vector<uint64_t> w(RegionBytes / 8, 0);
    auto& r = *reinterpret_cast<Region*>(w.data());
    r.header.magic = Magic; r.header.version = Version; r.header.cpus = 4;
    r.header.physBase = Base; r.header.bootTag = Tag; r.header.bootTsc = 1000;
    r.header.tscKhz = 1000000; r.header.state = state;
    for (uint64_t i = CanaryOffset / 8; i < w.size(); ++i) w[i] = CanaryWord(Base + i * 8, Tag);
    return w;
}
} // namespace

int main()
{
    // Syscall word round trip.
    {
        const uint64_t w = SyscallWord(202, 4321, 4000, true);
        assert(SyscallNr(w) == 202 && SyscallInside(w) && SyscallTid(w) == 4321 && SyscallTgid(w) == 4000);
        assert(!SyscallInside(SyscallWord(1, 2, 3, false)));
    }
    // A region the firmware zeroed, and one with random content.
    {
        std::vector<uint64_t> zero(RegionBytes / 8, 0);
        const Verdict v = Judge(zero.data(), Base);
        assert(!v.headerValid && v.survival == Survival::Zeroed && Classify(v, 0) == ResetClass::Unknown);
        std::vector<uint64_t> noise(RegionBytes / 8);
        uint64_t x = 88172645463325252ull;
        for (auto& n : noise) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; n = x; }
        assert(Judge(noise.data(), Base).survival == Survival::Lost);
    }
    // Preserved, still Running: a silent reset.
    {
        auto w = Armed(uint32_t(State::Running));
        Verdict v = Judge(w.data(), Base);
        assert(v.headerValid && v.survival == Survival::Preserved && v.canaryMatch == v.canaryWords);
        assert(Classify(v, uint32_t(State::Running)) == ResetClass::Silent);
        // Wrong base (region moved) or a damaged canary.
        assert(!Judge(w.data(), Base + Page).headerValid);
        w[CanaryOffset / 8 + 3] ^= 1;
        v = Judge(w.data(), Base);
        assert(v.survival == Survival::Partial && v.canaryMatch == v.canaryWords - 1);
    }
    // Every deliberate state classifies; rank order keeps the watchdog.
    {
        const Verdict v = Judge(Armed(1).data(), Base);
        assert(Classify(v, uint32_t(State::OrderlyRestart)) == ResetClass::Orderly);
        assert(Classify(v, uint32_t(State::OrderlyPowerOff)) == ResetClass::Orderly);
        assert(Classify(v, uint32_t(State::WatchdogReset)) == ResetClass::Watchdog);
        assert(Classify(v, uint32_t(State::Panic)) == ResetClass::Panic);
        assert(Classify(v, uint32_t(State::FatalHalt)) == ResetClass::Panic);
        assert(Classify(v, uint32_t(State::PlatformReset)) == ResetClass::Platform);
        assert(StateRank(State::WatchdogReset) > StateRank(State::PlatformReset));
        assert(StateRank(State::PlatformReset) > StateRank(State::FatalHalt));
        assert(StateRank(State::FatalHalt) > StateRank(State::Running));
    }
    // Event ring order and the report text.
    {
        auto w = Armed(uint32_t(State::Running));
        auto& r = *reinterpret_cast<Region*>(w.data());
        auto push = [&](uint32_t cpu, Event k, uint64_t tsc, uint64_t a) {
            auto& s = r.cpu[cpu];
            auto& e = r.events[cpu][s.eventNext & (EventsPerCpu - 1)];
            e.tsc = tsc; e.kindCpuPid = uint64_t(uint8_t(k)) | (uint64_t(cpu) << 8) | (uint64_t(77) << 16); e.a = a;
            ++s.eventNext;
        };
        for (uint32_t i = 0; i < EventsPerCpu + 5; ++i) push(0, Event::Switch, 2000 + i, i);  // wraps
        push(1, Event::Nmi, 5000, 0xfeed);
        r.cpu[1].tickTsc = 6000; r.cpu[1].ticks = 9; r.cpu[1].tickRip = 0xffffffff80001234ull;
        r.cpu[1].syscall = SyscallWord(9, 55, 50, true);
        r.cpu[2].fatalVector = 9; r.cpu[2].fatalRip = 0xabc; r.cpu[2].vectorTsc = 4000;
        EventEntry e{};
        assert(EventAt(r, 0, 0, e) && e.a == EventsPerCpu + 4);
        assert(EventAt(r, 0, EventsPerCpu - 1, e) && e.a == 5);
        assert(!EventAt(r, 0, EventsPerCpu, e));
        assert(!EventAt(r, 3, 0, e) && !EventAt(r, MaxCpus, 0, e));
        assert(NewestTsc(r) == 6000);
        Text t;
        FormatReport(t, w.data(), Base, 3);
        const std::string& s = t.s;
        assert(s.find("class=silent survival=preserved") != std::string::npos);
        assert(s.find("lastgasp: prev cpu=1 heartbeat_age=0us ticks=9 tick_rip=0xffffffff80001234") != std::string::npos);
        assert(s.find("sys=9 in_syscall=1 sys_tid=55") != std::string::npos);
        assert(s.find("FATAL vec=8 rip=0xabc") != std::string::npos);
        // Newest three events over all CPUs: the NMI (5000) then cpu 0's newest switches.
        const size_t nmi = s.find("kind=nmi"), sw = s.find("kind=switch");
        assert(nmi != std::string::npos && sw != std::string::npos && nmi < sw);
        size_t count = 0;
        for (size_t p = s.find("prev event"); p != std::string::npos; p = s.find("prev event", p + 1)) ++count;
        assert(count == 3);
        assert(s.find("age=1us cpu=1 kind=nmi") != std::string::npos);  // 1000 TSC ticks at 1 GHz
        Text z;
        std::vector<uint64_t> zero(RegionBytes / 8, 0);
        FormatReport(z, zero.data(), Base, 3);
        assert(z.s.find("class=unknown survival=zeroed") != std::string::npos && z.s.find("prev cpu") == std::string::npos);
    }
    puts("test_last_gasp_model: ok");
    return 0;
}
